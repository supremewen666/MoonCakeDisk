# Stage 3.3 文件版本竞争发布

## 0. INTENT

把 [3.2 校验通过的候选清单](stage_3.2.reviewed.md) 发布为正式版本。业务可见点是 PostgreSQL 主库提交。

### 任务目标

总部两名运营人员基于 v7 并行编辑。保证仅一个请求产生 v8，失败者得到当前版本。重试不生成额外版本，读者不会看到缺少版本记录的指针。

### 角色分配

- 项目所有者、设计者和评审者为 supremewen。
- Codex 按本关授权实现代码、文档和验收，提供复核证据。权限沿用 [AGENTS.md](../../AGENTS.md)。

### 修改范围（Whitelist）

本任务涉及 `docs/`、`sql/`、`src/`、`tools/` 和已有的 `check`、`CMakeLists.txt` 测试入口。保持旧迁移和原始设计稿不变。

### 依赖关卡

第 2 关的企业、成员和目录权限，3.1 的上传会话，3.2 的候选清单。对应 [Issue #5](https://github.com/supremewen666/MoonCakeDisk/issues/5) 和 [第 0.1 关](../../ARCHITECTURE.md#L62)。

### Definition of Done

- [x] 支持首次创建、基于版本 UUID 的更新及原始结果重放。
- [x] 真实并发检查锁等待和唯一赢家。模拟文件移动后复核权限。
- [x] 提交前终止 API，重新连接后检查指针、历史、会话和候选清单。
- [x] `./check 3.3` 从第 1 关开始回归，补齐面试手册。

---

## 1. Background & Motivation

### 1.1 背景

received 说明收片完成，verified 表示内容已核验。两者都不能让客户端下载新版本。

### 1.2 Problem Statement

上传期间目标可能已被编辑、改名、移动或替换。客户端还可能在提交后丢失响应。服务端必须分别识别文件、内容版本和上传任务。

### 1.3 典型故障场景

A 和 B 都看到 v7。A 更新指针后进程退出，B 正等待文件行锁。A 未提交时 B 可以竞争 v8。A 已提交时 B 必须看到冲突。A 的重放结果不能被 B 后续的 v9 覆盖。

### 1.4 Goals

单会话至多一次成功，单文件基准至多一个直接后继。发布跟随文件身份，权限跟随当前位置。

### 1.5 Non-Goals

3.4 再实现独立 Idempotency-Key、配额结算与 0.2。移动、重命名及文件删除 API、下载、对象持久化和 GC 均不在本关。0.1 的存储与回收部分由 4.1 和 11.3 继续验收。

## 2. Requirements

### 2.1 Functional Requirements

| ID | 需求 | 优先级 | 验收依据 |
|---|---|---|---|
| FR-01 | 显式空基准创建文件 | P0 | AC-01 |
| FR-02 | 版本 UUID 定位文件，拒绝过期基准 | P0 | AC-02、05 |
| FR-03 | 复核上传者和目标权限 | P0 | AC-04、07 |
| FR-04 | 版本、指针和会话原子提交 | P0 | AC-03、06 |
| FR-05 | 重放原始结果 | P0 | AC-08 |

### 2.2 Non-Functional Requirements

| ID | 维度 | 目标 | 验证方式 |
|---|---|---|---|
| NFR-01 | 内存 | 不随文件字节数增长 | 发布只读取标识与标量 |
| NFR-02 | 查询 | 直接定位文件和版本 | 一万条临时记录上输出 EXPLAIN |
| NFR-03 | 并发 | 同一基准仅一个赢家 | pg_blocking_pids 和最终行数 |
| NFR-04 | 恢复 | 未提交指针不可见 | 测试进程终止并重启 |
| NFR-05 | 隔离 | 无权限不返回当前版本 | 比较 403、404、409 响应 |

### 2.3 Invariants（业务不变量）

- 每个已提交指针指向本租户同一文件的版本。版本引用本轮 verified 清单。
- 每个文件的序号从 1 开始递增。不同文件可以有相同序号。
- 一个上传会话至多成功一次。published 必须保留版本身份和时间。
- 失败请求保留候选清单，已发布版本不依赖会话存活。

## 3. System Architecture

### 3.1 整体架构

```mermaid
flowchart LR
    C[客户端] --> H[Drogon + AuthFilter]
    H --> W[有界工作队列]
    W --> P[PgUploadWork]
    P --> S[(会话与候选清单)]
    P --> A[(成员与目录 ACL)]
    P --> F[(文件与版本)]
    F -.引用.-> S
```

### 3.2 正常请求时序

```mermaid
sequenceDiagram
    participant C as 客户端
    participant A as 发布服务
    participant P as PostgreSQL
    C->>A: POST publish
    A->>P: BEGIN，锁企业、成员与会话
    A->>P: 由基准预读位置，锁目录再锁文件
    A->>P: 复核位置、ACL 与发布状态
    A->>P: 条件切换指针，追加版本，登记会话
    A->>P: COMMIT
    P-->>A: 已确认
    A-->>C: 201 和原始版本身份
```

### 3.3 故障请求时序

```mermaid
sequenceDiagram
    participant A as 发布 A
    participant P as 主库
    participant B as 发布 B
    A->>P: 锁文件，完成三个写入
    B->>P: 基于 v7 等待文件行锁
    alt A 在提交前终止
        P->>P: 回滚 A，释放行锁
        P-->>B: 基准仍为 v7，可竞争 v8
    else A 已经提交
        P-->>B: 读到 v8，条件更新零行
        B->>B: 返回 409 与当前版本
    end
```

## 4. API Contract

### 4.1 PublishUpload

#### 接口定义

`POST /api/v1/tenants/{tenant_id}/uploads/{upload_id}/publish`。同步返回元数据事务结果。沿用 8 KiB 请求上限、200 ms 池等待上限与单条 SQL 3 秒超时。超时不代表提交失败。

#### Path Parameters

| 字段 | 类型 | 必填 | 约束 | 来源 |
|---|---|---|---|---|
| tenant_id | BIGINT | 是 | 正整数，须为活跃成员 | URL |
| upload_id | UUID | 是 | 仅上传者可用 | 3.1 会话 |

#### Request Headers

| 字段 | 类型 | 必填 | 含义 |
|---|---|---|---|
| Authorization | Bearer | 是 | 已验证 JWT |
| Content-Type | string | 是 | application/json |

#### Request Body

仅接受一个字段。首次创建传 `{"base_version_id":null}`，省略字段直接拒绝。更新示例如下。

```json
{"base_version_id":"403a43d3-ac89-40d8-8d63-a737c13883f7"}
```

#### Success Response

首次成功和授权后的同参重放均返回 201。请求追踪 ID 每次独立生成。

```json
{"code":"OK","message":"success","data":{"file_id":1001,"version_id":"8793e3bd-c04f-4508-a8c9-1bf4f5ab627b","version_number":8}}
```

#### Error Response

```json
{"code":"STALE_VERSION","message":"STALE_VERSION","data":{"current_version_id":"8793e3bd-c04f-4508-a8c9-1bf4f5ab627b","current_version_number":8}}
```

公共中间件沿用 `{"error":"commit_unknown"}` 等格式。客户端遇到提交结果未知时保留 upload_id、基准及身份，退避后同参重发。

#### HTTP Status Codes

| 场景 | HTTP Status | Error Code | 是否允许重试 |
|---|---|---|---|
| 首次成功或精确重放 | 201 | OK | 是 |
| 参数错误 | 400 | invalid_id、INVALID_VERSION、INVALID_PUBLICATION | 修正请求 |
| 未认证 | 401 | unauthorized | 重新认证 |
| 只读 | 403 | READ_ONLY | 获授权后 |
| 对象隐藏、跨租户或不存在 | 404 | PUBLISH_NOT_FOUND | 先核实身份与目标 |
| 未通过校验 | 409 | NOT_VERIFIED | 完成校验后 |
| 同目录重名 | 409 | NAME_TAKEN | 先由用户决定目标 |
| 基准已落后 | 409 | STALE_VERSION | 比较内容后重新决策 |
| 已发布会话更换参数 | 409 | PUBLISH_REQUEST_CHANGED | 只能重放原参数 |
| 未发布会话过期 | 410 | UPLOAD_EXPIRED | 新建上传 |
| 正文或类型错误 | 413、415 | too_large、JSON_REQUIRED | 修正请求 |
| 繁忙、数据库故障、提交未知 | 503 | busy、storage_failure、commit_unknown | 退避后同参重试 |

### 4.2 对已有 API 的影响

会话 PUT 和 GET 在 data 中增加 publish_status，保持 3.1 的目录和期限规则。已发布文件使所在目录非空。3.2 的校验状态和对象不改写。

## 5. Data Model

### 5.1 UploadSession

| 字段 | PostgreSQL 类型 | 约束 | 业务含义 |
|---|---|---|---|
| publish_status | TEXT | 非空，默认 unpublished | 发布状态 |
| base_version_id | UUID | 可空 | 首次成功时的基准 |
| published_version_id | UUID | 成功必填 | 用于原结果重放 |
| published_at | TIMESTAMPTZ | 成功必填 | 写入时刻 |

### 5.2 新增实体

| 字段 | PostgreSQL 类型 | 约束 | 业务含义 |
|---|---|---|---|
| files.tenant_id / file_id | BIGINT | 联合主键，文件号由序列生成 | 稳定身份 |
| files.folder_id / filename | BIGINT / VARCHAR(255) | 租户内同目录同名唯一 | 路径 |
| files.current_version_id | UUID | 非空 | 当前版本 |
| file_versions.version_id | UUID | 主键 | 全局基准标识 |
| tenant_id / file_id / version_number | BIGINT | 三列联合唯一，序号为正 | 版本历史 |
| manifest_id | UUID | 非空 | 3.2 清单 |
| created_by / created_at | BIGINT / TIMESTAMPTZ | 非空 | 发布者和写入时间 |

### 5.3 ER Diagram

```mermaid
erDiagram
    UPLOAD_SESSIONS ||--o| UPLOAD_MANIFESTS : verifies
    UPLOAD_SESSIONS ||--o| FILE_VERSIONS : publishes
    FILES ||--|{ FILE_VERSIONS : owns
    FILE_VERSIONS }o--|| UPLOAD_MANIFESTS : references
    FOLDERS ||--o{ FILES : contains
```

### 5.4 Constraints

沿用无物理外键约定。应用依靠租户限定、同事务写入与影响行数维护关联。CHECK 限制发布字段组合。历史只追加由应用保证，数据库管理员仍可直接修改。

### 5.5 Index Design

唯一约束生成的索引覆盖按目录查名、按版本定位与按文件查历史。目录判空复用名称索引前缀。验收打印实际计划，不断言优化器固定采用某一节点。

### 5.6 Migration

依次应用 009、010、[011_publish.sql](../../sql/011_publish.sql)。011 在事务内建表并为旧会话添加默认值，不追认任何已发布结果。先迁移再启动新程序。已有正式版本时禁止直接删表回退。

## 6. Publication Algorithm

### 6.1 版本来源

首次创建从上传会话取目录和名称，版本号为 1。更新由 base_version_id 反查同租户文件。发布成功后用 published_version_id 定位原结果，不能按当前版本推断。

### 6.2 完整性前置条件

首次执行要求未过期、verified、同租户同会话同轮次清单存在。缺少已核验清单表示内部不一致，返回存储错误。3.3 信任 3.2 的不可变对象契约。

### 6.3 发布算法

1. 锁定企业和成员，按企业、上传 ID、主体锁定会话。
2. 确定目标目录。已有文件只预读位置，再按目录、文件顺序加锁并复核。目录变化时回滚，从头尝试，最多三次。
3. 检查当前位置写权限。已发布时按原参数重放或拒绝。未发布时执行完整性和期限检查。
4. 数据库生成版本 UUID。新建以唯一键仲裁，更新以当前版本等于基准为条件切换指针。
5. 追加版本、写会话结果，检查各步实际行数，确认 COMMIT 后返回 201。

### 6.4 Complexity Analysis

每次尝试固定次数的 SQL 往返，B 树点查随表规模对数增长。ACL 检查沿祖先链逐级查找。应用只保留常数个标量结果，锁等待时间取决于竞争程度。

### 6.5 大文件处理

SQL 仅取 manifest_id。发布线程不拉取 JSONB 分片数组、不打开对象、不重新计算摘要。100 GiB 文件和空文件走同一提交路径。

### 6.6 边界条件

同名创建不得自动转为更新。UUID 大小写归一。历史版本基准指向仍存在的文件时返回 409 和当前版本。未知 UUID 返回 404。BIGINT 序号溢出回滚。

## 7. State Machine

### 7.1 状态定义

publish_status 仅有 unpublished 和 published。是否可发布还取决于 verification_status、权限和期限。

### 7.2 状态转换

```mermaid
stateDiagram-v2
    [*] --> unpublished
    unpublished --> unpublished: 拒绝或回滚
    unpublished --> published: 提交成功
    published --> published: 同参重放或异参拒绝
```

### 7.3 状态转换约束

不持久化 publishing。未提交的写入由事务锁保护。成功后不允许同一上传再生成版本，重放不修改时间。

## 8. Concurrency & Consistency

### 8.1 两个 PublishUpload 并发执行

同一会话在会话行串行，不同会话更新同一文件在文件行串行。第一笔提交后，第二笔条件更新影响零行并返回 409。首次创建没有可锁行，使用 ON CONFLICT DO NOTHING RETURNING。

### 8.2 发布与移动并发

发布按企业共享、成员共享、会话独占、目录共享、文件独占顺序执行。预读不作为授权依据。锁后发现目录变动时释放整个事务再重试，禁止在持有文件锁时追锁目录。改名不修改基准版本或回写旧名称。

### 8.3 发布与目录删除并发

目录删除取得目录独占锁后重新检查子目录和正式文件。发布先提交则删除得到 409，删除先提交则在该目录首次发布得到 404。

### 8.4 发布与租户解散并发

企业共享锁与解散和 ACL 配置取得的企业独占锁互斥。先提交的解散使后续发布不可见。角色锁保护成员资格。

### 8.5 发布与会话过期并发

新发布在取得目标锁后使用数据库时钟执行 3.1 的 24 小时空闲和 168 小时硬期限检查，判定时刻为该次检查。已发布的结果在会话记录仍保留且当前权限通过时可重放，不延长 TTL。

### 8.6 Transaction Boundary

READ COMMITTED。文件指针、版本、首次发布参数和结果共享一个 PostgreSQL 事务。文件系统不参与事务。返回前发生业务失败时 RAII 回滚。预读位置失效之外的数据库异常不在服务内自动重发。

### 8.7 Idempotency

以租户内 upload_id 串行化，并要求原上传者。比较包含 NULL 语义的 base_version_id。独立请求键与配额待 3.4 实现，现阶段只支持一次上传产生一个正式版本。

## 9. C++23 Implementation Design

### 9.1 模块职责

[路由](../../src/main.cpp) 负责验签、分发和观测。[HTTP 适配器](../../src/upload_http.cpp) 解析请求并映射状态码。[PgUploadWork](../../src/pg_store.cpp) 持有一个事务并落实加锁协议。

### 9.2 核心接口

见 [publish.hpp](../../src/publish.hpp)。`publish_upload(target, base)` 返回 `std::expected<Publication, PublishFailure>`。只有可见的过期基准冲突携带当前版本。

### 9.3 Ownership & Lifetime

| 资源 | 创建者 | 持有者 | 生命周期 | 释放方式 |
|---|---|---|---|---|
| HTTP 请求 | Drogon | 工作任务 | 处理至回复 | 智能指针 |
| 版本参数 | HTTP 适配器 | 当前调用 | 同步调用期间 | 值析构 |
| PGresult | libpq | 事务局部对象 | 读取结果期间 | PQclear |
| 连接 | 连接池 | Lease | 每次尝试 | 健康空闲连接归池，其余关闭 |
| 清单 | 校验线程 | 数据库 | 覆盖版本使用期 | 后续 GC 核对引用 |

### 9.4 Threading Model

事件循环完成路由分发。数据库线程执行同步 SQL。复用上限 32 的任务容量和两条池连接，饱和返回 503。发布无文件 I/O 和后台摘要任务。

### 9.5 Error Handling

业务错误由 expected 返回。异常区分 StorageFailure 与 CommitUnknown。位置变化只在写操作之前触发重试。提交结果未知直接返回 503，不删除对象。

## 10. Security & Multi-Tenancy

### 10.1 Trust Boundary

| 信息 | 来源 | 是否可信 | 服务端验证方式 |
|---|---|---|---|
| user_id | JWT | 验签后接受 | 复核成员和上传者 |
| tenant_id | URL | 否 | 企业状态与成员关系 |
| upload_id | URL | 否 | 企业及主体条件 |
| base_version_id | JSON | 否 | 格式、租户、当前目录及版本 |
| 清单 | PostgreSQL | 受约束 | 同会话、同轮次且 verified |

### 10.2 Authorization

上传会话只证明来源。创建检查会话目录，更新和成功重放检查目标文件当前位置。禁止访问时隐藏资源，只读返回 403。客户端无法直接指定发布者、清单或存储路径。

## 11. Failure Recovery

| ID | 故障注入点 | 数据库状态 | 存储状态 | 恢复方式 | 客户端结果 |
|---|---|---|---|---|---|
| F01 | 指针写入后版本插入零行 | 全部回滚 | 保留清单 | 修复后重试 | 503 |
| F02 | 最后一次写入后杀进程 | 回滚到 v7 | 保留清单 | 重启后重试 | 断连 |
| F03 | COMMIT 结果未知 | 已提交或未提交 | 保留清单 | 同参数重放 | 503 或断连 |
| F04 | 已成功但响应丢失 | 保留原结果 | 已引用 | 重放原结果 | 201 |
| F05 | 另一发布抢先提交 | 保留赢家 | 失败方仍有候选 | 用户比较差异 | 409 |
| F06 | 目录在等待中变化 | 本次回滚 | 保留清单 | 限次重新定位 | 重新鉴权或 503 |

### 11.1 Resource Cleanup

正常提交释放行锁。业务失败、异常或进程终止分别由工作单元和数据库清理事务。发布不创建临时文件。失败上传清单须等过期和引用复核后再由后续 GC 处理。

## 12. Tradeoffs & Alternatives

| 决策 | 方案 A | 方案 B | 最终选择 | 理由 | 代价 |
|---|---|---|---|---|---|
| 当前版本 | 文件指针 | MAX 序号 | A | 竞争位置稳定 | 每次多写指针 |
| 创建 | 名称唯一约束 | 独占目录 | A | 无关文件可以并发 | 处理冲突结果 |
| 更新 | 预读、按序加锁复核 | 直接锁文件 | A | 延续目录锁协议 | 移动频繁时重试 |
| 目标身份 | 版本 UUID | 路径和序号 | A | 避免同名重建误覆盖 | 多一次定位 |
| 重放 | 会话存结果 | 独立请求表 | A | 一次上传一次发布 | 依赖记录保留期 |
| 提交未知 | 同参客户端重试 | 服务自动重试 | A | 避免故障时放大压力 | 额外往返 |

当移动竞争造成明显尾延迟时评估元数据代次。需要独立重放窗口和计费时进入 3.4。

## 13. Acceptance Criteria

执行 [check_publish.py](../../tools/course/check_publish.py) 所在的 `./check 3.3`。锁竞争通过 PostgreSQL 实际阻塞 PID 证实。

### AC-01 同名首次创建

**Given** 两个已校验会话同目录同名。**When** 并发空基准发布。**Then** 一个 201 和一个 NAME_TAKEN，只有一个 v1，目录删除被拒绝。

### AC-02 正常更新

**Given** 已有正式文件。**When** 每次以最新版本 UUID 更新。**Then** file_id 不变，历史与序号递增至 7。

### AC-03 完整性与回滚

**Given** 会话尚未校验或版本写入被触发器跳过。**When** 发布。**Then** 分别返回 409 或 503，不留下新指针。

### AC-04 路径变动

**Given** 移动事务尚未提交。**When** 发布基于旧路径等待，移动到拒绝访问的目录后提交。**Then** 发布返回 404，改为只读后 403，授权写入后可更新且保留新名称。

### AC-05 竞争 v7

**Given** 两个独立上传都基于 v7。**When** 并发发布。**Then** 只有一个 v8，引用赢家清单，失败者 409 并得到 v8 身份。

### AC-06 进程崩溃

**Given** 最后一条会话更新在触发器中等待。**When** 杀死 API 并等待连接退出。**Then** 主库仍为 v7，候选 verified 且 unpublished，重启后重试满足 AC-05。

### AC-07 越权与过期

**Given** 无凭证、非上传者、错误租户或已过期未发布会话。**When** 请求发布。**Then** 分别得到 401、404、404、410。

### AC-08 重复请求

**Given** 原发布得到 v8，另一会话已产生 v9。**When** 重放原请求。**Then** 返回原 v8，修改基准返回 409，撤权后不得获取历史结果。

### AC-09 历史关卡回归

**Given** 临时集群和测试目录。**When** 运行 `./check 3.3`。**Then** 先执行 `./check 3.2` 和所有前置回归，再验收 3.3。F03 未直接模拟 COMMIT 回包丢失。

## 14. Observability

### Metrics

| Metric | 类型 | 单位 | 含义 |
|---|---|---|---|
| elapsed_ms | 请求日志 | 毫秒 | 从分发到回复 |
| HTTP status | 日志分类 | 次 | 按结果统计冲突和异常 |
| 0.1 恢复时间 | 测试输出 | 秒 | 终止至确认唯一 v8，含重启与竞争 |

### Logging

使用 request_id、operation=publish_upload、status、elapsed_ms。错误码见响应。禁止记录令牌、文件内容和文件名。未接入独立指标采集服务。

## 15. Risks & Open Questions

| ID | 问题 | 风险 | 候选方案 | 当前倾向 |
|---|---|---|---|---|
| Q1 | 会话清理后重放 | 失去历史结果 | 独立记录或延长保留 | 3.4 定义 |
| Q2 | 多目录移动 | 锁顺序反转 | 按目录 ID 排序 | 移动功能落地时统一 |
| Q3 | 真实提交断连 | 结果不确定 | 数据库代理故障注入 | 保留 503 协议，补专项测试 |

## 16. References

- [发布与可见性契约](../../AVAILABILITY.md#发布)
- [第 3 关面试手册](../interview-level-03.md)
- [PostgreSQL 事务隔离](https://www.postgresql.org/docs/current/transaction-iso.html)
- [PostgreSQL 显式锁与死锁](https://www.postgresql.org/docs/current/explicit-locking.html)
- [PostgreSQL INSERT 与 ON CONFLICT](https://www.postgresql.org/docs/current/sql-insert.html)
