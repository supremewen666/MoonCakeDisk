# Stage 7 · 两个 API 共享持久状态

## 0. INTENT

B2，Gap 7.1–7.3，基于 [Stage 6 PR #20](https://github.com/supremewen666/MoonCakeDisk/pull/20) 的 d4d3258。所有者授权开启 B2，Codex 设计、实现、自审。修改白名单为 CMakeLists.txt、main.cpp 测试宏、check、tools/course 集群及入口、deploy/b2、阶段进度与本关 SPEC 和手册。补充 main.cpp 校验角色开关与 Docker 实验入口。保留数据库结构、HTTP 业务契约、单机默认行为和已有草稿。学习独立待复盘。

[B2 详细架构与六项决策](b2-architecture.md) · [Docker 实验](../b2-docker.md)

## 1. Background & Motivation

4.3 验证同进程续传。若 API 在 COMMIT 后、回复前退出，进程内记录无法回答另一节点的重试。验证目标是拿掉 A 的全部内存，B 仍能恢复结果与版本。

## 2. Requirements

两个独立进程、共享主库、同一桶、共享 Redis、独立 L1。零越权、零重复结算、零错版。测试闭环以内容和事务快照为准。保留单进程对照。

## 3. System Architecture

```mermaid
flowchart LR
    Client --> A[API A + L1]
    Client --> B[API B + L1]
    A & B --> PG[(PostgreSQL)]
    A & B --> Redis
    A & B --> MinIO
```

[Compose](../../deploy/b2/compose.yaml) 采用 Linux host 网络以沿用回环监听。宿主提供完成迁移的主库、MinIO 桶和可选 Redis。MCD_API_IMAGE 指定含 /usr/local/bin/mooncakedisk 和 curl 的 Linux 镜像，MCD_SERVICE_ENV 指向共享私有配置文件，提供 PGHOST、PGDATABASE、PGUSER、凭据、MCD_S3_ENDPOINT、MCD_S3_REGION、MCD_S3_BUCKET、MCD_S3_ACCESS_KEY、MCD_S3_SECRET_KEY。MCD_JWT_PUBLIC 指向公钥，MCD_EDGE_TLS 见第八关。配置均用绝对路径。执行 `docker compose -f deploy/b2/compose.yaml up --wait`。仅适用于可信专用宿主。macOS 本轮直接启动原生进程。

## 4. API Contract

沿用 POST uploads/{id}/publish 的原键和原参数，重试返回相同 201 快照。GET files/{id}/content 不指定版本取当前版。续传带 version_id 和 Range，206 校验后追加，404 停止，410 丢弃临时文件重来，503 退避。已开始的流失败时终止。

## 5. Data Model

```mermaid
erDiagram
    FILES ||--o{ FILE_VERSIONS : contains
    FILE_VERSIONS }o--|| UPLOAD_MANIFESTS : references
    FILE_VERSIONS ||--o{ READ_LEASES : protects
    TENANTS ||--o{ IDEMPOTENCY_RECORDS : scopes
```

所有查询带 tenant_id。主库持有指针、版本、租约、配额和幂等结果，MinIO 持有分片。L1、Flights 按进程销毁。客户端保存版本和已同步偏移。

## 6. Core Algorithm

```mermaid
sequenceDiagram
    Client->>A: GET latest
    A-->>Client: v7 前缀
    Client->>Client: fsync 75000 B
    Publisher->>A: publish v8
    A->>PG: COMMIT 指针、配额、幂等结果
    Note over A: 回复前 SIGKILL
    Publisher->>B: 同键重放
    B->>PG: 重新授权并读原快照
    B-->>Publisher: 201 v8
    Client->>B: v7 bytes=75000-
    B-->>Client: 206 尾段
```

## 7. State Machine

```mermaid
stateDiagram-v2
    Streaming --> Persisted: fsync
    Persisted --> Interrupted: short read
    Interrupted --> Authorized: B 验权与授租
    Authorized --> Completed: 范围与摘要通过
    Interrupted --> Restart: 410
```

## 8. Concurrency & Consistency

事务提交是可见点。同键先查幂等记录，再校验 base_version。进程内合并无法跨节点排他。两池各 2 条连接，合计 4，最多同时 2 个切片回源、32 条下载流。测试 L1 合计 2048 项、8 MiB 计费，Redis 32 MiB。部署前从主库总预算扣除其他服务和运维连接，余额至少 4，授权与续租仍可能竞争。未测生产余量。

## 9. C++23 Implementation Design

独立 check_cluster 目标编译 MCD_CLUSTER_TEST。仅成功发布且临时目录存在 arm-publish 才写请求 ID，并最多等待 5 s。此时 handle_publish 已归还事务。生产目标不包含该钩子。B 独立工作目录与端口，启动前没有 v7 正项。

### 校验任务所有权修订

7.1 原夹具在 B 启动前已完成所有校验，未覆盖 A 仍在校验的并发时序。PgVerificationQueue::recover 原本只适合单消费者。本轮在 MinIO GET 上设置屏障，启动 B 并核对状态迁移，修复前 worker-red.log 退出 1，记录一次 verifying → pending。明确指定 A 的 MCD_VERIFIER=1，B=0 后，worker-green.log 退出 0，回退零次。未配置时仍按单机启动，非法值拒绝启动。

该开关只适用于受控拓扑。两个进程若都启用仍可重现。A 故障时待校验任务可积压，重启 A 前必须排除旧消费者。后续 11.2 验证租约、代次和迟到写。历史问题见 [#3](https://github.com/supremewen666/MoonCakeDisk/issues/3)，本轮未向外发布新记录。

## 10. Security & Multi-Tenancy

91 属于租户 4，直接访问租户 1 两端均应拒绝。B 重新验证 JWT 和当前 ACL。权限拒绝不返回版本与区间。日志不记录凭证。

## 11. Failure Recovery

第三片已从 MinIO 读出但尚未交给 A 时杀进程，原流须短读。遗留租约等数据库时间到期，测试临时库 3 s，生产仍为 30 s。物理回收留 11.4。撤回先停止分流，恢复单进程。

## 12. Tradeoffs & Alternatives

粘性路由减少冷启动却无法恢复已退出进程。双进程共享数据库复用已有事务，代价是连接和缓存预算成倍增长。只有测到主库饱和才评估额外协调或扩池。

## 13. Acceptance Criteria

| Gap | Given | When | Then |
|---|---|---|---|
| 7.1 | 双 PID 就绪 | A 建目录，B 查询，另一租户访问 | 名称一致，两端 404 |
| 7.2 | Redis 保留旧指针且 SET 被拒 | 读到提交快照与回调屏障后杀 A | 客户端未收响应，B 原键恢复，8 个版本和 8 份清单，v8 引用 1，累计 431919 B |
| 7.3 | 甲已 fsync 前半 | 发布并终止 A | B 返回正确 206，甲乙分别逐字节等于 v7 与 v8，旧租约到期 |

## 14. Observability

运行 `./check 7.3` 包含历史回归。单关追加 fast、hint、hint2。[验收源码](../../tools/course/check_cluster.py) 输出 PID、版本、偏移、租约、请求 ID、SHA-256 和从杀进程到重放及续传完成的时间。性能对照见 [Stage 8](stage_8.md)。

本轮完整回归退出 0。7.1 PID 38574/38640 同时在线，目录互见和隔离通过。7.2 PID 38746 提交后被杀，38818 在 68 ms 内恢复原结果。7.3 PID 38940/39011，杀 A 到 B 返回完整尾段 73 ms，v7 SHA-256 为 cb681662f5e4a078c27350af5923683698f4b5b16317247b9b196d6d3045e99b，v8 为 81e8ca3857072d8a46de2797b6b6e330c61b6785a8ea359ec120889ce362ecf2。重试未改变清单引用，旧租约到期且活跃数为零。证据在本机 build/b2/full.log。

校验角色修订后重新执行 ./check 8.3，退出 0，见 build/b2/worker-full.log。7.1 B 启动时零回退，7.2 重放 67 ms，7.3 续传 89 ms，两个版本哈希与前轮一致。

## 15. Risks & Open Questions

同机双进程不能证明跨主机恢复。Docker 运行状态见 [部署记录](../b2-docker.md)，原生进程证据独立。未注入主库切换、物理对象丢失、全链路公平性或长稳态压力。B1 复盘尚未确认，B3 待后续安排。

## 16. References

[架构](../../ARCHITECTURE.md) · [可用性](../../AVAILABILITY.md) · [第一阶段](phase-1-baseline.md) · [Stage 6](stage_6.md) · [手册](../interview-level-07.md)
