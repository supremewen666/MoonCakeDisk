# Stage 4.4 历史版本保留与读取租约

## 0. INTENT

[Issue #13](https://github.com/supremewen666/MoonCakeDisk/issues/13) 对应 [Gap 4.4](../../ARCHITECTURE.md#L142)。项目所有者选择清单级引用计数并授权 Codex 完成此子关。沿用 [协作规则](../../AGENTS.md)，修改范围为 check、src/ 下载路径、sql/014_read_leases.sql、tools/course/、架构与可用性文档及本关 SPEC 和面试手册。

## 1. Background & Motivation

4.3 能在发布 v8 后继续下载 v7，却没有过期边界。若仅依赖保留期，最后一秒获准的下载可能丢失下一片。若每次读都增加永久计数，进程崩溃又可能泄漏引用。

## 2. Requirements

已确认 D1 每条非空流持有有限租约，D2 主库计时并用本地单调时钟控制停止，D3 共享准入与独占回收，D4 短暂失败可在已确认期限内重试，D5 按 Manifest 计持久引用。暂定保留 168 小时、租约 30 秒。物理回收与配额释放不在本关。

## 3. System Architecture

```mermaid
flowchart LR
    C[客户端] --> A[HTTP 鉴权]
    A --> Q[有界 SQL 队列]
    Q --> P[(PostgreSQL 主库)]
    Q --> E[连接 EventLoop]
    E -->|续租或释放| Q
    E --> M[(MinIO)]
    G[回收判定] --> P
```

## 4. API Contract

沿用 [4.3 GET](stage_4.3.md#4-api-contract)。鉴权后检查指定版本。到达截止点返回 410 version_expired 和 private, no-store，无版本头、区间头与回源。未授权仍按 401 或 404 处理。客户端丢弃旧临时文件，移除 version_id 和 Range，重新获取最新版。空文件和 416 不分配租约。已有连接失租时关闭传输，已经发出的字节无法撤回。

## 5. Data Model

```mermaid
erDiagram
    FILE_VERSIONS ||--|| VERSION_LIFETIME : tracks
    FILE_VERSIONS ||--o{ READ_LEASES : protects
    UPLOAD_MANIFESTS ||--o{ FILE_VERSIONS : supplies
    UPLOAD_MANIFESTS ||--o| MANIFEST_REFS : counts
```

版本和清单只追加。生命周期以 tenant_id 和 version_id 定位，retain_until 为空代表当前版。ref_count 统计未释放的版本，候选清单尚无计数行。租约主键追加 lease_id，防止旧任务误释放新流。沿用应用层关联，跨清单复用对象尚不支持。

## 6. Core Algorithm

发布 INSERT 触发器在原事务内锁定前一版生命周期，写主库当前时间加保留期，登记新版本并增加清单计数。重放不经过 INSERT。下载在准入事务中验证期限，按区间取得分片并插入租约。提交后才访问 MinIO。

后台调用 retire_version(tenant, version) 时，仅过期、尚未释放且无活跃租约的版本可以扣减一次。返回 true 表示本次扣到零。false 既可能是未满足条件，也可能是还有其他引用。零计数禁止重新登记。保留版本墓碑。11.4 仍需检查其他对象引用并持久化回收任务。

## 7. State Machine

```mermaid
stateDiagram-v2
    [*] --> Active: 准入提交
    Active --> Active: 续租确认
    Active --> Retry: 未确认
    Retry --> Active: 安全期限内成功
    Retry --> Lost: 到期或明确失租
    Active --> Lost: 明确失租或超时
    Active --> Released: 正常完成
    Retry --> Released: 完成
    Lost --> [*]: 关闭连接
    Released --> [*]: 删除租约或等待 TTL
```

## 8. Concurrency & Consistency

```mermaid
sequenceDiagram
    participant A as 下载
    participant P as 主库
    participant G as 回收
    A->>P: FOR SHARE 生命周期行，插入租约
    G->>P: FOR UPDATE 同一行，等待
    A->>P: COMMIT
    G->>P: 新语句检查活跃租约
    P-->>G: 拒绝回收
    A->>P: 旧版到期后凭原 lease_id 续租
```

READ COMMITTED 的语句快照要求先等锁，再单独查询。空租约集合本身没有可锁的行。最新请求先锁文件再解析指针，固定版本只需锁生命周期。续租依次锁生命周期与租约并重验有效期。释放只删除本流记录。没有事务跨越对象 I/O。

## 9. C++23 Implementation Design

[DownloadWork](../../src/pg_store.cpp) 返回自有值。[Stream](../../src/download.hpp) 在连接循环内管理截止、重试和发包。定时器用 weak_ptr，过期回调检查所属轮次。每次从请求发出前开始计时，TTL 的 1/3 尝试续租，9/10 为停止点。失败每 250 ms 重试，确认前保留旧界限。独立截止定时器和每次收发检查防止迟到结果恢复旧流。析构通过有界队列尽力释放，排队失败由 TTL 兜底。

## 10. Security & Multi-Tenancy

JWT、当前成员、目录 ACL 和租户文件归属先于 410。租约 UUID 只在服务内使用。测试时钟仅在临时库替换，HTTP 无时间参数。部署时将回收函数执行权限限制给维护角色。

## 11. Failure Recovery

先停旧写入者，在 013 后应用 [014](../../sql/014_read_leases.sql)，再启动新版。历史替换时间用后继版本 created_at 近似，旧数据缺少准确提交时间。事务失败一起回滚。未确认的续租可能已提交，客户端仍按原截止停止。过期租约不再保护内容，当前版残留行的定期清扫留给后台任务。

## 12. Tradeoffs & Alternatives

| 选择 | 收益 | 代价与替换条件 |
|---|---|---|
| 清单计数 | 每版一次计数，允许整份共享 | 部分分片跨清单复用前需引入对象级保护 |
| 共享行锁 | 多读并行，回收协议可验证 | 热点锁有成本，压测后再对照 SERIALIZABLE 与重试 |
| 短租约 | 服务崩溃后保护有上界 | 数据库失联过久会中断下载，续租写入随活跃流增加 |

## 13. Acceptance Criteria

执行 `./check 4.4`，快速入口为 `./check 4.4 fast`，提示为 hint 和 hint2。定位 [4.4-01](../../tools/course/check_leases.py)。

| Given | When | Then |
|---|---|---|
| v7 租约已插入未提交 | 时钟推进到保留截止，GC 竞争 | 观察真实阻塞，放行后拒绝回收 |
| 第三片已从 MinIO 返回，代理暂扣 | 新请求续传 v7 | 410 且无额外 GET，原流续租后完整读出 |
| v7 引用释放 | 再次回收并重试 | 计数保持 0，410 可识别，从零读回 v8 |
| 两版共享清单，模拟崩溃遗留租约 | 时钟推进到 TTL 边界 | 计数 2 降到 1，仍不可删 |
| 明确失租或持续 SQL 异常 | 第三片仍在途 | 正确前缀后短读，租约最终释放 |

## 14. Observability

验收记录 API PID、锁等待双方、回源字节、计数、重试序列和单调耗时。测试 TTL 为 3 秒。生产出现 read lease renewal unconfirmed 时检查数据库队列和主库连接。

本次 macOS arm64、PostgreSQL 17.12、真实 MinIO 单实例完整回归中，API 52269 的第三片在代理等待，PostgreSQL 52317 等待 52270。v7 新请求 410，原流完整，清单计数 1 → 0，客户端从零重下 281856 B 的 v8，无 MinIO DELETE。屏障至恢复共 1.127 s。强制租约过期和触发器持续拒绝续租分别在 1.003 s 和 2.704 s 收到短读，前缀均为 131072 B，最终租约为空。SQL 异常模拟续租不可用，未断开主库网络。

在回滚事务中额外插入一万版和一万条背景租约，ANALYZE 后执行 EXPLAIN (ANALYZE, BUFFERS)。以下是单会话单次观测，前两项含目标版本子查询。不能据此推断并发吞吐。

| 操作 | 执行计划关键节点 | 执行时间 |
|---|---|---|
| 生命周期共享锁 | Index Scan version_lifetime_pkey | 0.024 ms |
| 清单计数读取 | Index Scan manifest_refs_pkey | 0.010 ms |
| 活跃租约存在性 | Index Scan read_leases_pkey，过滤 expires_at | 0.009 ms |

## 15. Risks & Open Questions

安全余量依赖可控时钟漂移和进程调度，无法覆盖任意主库时钟跳变或系统挂起。0.4 只覆盖单实例及逻辑回收。未执行物理 DELETE、跨实例接管、主库切换或容量压测。租约时长需按后续延迟分位数调优。

## 16. References

[0.4 契约](../../AVAILABILITY.md#L33) · [PostgreSQL 17 行锁](https://www.postgresql.org/docs/17/explicit-locking.html#LOCKING-ROWS) · [隔离级别](https://www.postgresql.org/docs/17/transaction-iso.html) · [面试手册](../interview-level-04.md)
