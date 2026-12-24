## 1. Background & Goals

MoonCakeDisk 需要支持大文件分片上传、并发上传、断点续传以及网络异常后的幂等重试。

服务端需要保证客户端重复提交请求时，已经确认的文件分片不会被破坏，上传进度不会重复累计。

### 功能需求

- 创建上传会话。
- 上传指定分片。
- 查询上传进度。
- 支持乱序与并发上传。
- 支持断线重连和缺失分片补传。
- 支持相同内容的幂等重传。
- 支持上传会话过期与权限失效。

### 非功能需求

- 多租户数据隔离。
- 分片元数据持久化。
- 并发写入一致性。
- 有界请求体、线程池与数据库连接池。
- 服务进程崩溃后的可恢复性。
- 可注入故障的本地测试存储。

## 2. System Architecture

```mermaid
flowchart TB
    C[Client] -->|HTTP API| H[Drogon]
    H --> A[JWT AuthFilter]
    A --> Q[Bounded Worker Queue]
    Q --> U[Upload Service]

    U --> V[参数与分片长度校验]
    U --> SHA[SHA-256]
    U --> W[PgUploadWork]
    U --> O[PendingObject RAII]

    W --> P[(PostgreSQL)]
    O --> S[(Local Test Storage)]

    P -.->|object_id| S

    style U fill:#bfdbfe,color:#111
    style P fill:#bbf7d0,color:#111
    style S fill:#fde68a,color:#111
```

### 技术选型

| 维度 | 选择 |
|---|---|
| Backend | C++23 |
| Framework | Drogon |
| API Architecture | RESTful |
| Transport | 本地 HTTP，生产 HTTPS |
| Authentication | JWT RS256 |
| Authorization | RBAC + ACL |
| Metadata | PostgreSQL |
| Object Storage | 本地测试存储，后续 MinIO/S3 |
| Metadata Serialization | JSON |
| Binary Serialization | application/octet-stream |
| Content Digest | SHA-256 |
| API Contract | HTTP 资源契约，可进一步表达为 OpenAPI |

## 3. API Design

### 3.1 创建上传会话

```http
PUT /api/v1/tenants/{tenant_id}/uploads/{upload_id}
Authorization: Bearer <JWT>
Content-Type: application/json
```

```json
{
    "folder_id": 10,
    "filename": "report.pdf",
    "file_size_bytes": 17825792,
    "part_size_bytes": 5242880
}
```

客户端首次创建前生成 UUID，同一次创建请求的重试复用该 UUID。

| 情况 | HTTP Status |
|---|---|
| 首次创建 | 201 |
| 同 UUID 同参数 | 200 |
| 同 UUID 异参 | 409 |
| 参数非法 | 400 |
| 身份无效 | 401 |
| 目录只读 | 403 |
| 资源不可见 | 404 |
| 会话已过期 | 410 |
| 存储依赖不可用 | 503 |

会话创建参数具有不可变性。

### 3.2 上传指定分片

```http
PUT /api/v1/tenants/{tenant_id}/uploads/{upload_id}/parts/{part_number}
Authorization: Bearer <JWT>
Content-Type: application/octet-stream

<binary data>
```

响应数据：

```json
{
    "code": "OK",
    "message": "success",
    "data": {
        "upload_id": "550e8400-e29b-41d4-a716-446655440000",
        "part_number": 2,
        "size_bytes": 5242880,
        "sha256": "<64位十六进制摘要>"
    }
}
```

| 情况 | HTTP Status |
|---|---|
| 首次保存 | 201 |
| 相同内容重传 | 200 |
| 同号异内容 | 409 |
| 分片编号或长度非法 | 400 |
| 请求体超限 | 413 |
| 媒体类型错误 | 415 |

### 3.3 查询上传进度

```http
GET /api/v1/tenants/{tenant_id}/uploads/{upload_id}
Authorization: Bearer <JWT>
```

```json
{
    "code": "OK",
    "message": "success",
    "data": {
        "upload_id": "550e8400-e29b-41d4-a716-446655440000",
        "folder_id": 10,
        "filename": "report.pdf",
        "file_size_bytes": 17825792,
        "part_size_bytes": 5242880,
        "total_parts": 4,
        "received_parts": 3,
        "received_bytes": 12582912,
        "missing_parts": [1],
        "status": "uploading"
    }
}
```

客户端根据 `missing_parts` 调度补传，根据已确认的进度计算上传百分比、速率和 ETA。

## 4. Data Model

```mermaid
erDiagram
    TENANTS ||--o{ UPLOAD_SESSIONS : owns
    FOLDERS ||--o{ UPLOAD_SESSIONS : targets
    UPLOAD_SESSIONS ||--o{ UPLOAD_PARTS : contains
    UPLOAD_PARTS ||--|| PHYSICAL_OBJECTS : references

    UPLOAD_SESSIONS {
        BIGINT tenant_id PK
        UUID upload_id PK
        BIGINT user_id
        BIGINT folder_id
        VARCHAR filename
        BIGINT file_size_bytes
        BIGINT part_size_bytes
        TIMESTAMPTZ created_at
    }

    UPLOAD_PARTS {
        BIGINT tenant_id PK
        UUID upload_id PK
        INTEGER part_number PK
        BIGINT size_bytes
        BYTEA sha256
        UUID object_id UK
        TIMESTAMPTZ stored_at
    }
```

### UploadSession

| 字段 | 类型 | 约束 |
|---|---|---|
| tenant_id | BIGINT | NOT NULL |
| upload_id | UUID | NOT NULL |
| user_id | BIGINT | NOT NULL |
| folder_id | BIGINT | NOT NULL |
| filename | VARCHAR(255) | 合法单段文件名 |
| file_size_bytes | BIGINT | ≥ 0 |
| part_size_bytes | BIGINT | 1 至 5242880 |
| created_at | TIMESTAMPTZ | 数据库生成 |

