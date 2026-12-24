# Stage 4.1 持久分片与全量下载

## 0. INTENT

在真实 MinIO 上验证已发布文件可跨进程重启读取。项目所有者定稿存储、校验与调度策略，授权 Codex 代写 4.1 核心、注释、自动验收及文档。权限沿用 [AGENTS.md](../../AGENTS.md)，4.2 恢复教学模式。范围为 src/、sql/、tools/course/、CMakeLists.txt、check 与 docs/。经授权从 HEAD 恢复 check 并追加 4.1。

## 1. Background & Motivation

3.2 已按分片号生成有序清单，3.4 已将配额转换与发布绑定。第三关写入和校验依赖 MCD_UPLOAD_DIR，换实例后无法依赖原机目录。

## 2. Requirements

复用有序清单，物理分片不可变。下载客户端只需识别逻辑文件。4.1 覆盖全量读取，4.2–4.5 依次扩展 Range、固定版本续传、保留与租约、源站中断。

## 3. System Architecture

已确认 C。同一进程内，控制面决定谁能读哪个版本，数据面按这个版本读取字节。模块之间传递已授权的固定版本及清单。进程拆分待压测后评估。

```mermaid
flowchart LR
  U[客户端] --> A
  subgraph API 进程
    A[控制面] -->|固定版本和清单| D[数据面]
  end
  A --> P[(PostgreSQL 主库)]
  D -->|按序 GET| M[(MinIO)]
  D -->|文件流| U
```

## 4. API Contract

远端模式提供 `GET /api/v1/tenants/{tenant_id}/files/{file_id}/content`。Bearer 认证后按当前 ACL 下载。成功返回 200、X-Version-Id、private/no-store 和原始字节。非空文件使用 Drogon 异步流及 chunked 编码，客户端按解码后的长度和摘要验收。空文件不发 GET。无有效身份返回 401，非成员、跨租户、目录拒绝或文件不存在返回 404，首片不可用或并发名额耗尽返回 503。4.2 需要为精确 Content-Length 重新核对响应实现。

## 5. Data Model

```mermaid
erDiagram
  files ||--o{ file_versions : "拥有历史版本"
  file_versions }o--|| upload_manifests : "绑定"
  upload_manifests ||--o{ part_entry : "按序包含"
```

part_entry 是 parts 数组元素。对象键按租户隔离，每次新写入使用独立 UUID。对象路径为 `tenants/{tenant}/chunks/{小写 UUID}`。本地与远端模式互斥，数据库未持久化后端标识。4.1 使用独立新库和桶。存量本地库切换前须按租户复制并核对全部对象，当前未提供自动迁移，禁止将缺失的远端对象静默回退到本地。

## 6. Core Algorithm

短事务预留 → 事务外写对象 → 短事务复核并登记。PUT 超时后 HEAD 核对长度。长度匹配且缺少可信摘要时允许登记待验，已知摘要冲突则拒绝。Worker 从远端逐片校验分片和整文件摘要。仅通过校验的清单可进入发布事务。

## 7. State Machine

以下为业务阶段，沿用现有数据库字段。

```mermaid
stateDiagram-v2
  [*] --> 已预留
  已预留 --> 已登记待验
  已登记待验 --> 校验中
  校验中 --> 已验证
  校验中 --> 分片损坏
  已验证 --> 已发布
```

## 8. Concurrency & Consistency

发布提交是可见点。下载开始时由主库解析一次最新版，跨片时沿用原清单。远端传输期间释放数据库连接和锁。不得让慢客户端造成无界缓冲。

## 9. C++23 Implementation Design

DatabaseWorkers 有两个执行线程，最多接纳 32 个任务。第一段任务预留后将请求正文复制给 libcurl Multi，释放工作线程。独立事件线程统一驱动传输，完成后将短事务重新入队。活跃传输和待接纳队列各限 32，连接超时 1.5 秒，单次传输超时 4 秒。专用校验线程逐片等待 future，阻塞仅发生在该线程。

下载同时最多 16 个非空流，每流一次取一片，按分片 SHA-256 校验。Drogon 事件循环依据连接累计发送字节决定何时取下一片，未达到水位时每 10 ms 复查，等待超过 60 秒关闭连接。这个信号只说明本机发送进展，不能证明对端已落盘。单片上限 5 MiB，额外内存包括 HTTP 编码副本、网络缓冲区及清单。上限与超时是初始参数，未经压测调优。

## 10. Security & Multi-Tenancy

从 JWT 取身份，按租户、当前目录 ACL、文件归属鉴权。对象键由服务端解析。日志排除令牌、签名 URL 和文件内容。

## 11. Failure Recovery

写入失败不得发布。登记提交结果未知时保留对象供对账。提交前退出沿用同键重试，提交后丢响应重放首次结果。失效孤儿回收留给 11.3。

## 12. Tradeoffs & Alternatives

