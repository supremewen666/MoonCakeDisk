# Stage 3.4 请求幂等与租户配额

## 0. INTENT

延续 [3.3 发布协议](stage_3.3.md)。让同一个上传在并发、换键和丢响应时至多结算一次，同时限制未完成上传占用的容量。

### 任务目标

在 [0.2](../../ARCHITECTURE.md#L63) 的发布阶段，主库已经指向 v8，客户端没有收到响应。重放必须得到首次的 v8，既不多写版本，也不重复收取容量。

### 角色分配

supremewen 负责设计决策与评审。Codex 按本次授权实现 C++、SQL、测试和文档。权限沿用 [AGENTS.md](../../AGENTS.md)。

### 修改范围（Whitelist）

`sql/`、`src/`、`tools/`、`docs/` 及已有 `check` 和 `CMakeLists.txt` 入口。012、013 为追加迁移。关联 [Issue #7](https://github.com/supremewen666/MoonCakeDisk/issues/7)。

### 依赖关卡

第 2 关的身份和 ACL、3.1 上传协议、3.2 不可变清单、3.3 版本事务。需要 PostgreSQL、MCD_UPLOAD_DIR 及原服务配置。

### Definition of Done

- [x] 保留 3.3 及之前回归，旧租户升级不重复计量。
- [x] 预留在创建分片对象前提交。超额、超时、冲突和失败都有可观测结果。
- [x] 同键竞争只产生一次业务效果，异参拒绝，丢响应后重放原始结果。
- [x] 单快照对账只报告差异。确认过期预留、未发布会话和幂等记录的清理。

## 1. Background & Motivation

### 1.1 背景

上传会话只能成功发布一次。它能回答“这次上传产生了什么版本”，无法单独识别一个键是否被另一个上传误用。用户还可能在未发布时就写满对象目录。

### 1.2 Problem Statement

把配额拆成正式、已登记临时和预留三类。两次数据库事务之间允许执行磁盘 I/O。任何补偿必须能识别自己持有的预留，任何发布重试必须在当前权限内返回结果。

### 1.3 典型故障场景

租户只剩 4 字节。两个客户端各传 4 字节，第一方暂停直至被回收，第二方取得新令牌。第一方迟到时不能消费第二方的容量。随后发布在提交后丢响应，重试不能再转一次账。

### 1.4 Goals

建立单行强约束、短事务、请求级和业务级双层幂等基线。提供升级路径和只读对账证据。

### 1.5 Non-Goals

不引入 Redis、跨节点配额池、动态续租、物理对象 GC、管理员调额 API 或自动修账。5.7 和 7.2 分别复验缓存和跨节点发布，11.3 处理孤儿对象。尚未接入独立付费系统。

## 2. Requirements

### 2.1 Functional Requirements

| ID | 需求 | 优先级 | 验收依据 |
|---|---|---|---|
| FR-01 | 预留、确认、释放只消费一次 | P0 | AC-02、03 |
| FR-02 | 四维请求作用域和规范化比较 | P0 | AC-04 |
| FR-03 | 提交稳定响应、指针、版本和配额 | P0 | AC-05、06 |
| FR-04 | 迟到持有者拒绝、过期清理 | P0 | AC-03、08 |
| FR-05 | 审计差异，禁止静默改账 | P0 | AC-08 |

### 2.2 Non-Functional Requirements

| ID | 维度 | 目标 | 验证方式 |
|---|---|---|---|
| NFR-01 | 内存 | 发布不读取文件数据 | 检查调用路径 |
| NFR-02 | 查询 | 按键点查、按期限批量扫描 | 一万条样本 EXPLAIN |
| NFR-03 | 并发 | 总占用不越界 | 真实连接阻塞与账面断言 |
| NFR-04 | 恢复 | 无永久占位 | 终止测试 API 后重发 |
| NFR-05 | 隔离 | 身份和路由由服务端确定 | 跨主体复用键、撤权重放 |

### 2.3 Invariants（业务不变量）

设 P、U、R 分别为 published_bytes、uploading_bytes、reserved_bytes。三项非负，`P + U + R <= quota_limit_bytes`。可用空间由上限减去三项得出。

1. 所有正式历史版本按完整逻辑长度计量，发布过的分片不再计入 U。
2. 未回收的过期预留仍计入 R，但过期后不能确认。过期未发布会话释放 U 后仍保留历史元数据。
3. 一个逻辑片最多有一个占位。每次新预留使用独立 UUID，确认、释放都带令牌。
4. 发布用量只从 U 转向 P。同一上传、同一基准的成功重放不改计数。

## 3. System Architecture

### 3.1 整体架构

```mermaid
flowchart LR
    C[客户端] --> A[AuthFilter]
    A --> P[分片 PUT]
    A --> D[幂等装饰器]
    P --> R[预留事务]
    R --> O[独占对象写入]
    O --> T[确认事务]
    D --> S[发布或添加成员]
    S --> DB[(PostgreSQL)]
    R --> DB
    T --> DB
    W[后台回收和对账] --> DB
    W --> L[差异日志]
```

### 3.2 正常请求时序

```mermaid
sequenceDiagram
    participant C as 客户端
    participant A as API
    participant P as PostgreSQL
    participant O as 对象目录
    C->>A: PUT Part
    A->>P: 鉴权、争用逻辑片、增加 R 并提交
    A->>O: 独占创建、写入、fsync
    A->>P: 复核令牌，登记分片，R 转 U，提交
    C->>A: complete 并等待 verified
    C->>A: POST publish + K1
    A->>P: 占位、复核权限、切换指针、保存版本、U 转 P
    A->>P: 保存首次结果并提交同一事务
    A-->>C: 201
```

### 3.3 故障请求时序

```mermaid
sequenceDiagram
    participant C as 客户端
    participant A as API
    participant P as 主库
    A->>P: COMMIT v8、结果和配额
    P-->>A: 成功
    A--xC: 响应丢失
    C->>A: 同 K1、同参数
    A->>P: 占位冲突后新快照读取
    A->>P: 复核原上传者和文件现有 ACL
    A-->>C: 重放 v8
```

## 4. API Contract

### 4.1 PublishUpload

#### 接口定义

`POST /api/v1/tenants/{tenant_id}/uploads/{upload_id}/publish`。语义复用 3.3。新客户端应在首次请求前生成 UUID 并保留至取得确定结果。旧客户端省略键时只享有会话级防重。请求体上限 8 KiB，单条 SQL 超时 3 秒。

#### Path Parameters

| 字段 | 类型 | 必填 | 约束 | 来源 |
|---|---|---|---|---|
| tenant_id | BIGINT | 是 | 正整数、活跃企业 | 路径 |
| upload_id | UUID | 是 | 上传者本人 | 路径 |

#### Request Headers

| 字段 | 类型 | 必填 | 含义 |
|---|---|---|---|
| Authorization | Bearer | 是 | JWT 身份 |
| Content-Type | string | 是 | application/json |
| Idempotency-Key | UUID | 兼容旧请求可省略 | 作用域内标识一次请求 |

#### Request Body

```json
{"base_version_id":"403a43d3-ac89-40d8-8d63-a737c13883f7"}
```

首次创建须显式传 null。只接受该字段，服务端从路径补入 upload_id 并规范化两个 UUID 的大小写。JWT、请求追踪 ID、空白和字段顺序不影响比较。

#### Success Response

```json
{"code":"OK","message":"success","data":{"file_id":1001,"version_id":"8793e3bd-c04f-4508-a8c9-1bf4f5ab627b","version_number":8}}
```

同键且参数一致重放状态码和 JSON 语义，动态追踪头单独生成。风险边界为当前授权和业务记录的保留时间。

#### Error Response

```json
{"error":"idempotency_conflict"}
```

同键异参在有效窗口内拒绝，不覆盖原结果。无权限或暂时性失败不新增成功快照。已失效的版本基准返回 3.3 的 STALE_VERSION 与首次冲突时的当前版本。

#### HTTP Status Codes

| 场景 | HTTP Status | Error Code | 是否允许重试 |
|---|---|---|---|
| 发布成功及精确重放 | 201 | OK | 同参 |
| 分片已登记且内容相同 | 200 | OK | 不占新容量 |
| 非法键、正文 | 400 | INVALID_IDEMPOTENCY_KEY 等 | 修正 |
| 未认证、只读、隐藏资源 | 401、403、404 | 沿用旧接口 | 恢复身份或权限后 |
| 键复用异参 | 409 | idempotency_conflict | 修正意图后换键 |
| 原始基准过期 | 409 | STALE_VERSION | 用户确认后换键和基准 |
| 预留忙、持有者过期 | 409 | PART_IN_PROGRESS、RESERVATION_EXPIRED | 退避后重传 |
| 逻辑容量不足 | 409 | QUOTA_EXCEEDED | 扩容后 |
| 未发布会话超时 | 410 | UPLOAD_EXPIRED | 新建会话 |
| 连接故障、提交未知 | 503 | storage_failure、commit_unknown | 同参数重试 |
| 对象目录 ENOSPC、EDQUOT | 507 | DISK_FULL | 恢复存储后 |

### 4.2 对已有 API 的影响

分片 PUT 保留 3.1 的成功和内容冲突语义。新写入预留真实片长。`POST /api/v1/tenants/{tenant_id}/members` 可携带同一请求头，参数为 user_id 和 role，每次先验证仍是管理员。未带键沿用 2.3 的行为。创建租户没有现成 tenant_id，暂未接入四维协议。

## 5. Data Model

### 5.1 UploadSession

| 字段 | PostgreSQL 类型 | 约束 | 业务含义 |
|---|---|---|---|
| quota_released_at | TIMESTAMPTZ | 可空，仅未发布 | 已过期且完成逻辑释放 |
| published_version_id | UUID | 沿用 011 | 键过期后的原结果身份 |
| base_version_id | UUID | 沿用 011 | 含 NULL 语义的参数比较 |

### 5.2 新增实体

| 字段 | PostgreSQL 类型 | 约束 | 业务含义 |
|---|---|---|---|
| tenant_quotas.tenant_id | BIGINT | 主键 | 每个租户一行 |
| quota_limit_bytes、P、U、R | BIGINT | 非负、总和受限 | 容量计数 |
| quota_reservations.reservation_id | UUID | 随机主键 | 单次内部持有权 |
| tenant_id、upload_id、part_number | BIGINT、UUID、INTEGER | 联合唯一 | 逻辑片 |
| reserved_bytes | BIGINT | 1 至 5242880 | 本次预留 |
| idempotency_records 四维作用域 | BIGINT、BIGINT、TEXT、UUID | 组合主键 | 租户、用户、操作、键 |
| request_params | JSONB | 非空对象 | 规范化业务输入 |
| response_status、response_body | SMALLINT、JSONB | 同空或同存 | 事务占位或稳定快照 |
| 两张时效表的 created_at、expires_at | TIMESTAMPTZ | 后者大于前者 | 预留 10 秒，幂等 24 小时 |

### 5.3 ER Diagram

```mermaid
erDiagram
    TENANTS ||--|| TENANT_QUOTAS : owns
    TENANTS ||--o{ IDEMPOTENCY_RECORDS : scopes
    UPLOAD_SESSIONS ||--o{ QUOTA_RESERVATIONS : reserves
    UPLOAD_SESSIONS ||--o{ UPLOAD_PARTS : registers
    UPLOAD_SESSIONS ||--o| FILE_VERSIONS : publishes
    FILE_VERSIONS }o--|| UPLOAD_MANIFESTS : references
```

### 5.4 Constraints

使用无物理外键的应用层引用协议。计数器之和在 CHECK 中转 numeric 避免 BIGINT 求和溢出。响应正文须是对象，JSON null 不能充当 SQL NULL。状态码存储范围 100–599，业务策略只记成功和确定性版本冲突。

### 5.5 Index Design

主键和逻辑片唯一键支持冲突仲裁。两张时效表各有 expires_at B-tree，未发布且尚未释放的会话按 created_at 建部分索引。幂等记录先用主键定位，JSONB 比较无需 GIN。

### 5.6 Migration

停旧写入者，按顺序执行 [012](../../sql/012_quota_idempotency.sql) 和 [013](../../sql/013_quota_accounting.sql)，然后启动新服务。013 通过 quota_facts 回填明细，为新租户安装同事务初始化触发器。部署时可给应用数据库设置 `mooncake.default_quota_bytes`，以字节计，在迁移和新建连接前生效。

未配置时新租户上限为 0，旧租户上限至少覆盖现有占用。正式环境须由管理员按套餐设置上限。测试库单独设置 1 GiB。回退须先停写并保留已发布结果，旧服务不能维护新计数。

## 6. Accounting Algorithm

### 6.1 计量来源

P 按版本关联同租户清单的长度求和。U 按未发布、未释放会话的分片实际长度求和。R 按预留行求和。按字节计算，独立聚合后再关联企业，避免三张明细表直接连接造成重复计数。

### 6.2 请求指纹

使用严格 JSON 解析和类型检查。发布存 upload_id 与可空基准，成员操作存目标用户和角色。作用域已包含 tenant_id、user_id、operation、idempotency_key。用 JSONB 等值比较，不对原始 HTTP 字节做哈希。

### 6.3 分片与发布算法

1. 预检身份、会话、片号和期望长度，计算摘要。初步判断容量时排除已存在和正在预留的同一片。
2. 取配额行锁后重新判重。回收本片的旧令牌，插入预留，按剩余空间条件增加 R。只在事务成功提交后开始写对象。
3. 再次鉴权并按令牌、租户、上传、片号、长度和期限删除预留。只有删除一行才能登记分片，执行 R 减少、U 增加。
4. 发布时只在新版本成功写入的路径上执行 U 减少、P 增加。已发布的会话返回原结果，不转换用量。

### 6.4 Complexity Analysis

日常请求按索引定位，业务写入次数不随文件长度增长。分片摘要和写入为 O(片长)，对账按明细规模扫描。单租户的并发写入仍受配额行串行化限制。

### 6.5 大文件处理

不预留整文件。每片独立，末片按真实长度。大文件可能上传到一半才遇到容量不足，扩容后可继续。预留保护对象目录写入，HTTP 接收缓冲和孤儿文件另需物理磁盘保护。

### 6.6 边界条件

空文件占 0 字节。恰好满额允许，同内容重传返回 200，异内容冲突沿用 409。失效令牌不能自动续期。多次创建同内容版本仍分别计量。

## 7. State Machine

### 7.1 状态定义

预留存在且未过期才可确认。幂等占位只存在于未提交事务内部，没有持久的 processing 状态。响应状态码和 JSON 正文同时写入。

### 7.2 状态转换

```mermaid
stateDiagram-v2
    [*] --> Available
    Available --> Reserved: 新片申请
    Reserved --> Uploading: 登记并提交
    Reserved --> Available: 失败补偿或过期回收
    Uploading --> Published: 正式发布
    Uploading --> Available: 未发布会话过期回收
    Published --> Published: 原请求重放
```

### 7.3 状态转换约束

失效和删除分离。确认时以数据库时间为准，旧线程只能清理自己的候选。逻辑释放不会直接删除对象，保留引用供后续 GC 复核。

## 8. Concurrency & Consistency

### 8.1 并发同键

装饰器尝试 INSERT ON CONFLICT DO NOTHING。赢家持有唯一键，等待方在赢家提交后用新语句读取快照。赢家回滚时等待者可以取得执行资格。与清理并发导致记录消失时最多三次重新尝试。

### 8.2 同片重传与双层防重

不同键仍受 upload_sessions 行串行化。同上传同基准可重放，异参返回 PUBLISH_REQUEST_CHANGED。分片使用租户、上传、片号作为唯一占位，活跃持有者之外的请求不得写对象。

### 8.3 配额与释放并发

业务按企业、成员、可选幂等键、会话、目录、已有文件、配额和预留顺序获取所需锁。分片确认先锁配额，再消费预留。回收器不得持有预留锁等待配额。发布沿用 3.3 在文件锁下先写版本再转账，分片路径不写版本。

### 8.4 权限变化

发布重放重新检查原上传者和文件当前目录 ACL。缓存的基准冲突仍验证原目标的权限。不同请求指纹只返回冲突，不返回历史快照。角色或企业状态变化优先于重放。

### 8.5 TTL 与清理

幂等键访问时惰性判定，过期时尝试重新占位。分片重试可回收同片过期预留。后台每秒尝试调度一轮，上一轮未完成时跳过。每轮最多 100 个键、一个租户的 100 笔预留和一个过期未发布会话。会话锁后重读最新进度，遵守 24 小时空闲与 168 小时硬期限。

### 8.6 Transaction Boundary

装饰器管理提交，业务回调同步借用工作单元。占位后建立 SAVEPOINT。成功时结果和业务一起提交，确定性旧基准冲突回滚至保存点再存 409。其他失败由工作单元整体回滚。磁盘 I/O 期间不借用数据库连接。

### 8.7 Idempotency

| 输入 | 已有结果 | 行为 |
|---|---|---|
| 同作用域同键同参 | 仍有效 | 重放稳定快照 |
| 同作用域同键异参 | 仍有效 | 409 |
| 换键或过期 | 成功会话相同基准 | 从原版本重建成功响应 |
| 换键或过期 | 成功会话不同基准 | 409 |
| 记录和会话均不存在 | 无 | 404 |

24 小时只限定请求层。业务层的安全重放依赖成功会话及对应版本仍然存在。

## 9. C++23 Implementation Design

### 9.1 模块职责

[入口](../../src/main.cpp) 解析成员请求并调度后台任务。[上传适配器](../../src/upload_http.cpp) 规范化版本参数并映射响应。[对象写入](../../src/upload.cpp) 管理独占对象和失败补偿。[PgWork](../../src/pg_store.cpp) 持有事务，PgQuotaMaintenance 负责回收和对账。

### 9.2 核心接口

`PgWork::once` 接受作用域、参数和 Callable。回调收到空指针时执行新请求，收到 [Snapshot](../../src/idempotency.hpp) 时只允许通过鉴权后重放。`reserve_part` 的 expected 失败返回业务错误，空令牌表示已有同内容片，非空令牌授予本次写入权。

### 9.3 Ownership & Lifetime

| 资源 | 创建者 | 持有者 | 生命周期 | 释放方式 |
|---|---|---|---|---|
| HTTP 请求 | Drogon | 队列任务 | 到回复 | 智能指针 |
| 数据库连接 | 连接池 | PgWork | 单次短事务 | RAII |
| 预留 UUID | PostgreSQL | Worker 和预留表 | 10 秒或提前消费 | 确认、补偿或回收 |
| 候选对象 | PendingObject | 本次写入者 | 确认前 | 失败 unlink，提交未知保留 |
| 响应快照 | 装饰器 | 数据库 | 24 小时 | 访问或后台删除 |

### 9.4 Threading Model

沿用两个工作线程、32 个排队和执行名额及双连接池。同步 Lambda 可以借用调用栈参数。异步队列持有值和请求智能指针。定时器只投递任务，阻塞 SQL 不在事件循环中执行。

### 9.5 Error Handling

业务错误通过 expected 或 Snapshot 传递。数据库异常由 HTTP 边界映射。补偿失败写告警，回收线程后续接管。CommitUnknown 不重新执行原事务，不删除可能已登记的对象。

## 10. Security & Multi-Tenancy

### 10.1 Trust Boundary

| 信息 | 来源 | 是否可信 | 服务端验证方式 |
|---|---|---|---|
| actor | JWT | 验签后 | 再查成员角色 |
| tenant_id、upload_id | URL | 否 | 带租户和上传者过滤 |
| Key | 客户端 | 否 | UUID 格式与四维作用域 |
| operation | 路由 | 是 | 不从 JSON 接收 |
| 分片长度 | 请求及布局 | 否 | 核实正文与预期 |
| 预留令牌 | 数据库 | 限本次尝试 | 原子验证并删除 |

### 10.2 Authorization

同键无法跨租户读取快照。请求级和业务级重放都不得绕过当前权限。对账和维护通过内部数据库工作单元运行，没有新增外部管理入口。

## 11. Failure Recovery

| ID | 故障注入点 | 数据库状态 | 存储状态 | 恢复方式 | 客户端结果 |
|---|---|---|---|---|---|
| F01 | 预留后退出 | R 保留 | 未写 | TTL 后重传 | 断连 |
| F02 | 磁盘满 | 尝试释放 R | 清理半成品 | 补偿或回收 | 507 |
| F03 | 已写但登记前崩溃 | 未登记 | 孤儿候选 | TTL 后传，后续 GC | 断连 |
| F04 | 登记提交未知 | 以主库为准 | 保留 | 同片重试 | 503 |
| F05 | 旧持有者迟到 | 不消费新预留 | 只清自己的对象 | 重新申请 | 409 |
| F06 | 幂等占位后崩溃 | 回滚占位 | 保留已核验内容 | 同键重发 | 断连 |
| F07 | 发布后丢响应 | 已提交 | 正式版本 | 返回原版本 | 201 |
| F08 | 键过期 | 业务记录保留 | 不变 | 按原基准重建 | 201 |
| F09 | 同键异参 | 原快照保留 | 不变 | 检查请求 | 409 |
| F10 | 账实不符 | 不自动修改 | 不变 | 管理员复核 | 日志告警 |

### 11.1 Resource Cleanup

普通异常由 RAII 关闭文件、回滚未提交事务。SIGKILL 后依赖连接退出和数据库 TTL。后台回收只解决逻辑容量，物理对象延迟清理。未直接模拟整机断电、真实盘满或数据库 COMMIT 回包丢失。

## 12. Tradeoffs & Alternatives

| 决策 | 方案 A | 方案 B | 最终选择 | 理由 | 代价 |
|---|---|---|---|---|---|
| 指纹 | JSONB | 规范化哈希 | A | 可查询差异 | 行与 WAL 更大 |
| 请求结果 | 响应快照 | 资源 ID | A | 重放稳定 | 耦合 HTTP |
| 幂等事务 | 工作单元装饰器 | 中间件事后写入 | A | 消除双写窗口 | 需要交出提交权 |
| 限额 | 单租户行 | 节点池或 Redis Lua | A | 同库事务 | 热租户串行 |
| 预留 | 每片 | 整文件 | A | 避免长期锁住未传容量 | 上传中可能耗尽空间 |
| 回收 | UUID 与期限 | 续租和代次 | A | 独占对象和单库仲裁 | 慢盘可能失效 |
| 对账 | 告警 | 直接修正 | A | 避免覆盖并发写入 | 人工介入 |

## 13. Acceptance Criteria

验收入口为 `./check 3.4`。单独验证迁移用 `./check 3.4a fast`。执行过程只使用临时集群、测试进程和临时对象目录。

### AC-01 升级

**Given** 两个历史版本和未发布分片。**When** 应用迁移。**Then** P 为 5，U 为 4，R 为 0，已发布分片不重复收取。

### AC-02 超额与满额重传

**Given** 4 字节剩余额度。**When** 两个 4 字节请求争用。**Then** 仅一个对象落盘，重复相同内容返回 200。

### AC-03 过期令牌

**Given** 触发器使新令牌立即过期。**When** 尝试确认。**Then** 409，清理失败候选，不增加 U。

### AC-04 唯一键仲裁

**Given** 同一个键。**When** 同参并发、异参、跨用户和跨操作请求到达。**Then** 同参只结算一次，异参拒绝，不同作用域独立。

### AC-05 快照失败与确定性冲突

**Given** 触发器跳过快照写入。**When** 发布。**Then** 指针、配额和占位全部回滚。旧基准冲突在最新版推进后仍返回第一次的快照。

### AC-06 0.2 丢响应

**Given** 当前 v7。**When** 独立连接确认 v8 提交，客户端不读响应就关闭连接。**Then** 同键提交返回原 v8，P、U、R 和版本数不再变化。

### AC-07 进程终止

**Given** 触发器在占位后等待。**When** 终止 API 并重启。**Then** 占位不存在，同键重试生成唯一后继。

### AC-08 回收与对账

**Given** 过期会话、键和无人持有的预留。**When** 后台扫描。**Then** 释放临时用量与预留，保留已发布用量。另一个租户注入 1 字节差异，只告警不修复。

### AC-09 历史回归

**Given** 原 3.1–3.3 协议。**When** 运行完整入口。**Then** 保留先前所有关卡及 0.1 发布测试，新增验证崩溃后的活跃预留先拒绝、过期后可重传。

## 14. Observability

### Metrics

| Metric | 类型 | 单位 | 含义 |
|---|---|---|---|
| published_bytes、uploading_bytes、reserved_bytes | 数据库计数 | B | 当前正式、临时、预留用量 |
| elapsed_ms | 请求日志 | ms | 上传请求耗时 |
| 丢响应恢复时间 | 验收输出 | s | 首次发送到重放确认 |
| 占位崩溃恢复时间 | 验收输出 | s | 进程终止到成功重试 |

### Logging

上传路径沿用 request_id、operation、status 和耗时。后台开启上传目录时约每 60 个实际调度轮次做一次单语句对账，第一轮也执行。每次最多报告 20 个差异租户。`quota_drift tenant_id=…` 只用于定位，不记录凭证、请求正文或原始幂等键。没有部署外部告警平台。

## 15. Risks & Open Questions

| ID | 问题 | 风险 | 候选方案 | 当前倾向 |
|---|---|---|---|---|
| Q1 | 热租户行锁 | 尾延迟 | 分桶、节点预分配、Redis Lua | 压测后决定 |
| Q2 | 慢盘和 TTL | 迟到确认 | 提高阈值、续租 | 先测 P99 |
| Q3 | 全量对账超时 | 漏报 | 按租户分页，独立审计连接 | 观测 3 秒预算 |
| Q4 | 清理积压 | 额度释放延后 | 批次调优与队列监控 | 先保守限流 |
| Q5 | 孤儿与逻辑配额独立 | 物理空间不足 | 容量水位和回收器 | 后续存储关卡 |

## 16. References

- [可用性契约](../../AVAILABILITY.md#发布) 和 [课程验收](../../ARCHITECTURE.md#L133)
- [迁移测试](../../tools/course/check_quota.py) 与 [并发及故障验收](../../tools/course/check_accounting.py)
- [面试手册](../interview-level-03.md)
- [PostgreSQL 唯一索引检查](https://www.postgresql.org/docs/current/index-unique-checks.html) 和 [保存点](https://www.postgresql.org/docs/current/sql-savepoint.html)
