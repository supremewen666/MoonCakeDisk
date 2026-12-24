# Stage 4.3 固定版本续传

## 0. INTENT

项目所有者确认版本绑定与权限策略，授权 Codex 完成 4.3 的查询、接线、验收、文档与草稿 PR。权限沿用 [AGENTS.md](../../AGENTS.md)。本次范围为 check、CMakeLists.txt、src/、sql/download_version.sql、tools/course/、ARCHITECTURE.md 和 docs/。关联 [Issue #11](https://github.com/supremewen666/MoonCakeDisk/issues/11)。

## 1. Background & Motivation

4.2 只在一次请求内固定版本。重连时如果重新选取最新版，就可能把 v8 的尾部写入 v7。

## 2. Requirements

D1 使用 version_id 查询参数。D2 客户端保存版本 UUID 和已持久化的连续前缀。D3 每次重连校验 JWT 与当前 ACL。三项已确认。4.4 再引入过期和租约。

## 3. System Architecture

```mermaid
sequenceDiagram
    participant C as 门店甲
    participant A as API
    participant P as 主库
    participant M as MinIO
    C->>A: GET 最新版
    A-->>C: X-Version-Id 与 v7 字节
    C->>C: 同步前缀并断线
    P->>P: 撤权，发布 v8
    C->>A: 原 JWT、v7 UUID、Range
    A->>P: 重新确认当前权限
    A-->>C: 404，禁止回源
    P->>P: 恢复读取权限
    C->>A: 重试相同请求
    A->>P: 校验权限及版本归属
    A->>M: 只取 v7 缺失部分
    A-->>C: 206，仍是 v7
```

## 4. API Contract

GET /api/v1/tenants/{tenant}/files/{file}/content。省略 version_id 读取最新版，指定 UUID 则固定版本。空值、非法格式和重复 version_id 返回 400。无有效 JWT 返回 401。目录拒绝、跨租户、跨文件和未知版本统一 404，响应不带版本与范围。获准后复用 4.2 的 200、206、416。

## 5. Data Model

沿用 files、file_versions、upload_manifests。客户端保留文件身份、版本 UUID 与本地连续前缀。演示夹具持有独立原文摘要。

```mermaid
erDiagram
    files ||--o{ file_versions : "按租户和文件归属"
    file_versions }o--|| upload_manifests : "按租户和清单定位"
    files {
        bigint tenant_id
        bigint file_id
        bigint folder_id
        uuid current_version_id
    }
    file_versions {
        uuid version_id PK
        bigint tenant_id
        bigint file_id
        uuid manifest_id
    }
    upload_manifests {
        bigint tenant_id
        uuid manifest_id
        bigint file_size_bytes
        jsonb parts
    }
```

## 6. Core Algorithm

先验证身份和当前访问权，再按请求选择清单。固定版本查不到时禁止回退。只有响应版本、区间起点和长度全部匹配，客户端才追加字节并验证整文件哈希。

## 7. State Machine

```mermaid
stateDiagram-v2
    [*] --> Receiving
    Receiving --> Interrupted: 已保存前缀
    Interrupted --> Denied: 权限撤销
    Denied --> Interrupted: 权限恢复后用户重试
    Interrupted --> Appending: 版本与区间符合
    Appending --> Complete: 整文件校验通过
```

## 8. Concurrency & Consistency

以权限事务的锁顺序决定先后。撤权先提交时，下一次续传被拒。已经获准的流不在本关逐字节重新鉴权。新版发布改变当前指针，不自动撤权或使 JWT 失效。

沿用 READ COMMITTED。下载依次对活跃租户、操作者成员和当前目录取 FOR SHARE。ACL 修改先对同一租户取 FOR UPDATE。若管理员先获锁，续传等待，之后通过独立语句读取已提交的 ACL。若下载先获锁，管理员只需等到下载计划事务结束。数据库锁不会跨越 MinIO GET。权限拒绝由工作单元析构回滚，正常路径在返回计划前提交。

## 9. C++23 Implementation Design

参数以值跨线程传递。已授权的目录 ID 传入参数化查询，事务结束后只保留不可变下载计划。[HTTP 入口](../../src/main.cpp) 先拆分再解码查询参数，检测重复键。未传版本时走 [最新版 SQL](../../sql/download_current.sql)，传入版本时走 [指定版 SQL](../../sql/download_version.sql)。[查询层](../../src/pg_store.cpp) 将指定版本零行映射为隐藏，随后复用同一条 Range 和分片读取路径。

### SQL 复核

显式选择版本 ID、文件长度、清单 ID、片数和首片长度。四个参数均通过 libpq 绑定。version_id 主键限定一个版本，文件和清单各自通过租户复合主键匹配。保留行数检查，不用 LIMIT 1 隐藏关联异常。空文件首片长度为 NULL，按既有零长度分支返回。读取路径没有 UPDATE 或 DELETE，沿用既有索引。

## 10. Security & Multi-Tenancy

版本 UUID 只选择内容，不授予访问权。未经授权不能通过 416、响应头或源站访问推断历史版本。

## 11. Failure Recovery

以客户端可恢复前缀续传。TCP ACK、API 发送进度和源站读取量都不能代替该值。断电后元数据原子恢复不在本次夹具范围。

## 12. Tradeoffs & Alternatives

客户端管理进度可省去高频服务端进度写入。代价是需要本地恢复记录，跨设备接力需额外设计。版本参数复用原下载路径。

## 13. Acceptance Criteria

| Given | When | Then |
|---|---|---|
| 门店甲已保存 v7 前缀 | 保持 JWT 不变，管理员撤权并发布 v8 | 续传 404，不能触发对象 GET |
| 恢复读取权限 | 指定 v7 和前缀长度重连 | 206，拼接后哈希等于 v7，乙取最新版得到 v8 |
| 另一个文件的 UUID | 拼接到本文件请求 | 404 且不泄露长度 |
| 管理员已修改 ACL 但未提交 | 续传进入数据库 | pg_blocking_pids 观测真实阻塞，放行后 404 |
| v7 长 150000 B，v8 更长 | 对 v7 请求 bytes=150000- | 416、bytes */150000、不回源 |
| 版本参数重复、空值或不是 UUID | 已认证用户发起请求 | 400，不回退到当前版本 |

## 14. Observability

`./check 4.3 fast` 在已有 dev 构建中运行 [存储夹具](../../tools/course/check_storage.py) 与 [续传夹具](../../tools/course/check_resume.py)。`./check 4.3` 从第 1 关执行到本关，复用 4.1 和 4.2 的全部断言。支持 hint 和 hint2。

### 实测记录

macOS arm64、CMake dev、PostgreSQL 17.12、MinIO RELEASE.2025-10-15T17-29-55Z。占位查询的初次快验返回 404，预期 206。实现后快验通过。首次完整运行在 http_3.4 超时，未变更超时或断言，第二次完整运行退出码 0，http_3.4 用时 5.28 秒。

| 场景 | 注入及数据库状态 | 物理对象与客户端观察 |
|---|---|---|
| 0.1 | 提交屏障处终止 API 45611，指针仍为 v7 | API 45710 从空工作目录回源读回 v7，116 ms |
| 0.2 | API 45710 提交 v8，客户端丢弃响应 | 重放只结算一次并读回 281856 字节 v8，59 ms |
| 0.3 单实例 | 在同一 API 45710 上，代理扣住 v7 第三片，甲同步 75000 字节后断线，乙读到新发布的 v8 | 两份清单及对象均保留。甲获准后只补齐 75000 字节，整文件 SHA-256 与原始 v7 相同。重试至拼接校验完成 5 ms，不含撤权等待 |
| 撤权竞争 | PostgreSQL 45731 被 45711 阻塞，放行后读到 deny | 原 JWT 续传返回 404，源站未收到 GET |

### EXPLAIN ANALYZE

夹具在可回滚事务中增加一万份背景文件、版本和空清单，分析统计信息，再查询目标文件七个版本中的 v6。用 `EXPLAIN (ANALYZE, BUFFERS) EXECUTE history(...)` 复用原查询，得到一行。以下为本次计划摘录。

```text
Nested Loop (actual rows=1, shared hit=9)
  Index Scan file_versions_tenant_id_file_id_version_number_key (version_id 过滤 6 行)
  Index Scan files_tenant_id_folder_id_filename_key (file_id 过滤 1 行)
  Index Scan upload_manifests_pkey (tenant_id, manifest_id)
Planning Time: 0.114 ms
Execution Time: 0.023 ms
```

主键约束保证版本唯一，优化器在此分布下选择了另外的已有索引。短版本链与热缓冲区的单次结果不足以支持新增索引，也不能外推到长版本链或线上延迟。

## 15. Risks & Open Questions

只覆盖单实例重连。换实例复验留给 7.3，读租约与过期处理留给 4.4。

## 16. References

[4.2](stage_4.2.md) · [故障契约](../../AVAILABILITY.md) · [0.3](../../ARCHITECTURE.md#L64)
