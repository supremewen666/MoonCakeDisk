# Stage 4.2 单区间下载

## 0. INTENT

[Issue #9](https://github.com/supremewen666/MoonCakeDisk/issues/9) · [Gap 4.2](../../ARCHITECTURE.md#L140)。
项目所有者决定精确回源、部分读取信任源站和 offset + length，授权 Codex 代写本关并创建 PR。范围为 src/、sql/、CMakeLists.txt、check、tools/course/、docs/ 和 ARCHITECTURE.md 进度。保留已有本地草稿。按 [AGENTS.md](../../AGENTS.md) 不合并。

## 1. Background & Motivation

4.1 仅支持全量异步下载。为随机访问与 4.3 续传提供统一读取路径。

## 2. Requirements

只处理单个 bytes 区间。鉴权先于长度判断。全量 200、有效单区间 206、不可满足 416。禁止为很小的读取下载整个分片。

## 3. System Architecture

```mermaid
sequenceDiagram
    participant C as Client
    participant A as Drogon
    participant P as PostgreSQL
    participant M as MinIO
    C->>A: GET content + Range
    A->>P: 核对租户、成员、目录，固定版本与清单
    P-->>A: 总长度、首片大小、分片数
    alt 不可满足
        A-->>C: 416 与总长度
    else 有效且非空
        A->>P: 按固定清单取命中片，结束事务
        loop 按片内偏移依次读取
            A->>M: 全片 GET 或局部 Range GET
            M-->>A: 200 或 206
            A-->>C: 首片通过后提交响应头，发送已核对字节
        end
    end
```

## 4. API Contract

沿用 `GET /api/v1/tenants/{tenant}/files/{file}/content`。所有成功响应使用 Accept-Ranges: bytes、X-Version-Id、Cache-Control: private, no-store 和精确 Content-Length。4.2 取代 4.1 的 chunked 输出。

| 文件长度 26 | 状态 | Content-Range | 正文字节数 |
|---|---|---|---|
| 无 Range | 200 | 无 | 26 |
| bytes=6-20 | 206 | bytes 6-20/26 | 15 |
| bytes=24- 或 bytes=-2 | 206 | bytes 24-25/26 | 2 |
| bytes=25-999 | 206 | bytes 25-25/26 | 1 |
| bytes=26- 或 bytes=-0 | 416 | bytes */26 | 0 |

无效语法、反向区间、未知单位与多区间统一忽略并按全量 200 处理。合法区间即使覆盖全文件也返回 206。空文件无 Range 返回 200，合法单区间返回 416 和 bytes */0。

## 5. Data Model

`ByteRange{offset,length}` 表示半开区间。DownloadPlan 保存固定的版本、文件总长、逻辑选择及有序 ChunkRead 列表。每项包含 UUID、分片实际长度、整片摘要和片内 ByteRange。复用现有 JSONB 清单，无迁移。非空文件首片的实际长度可用作步长，只有一片时同样成立。

## 6. Core Algorithm

1. 处理客户端闭区间。比较去除前导零后的十进制位数和字典序，超出 uint64_t 的合法数字按最大值饱和。先裁剪再求长度。
2. 非空区间首片为 `offset / stride`，末片为 `(offset + length - 1) / stride`。所有偏移已经限制在 BIGINT 文件范围内。
3. 首片偏移为 `offset % stride`，以后归零。每次取 `min(remaining, actual_size - local)`，扣除实际发送长度。
4. 片号定位 O(1)，生成 k 个任务需要 O(k) 时间和空间。源站有效载荷等于请求区间长度，未计算 HTTP 开销和底层物理 I/O。

## 7. State Machine

```mermaid
stateDiagram-v2
    [*] --> Authorized: 租户与 ACL 通过
    Authorized --> Empty: 空文件全量
    Authorized --> Outside: 416
    Authorized --> Fetch: 计划已固定
    Fetch --> Failure: 首片错误 503
    Fetch --> Send: 核对通过
    Send --> Fetch: 发送水位满足且仍有分片
    Fetch --> Abort: 后续片错误
    Send --> Done: 计划耗尽
```

## 8. Concurrency & Consistency

[首次查询](../../sql/download_current.sql) 固定版本和 manifest_id。[片段查询](../../sql/download_parts.sql) 以租户和该 ID 读取清单，避免 READ COMMITTED 的下一条语句重新跟随最新指针。依赖清单不可变和当前阶段无物理回收。所有对象 I/O 在事务结束后执行。每流串行，一次最多一个 GET。

## 9. C++23 Implementation Design

[解析器](../../src/byte_range.hpp) 负责数值边界，[查询层](../../src/pg_store.cpp) 生成片内计划，[libcurl Multi](../../src/object_store.cpp) 从计算结果设置 CURLOPT_RANGE。[下载流](../../src/download.hpp) 在首片通过后，由 Drogon 输出头，再用同一连接上的 Trantor AsyncStream 发送定长原始字节。事件循环负责游标与水位，跨线程转移字符串所有权。沿用 16 流名额与 5 MiB 单片上限。

## 10. Security & Multi-Tenancy

未认证 401，目录拒绝、无成员关系与跨租户访问统一 404。在可见性确认之前不提供对象长度或 416。禁止转发客户端原始 Range 到对象存储。完整分片核对 SHA-256，局部片段信任对象存储，要求状态 206、片内 Content-Range、长度声明和实际字节数完全匹配。

## 11. Failure Recovery

源站忽略 Range 或给出错误区间时不得误发首字节。头前失败返回 503，已发送头则断开连接。恢复后按已落盘偏移续传依赖 4.3，完整故障重放留给 4.5。

## 12. Tradeoffs & Alternatives

整片读取可验证摘要，但从 4 MiB 片请求 4 KiB 会引入 1024 倍有效载荷。精确读取降低流量，代价是无法独立发现等长局部损坏。串行方案限制预读内存，多片高延迟场景可能受往返次数制约。元数据增加一次查询，JSONPath 减少传回的记录数，仍可能解压整份 JSONB。

## 13. Acceptance Criteria

| Given | When | Then |
|---|---|---|
| 文件 26 B，每片 8 B | 读取 bytes=6-20 | 回源 2、8、5 B，正文等于原文件 [6,21) |
| 同一连接 | 连续读取整片、短尾片、全范围 | 每次精确长度，下一响应无多余帧 |
| 末端为 80 位十进制 | 起点合法 | 206，裁剪至 EOF |
| 越界且 ACL 拒绝 | GET | 404，无长度泄露或回源 |
| 源站响应头被改写 | 错误 Content-Range 或 200 | 503，不发送错误正文 |

运行 `./check 4.2` 覆盖 1.1–3.4 和包含 4.1 全部断言的远端夹具。已有 dev 构建时使用 `./check 4.2 fast`。提示入口为 hint、hint2。

## 14. Observability

[夹具](../../tools/course/check_range.py) 比较客户端状态、精确字节和 MinIO 实际请求区间、响应码、字节数。4.1 基线复现 bytes=0-0 返回 200。EXPLAIN ANALYZE 在临时库额外写入一万条背景文件、版本和清单，事务结束回滚。

### 验收记录

macOS arm64、CMake dev、Drogon 1.9.14、MinIO RELEASE.2025-10-15T17-29-55Z 单盘。完整 `./check 4.2` 退出码 0。复用连接的 26 字节用例从 MinIO 取得 2 + 8 + 5 字节。两个慢 PUT、目录与跨租户拒绝、延迟校验均通过。0.1 在提交屏障终止 API 37471，主库仍指向 v7，新进程 37580 从 MinIO 读回旧版耗时 114 ms。0.2 同一新进程提交 v8，客户端丢弃响应后同键重放并读回 v8，版本与配额只结算一次，耗时 60 ms。

首次查询与选片查询的单次执行时间为 0.051 ms 和 0.204 ms。选片查询使用 upload_manifests_pkey，jsonb_path_query 返回两行。背景清单为空，目标文件只有三片。该证据仅说明查询计划和功能，不用于推断 Scale Up 收益。

## 15. Risks & Open Questions

未验证多节点、生产 TLS、HTTP 管线化并发或高并发慢读容量。暂未引入子块摘要，单次区间不能证明完整文件的内容。用户侧完整文件哈希仍是断点续传验收条件。

## 16. References

[4.1](stage_4.1.md) · [故障契约](../../AVAILABILITY.md) · [RFC 9110 §14](https://www.rfc-editor.org/rfc/rfc9110.html#section-14) · [Drogon 1.9.14 发送路径](https://github.com/drogonframework/drogon/blob/3aae769cc405cf5abb9d477675c6430924f02c7c/lib/src/HttpServer.cc)