C 统一处理组装、限流和未来缓存，API 主机承担文件收发。B 预签名直连保留为后续对照，客户端承担分片组装及过期重签。固定文件、分片布局、机器、并发、请求轨迹和缓存状态，从首次鉴权到客户端完整接收计时，包含签发、重签与组装。两组均核对整文件哈希，单列客户端成本与授权语义差异。

异步 I/O 调度采用 C++23 与 libcurl Multi。与阻塞线程池相比，慢 PUT 不会长期占据数据库任务名额。Go 可作为未来独立数据面的对照，当前避免新增一跳 RPC。拆分时应分开测量客户端直连 Go 与 C++ 再代理至 Go 两条路径。

## 13. Acceptance Criteria

`./check 4.1` 先跑完整历史回归，再运行 [真实源站夹具](../../tools/course/check_storage.py)。已有 dev 构建时可执行 `./check 4.1 fast`。提示用 `hint` 和 `hint2`。依赖可执行的 minio（MINIO_BIN、PATH 或 build/dev/bin/minio）、curl、libcurl 7.75+ 及第三关依赖。夹具自建本地桶、随机凭据和临时 PG，退出清理。独立启动服务时设置 MCD_S3_ENDPOINT、MCD_S3_BUCKET、MCD_S3_ACCESS_KEY、MCD_S3_SECRET_KEY、MCD_S3_REGION，沿用 PostgreSQL 和 JWT 配置，取消 MCD_UPLOAD_DIR。

| Given | When | Then |
|---|---|---|
| 不同内容和长度的 v7、v8 | 全程不配置本地对象目录，换空目录重启 | 观测到远端 GET，下载长度和独立哈希匹配 |
| v7 已发布 | v8 PUT 明确失败 | v8 不发布，v7 仍可读 |
| PUT 丢响应且 HEAD 无可信摘要 | 让 Worker 读取同长度错误内容 | part_corrupt，禁止发布 |
| v8 已持久化 | 在提交屏障终止 API 后重试 | 重试前仍读 v7，重试后唯一 v8（0.1） |
| 发布已提交 | 丢弃响应后同键重放 | 版本和配额只结算一次（0.2 发布阶段） |
| 两个 PUT 已到达 MinIO | 代理同时扣住两个响应 | 放行前进度查询成功，释放后两个 PUT 均为 201 |
| 目录拒绝、跨租户或未认证 | 请求下载 | 返回 404 或 401，代理未收到回源请求 |

## 14. Observability

性能基线待 4.5 完成后记录源站请求数与字节、API 收发流量、队列等待、首字节 P99、有效 MiB/s、失败率、CPU 与峰值内存。故障记录注入证据、实例、数据库和对象状态、客户端结果及恢复耗时。夹具使用独立请求记录验证每一片 GET。

### 本地验收记录

基于 d7e42ac 加本次工作区变更，macOS arm64、CMake dev、MinIO RELEASE.2025-10-15T17-29-55Z 单盘、临时 PostgreSQL。完整 `./check 4.1` 退出码 0，包含 1.1–3.4 回归。两个 PUT 同时被扣住时，第三个进度查询在放行前返回 200。

| 注入 | 实例与主库 | 对象与客户端 | 单次观测 |
|---|---|---|---|
| 0.1 等待 advisory lock 时 SIGKILL | API 31744 退出，主库仍指向 v7，已发布配额未变 | v8 已写入并通过校验，31843 在空工作目录从 MinIO 读回 150000 字节 v7 | 从终止到读回 118 ms |
| 0.2 提交后客户端不读响应 | API 31843 同键重放快照，文件共八版，配额只增加一次 | 五次 GET 返回 281856 字节 v8，独立摘要一致 | 从首次发起到重放和读回 60 ms |

[下载 SQL](../../sql/download_current.sql) 的 EXPLAIN ANALYZE 在 10000 个背景文件与对应清单、目标文件七个版本和三片数据上使用 files、file_versions 和 upload_manifests 索引，版本连接过滤六行。本次执行 0.084 ms，规划 0.609 ms。背景清单为空，测试不代表大租户、长版本链或冷缓存性能。以上均为功能夹具单次观测。

## 15. Risks & Open Questions

实测仅覆盖单机 MinIO，未验证 AWS S3、生产 TLS、慢读高并发容量及跨节点容错。大量小分片会放大 GET 数量，Multi 线程上的摘要计算也可能影响其他请求。4.2 评估 Range 的边界与流式响应，4.5 验证短读和取消，11.3 回收孤儿。

## 16. References

[对象客户端](../../src/object_store.cpp) · [下载](../../src/download.hpp) · [查询](../../sql/download_current.sql) · [故障契约](../../AVAILABILITY.md) · [3.4](stage_3.4.md) · [任务队列](../../src/main.cpp#L102) · [分片登记](../../src/upload.cpp#L77)