联合主键：

```sql
PRIMARY KEY (tenant_id, upload_id)
```

### UploadPart

| 字段 | 类型 | 约束 |
|---|---|---|
| tenant_id | BIGINT | NOT NULL |
| upload_id | UUID | NOT NULL |
| part_number | INTEGER | 0–65535 |
| size_bytes | BIGINT | 正数 |
| sha256 | BYTEA | 32 字节 |
| object_id | UUID | UNIQUE |
| stored_at | TIMESTAMPTZ | 数据库生成 |

联合主键：

```sql
PRIMARY KEY (tenant_id, upload_id, part_number)
```

实际实现采用动态推导 `status`、`received_parts`、`received_bytes` 和 `total_parts`。

我将最大分片数设为 65536，最大单片设为 5 MiB，对应当前单文件上限 320 GiB。这是首版工程限制。

## 5. 分片布局与完整性

设文件总长度为 \(F\)，标准分片长度为 \(S\)。

\[
N=\left\lceil\frac{F}{S}\right\rceil
\]

合法分片编号满足：

\[
0\leq i<N
\]

分片的逻辑偏移量：

\[
Offset_i=iS
\]

预期长度：

\[
L_i=\min(S,F-iS)
\]

服务端验证实际收到的字节长度，并计算 SHA-256。

分片集合满足：

\[
Missing=Expected-Received
\]

缺失集合为空时，状态为 `received`。

## 6. Concurrency & Consistency

### 并发控制

采用 PostgreSQL 联合唯一约束与 Insert-or-Get 策略。

```mermaid
sequenceDiagram
    participant A as Request A
    participant B as Request B
    participant S as Storage
    participant P as PostgreSQL

    A->>S: 写入独立对象 A
    B->>S: 写入独立对象 B

    A->>P: INSERT Part 2
    B->>P: INSERT Part 2
    Note over B,P: 等待唯一键竞争

    A->>P: COMMIT
    P-->>B: 冲突，未插入

    B->>P: 新语句读取已提交摘要
    B->>S: 删除自身候选对象

    alt 内容一致
        Note over B: 返回 200
    else 内容不同
        Note over B: 返回 409
    end
```

### 事务边界

1. 预检会话、权限和有效期。
2. 释放数据库连接。
3. 校验分片长度并计算摘要。
4. 创建独立物理对象并完成写入。
5. 开启新的数据库事务。
6. 复核租户、成员、目录、ACL 和有效期。
7. 竞争分片唯一键。
8. 提交引用或清理候选对象。

### 一致性保证

- 一个逻辑分片最多存在一条有效记录。
- 已确认分片不可被重传覆盖。
- 上传进度基于已提交记录计算。
- 物理文件使用独立 UUID。
- 数据库明确失败时通过 RAII 清理自身对象。
- COMMIT 结果未知时保留候选对象。

## 7. Upload Lifecycle

```mermaid
stateDiagram-v2
    [*] --> Uploading: 创建非空会话
    [*] --> Received: 空文件

    Uploading --> Uploading: 上传或重传
    Uploading --> Received: 分片收齐

    Uploading --> Expired: 超过TTL
    Received --> Expired: 超过TTL

    Uploading --> Invalidated: 目录删除或租户解散
    Received --> Invalidated: 目录删除或租户解散

    Received --> Verifying: Stage 3.2
```

### 混合 TTL

采用你选择的方案 C。

\[
T_{expire}=\min(T_{created}+168h,\ T_{lastProgress}+24h)
\]

首次尚未收到分片时，使用创建时间作为最后进度时间。

| 操作 | 刷新空闲期限 |
|---|---|
| 首次成功保存新片 | ✅ |
| 同内容重复上传 | ❌ |
| 查询进度 | ❌ |
| 创建会话重试 | ❌ |
| 上传冲突或失败 | ❌ |

这里由我补全了续期条件。JWT 和上传会话分别维护独立有效期。

## 8. Failure Recovery

| 故障场景 | 恢复策略 |
|---|---|
| 创建响应丢失 | 同一 UUID 重试 |
| 分片响应丢失 | 查询进度或直接重传 |
| 数据库插入失败 | 回滚并清理候选对象 |
| 物理存储不可用 | 返回 503 |
| 提交结果未知 | 保留对象，重新确认 |
| API 进程崩溃 | 数据库回滚未提交事务，重启后补传 |
| 目录被删除 | 会话失效 |
| 权限撤销 | 按当前 ACL 拒绝访问 |
| 上传超时 | 返回 410 |
| 孤儿对象 | 后续后台 GC 对账清理 |

## 9. Tradeoffs

| 设计问题 | 最终选择 | 代价 |
|---|---|---|
| UUID 与自增 ID | 客户端 UUID | 索引空间更大 |
| 独立幂等键 | 复用上传资源身份 | 必须验证参数一致性 |
| 固定与可变分片 | 固定标准片长 | 灵活性降低 |
| JSON 与原始字节 | 元数据 JSON、正文二进制 | 两种解析路径 |
| 冗余计数与动态聚合 | 动态聚合 | 查询 O(n) |
| Bitmap 与数组 | 临时 Bitmap + 缺失数组 | 大量缺片时响应较大 |
| 会话排他锁与唯一约束 | 联合唯一约束 | 需要处理并发冲突 |
| 固定路径与独立对象 | 独立对象 UUID | 临时存储开销 |
| 固定 TTL 与滑动 TTL | 混合 TTL | 需要额外时间判断 |
| 存储事务与补偿 | RAII + 后续 GC | 存在暂时的孤儿对象 |

---

