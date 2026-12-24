# Stage 4.5 源站中断与第一阶段基线

## 0. INTENT

项目所有者确认按 Endpoint 在进程内共享熔断状态，授权 Codex 完成本关实现、验收、实验、文档及草稿 PR。权限沿用 [AGENTS.md](../../AGENTS.md)。修改范围为 src/object_store.*、src/download.hpp、check、tools/course/、docs/、ARCHITECTURE.md 和 AVAILABILITY.md。

验收约定为真实 MinIO 在传输中停止，已发头的响应短读，未发头返回 503。停机期间限制请求并保留目录查询，恢复后仅一个探测通过，固定版本从本地持久前缀续传且哈希一致。

关联 [Issue #15](https://github.com/supremewen666/MoonCakeDisk/issues/15) 和 [代理短连接缺陷 #16](https://github.com/supremewen666/MoonCakeDisk/issues/16)。

## 1. Background & Motivation

4.4 能在旧版本过期时保护下载。源站瞬时断开仍会中断请求。旧实现停机测试在第三片只尝试 1 次，验收预期最多 3 次。若客户端、API 和存储 SDK 各自无限重试，故障期间调用量会失控。

## 2. Requirements

已确认采用进程内 Endpoint 熔断、有限 GET 重试和客户端续传。保留并发上限、租约、Range 和版本身份。当前试验参数为连续失败 5 次、冷却 5 秒、半开 1 个请求，未来按错误率与尾延迟调整。故障期间目录查询仍可用。

## 3. System Architecture

```mermaid
flowchart LR
    C[客户端] --> A[HTTP 与 ACL]
    A --> P[(PostgreSQL)]
    A --> D[下载流 16 个名额]
    D --> E[ObjectStore Engine]
    V[上传与校验] --> E
    E --> B[端点熔断器]
    B --> M[(MinIO)]
    A --> F[目录查询]
```

## 4. API Contract

沿用 [4.3](stage_4.3.md) 与 [4.4](stage_4.4.md)。首片校验前不承诺成功。首片最终不可用返回 503。已发送 200 或 206 后失败则关闭连接，客户端按 Content-Length 识别短读。重连仍须通过 JWT、ACL、版本归属、保留期和新租约检查。410 时丢弃旧前缀。

## 5. Data Model

无数据库迁移。每个配置端点一个 Engine。OriginCircuit 持有状态、连续失败次数、探测时刻和代号。Transfer 保存进入时的代号及取消检查，ObjectReply.retryable 仅指上游暂时失败。流内 retries 只属于当前片。

```mermaid
erDiagram
    ENGINE ||--|| ORIGIN_CIRCUIT : owns
    ENGINE ||--o{ TRANSFER : schedules
    STREAM ||--o| TRANSFER : awaits
    STREAM ||--|| READ_LEASE : holds
```

## 6. Core Algorithm

对连接失败、DNS 解析失败、收发中断、超时、短读及 500/502/503/504，下载每片最多额外尝试两次。退避从 50–100 ms 增至 100–200 ms，定时器再次检查连接和租约。4xx、错误 Content-Range、摘要不符、队列拒绝、取消都不触发这层重试。单次连接上限 1.5 秒，传输上限 4 秒。PUT 不套用下载重试，丢响应仍沿用条件写与 HEAD 核对。

## 7. State Machine

```mermaid
stateDiagram-v2
    [*] --> Closed
    Closed --> Open: 连续五次暂时故障
    Open --> HalfOpen: 冷却后首个真实请求
    HalfOpen --> Closed: 收到 2xx 至 4xx
    HalfOpen --> Open: 暂时故障重新冷却
    HalfOpen --> Open: 取消归还资格
```

熔断衡量端点可达性，403/404 仍由业务层处理。半开期间其他新调用快速失败。触发打开时增加代号，上一代请求的迟到结果不能关闭新一轮熔断器。已在途的其他请求允许完成。

## 8. Concurrency & Consistency

仅 Multi 线程变更熔断状态和活跃集合。待提交队列和活跃集合各最多 32。退避不占用网络线程或数据库连接，流持续持有下载名额。慢客户端按发送水位推进，单流最多一个分片在途。已在途的分片先完整接收、校验再发送，失败重试不推进游标。

## 9. C++23 Implementation Design

[Engine](../../src/object_store.cpp) 通过弱引用回调观察停止标志和连接状态。取消时摘除 easy handle，再交付一次失败回调。轮询等待上限 250 ms，不承诺硬实时取消。[Stream](../../src/download.hpp) 的停止标志跨线程可读，其余可变业务状态由连接 EventLoop 管理。失败体随回调销毁，定时器只保留流。析构复用租约清理队列，异常退出依靠 TTL。

## 10. Security & Multi-Tenancy

鉴权先于回源，熔断时也不对未授权用户暴露版本。所有租户共用同一配置端点的可达性状态。当前没有租户级公平调度，租户资源预算留待后续。日志和实验结果不保存签名、令牌或临时凭据。

## 11. Failure Recovery

```mermaid
sequenceDiagram
    participant C as 客户端
    participant A as API
    participant M as MinIO
    C->>A: GET 最新版
    A-->>C: 200 和固定版本，前两片
    A->>M: 第三片含重试共三次失败
    A--xC: 关闭连接
    C->>C: 保存连续前缀并 fsync
    C->>A: 新下载
    A->>M: 两次失败后熔断
    A-->>C: 503
    C->>A: 冷却后固定版本 Range
    A->>M: 唯一半开探测
    M-->>A: 恢复
    A-->>C: 206 剩余内容
    C->>C: 校验整文件 SHA-256
```

## 12. Tradeoffs & Alternatives

| 决策 | 收益 | 局限 |
|---|---|---|
| 客户端组件按端点共享 | 同一进程所有连接共享故障历史 | 多进程独立探测，8.3 对照网关治理 |
| 进程内状态 | 局部网络分区不会污染其他实例 | 重启清空故障历史，Redis 协调另有网络依赖 |
| 固定退避预算加抖动 | 控制额外请求，减少同步重试 | 单片最坏等待约 12.3 秒加排队和调度 |
| 保留目录读 | 元数据路径可独立服务 | 下载仍要短暂使用数据库进行鉴权与租约管理 |

## 13. Acceptance Criteria

执行 `./check 4.5` 完整回归，`./check 4.5 fast` 单独跑第四关，hint 与 hint2 定位实现。性能对照另用 `./check 4.5 baseline`。

| Given | When | Then |
|---|---|---|
| 首片从偏移 17 开始 | 代理只发送一半响应 | 再取相同区间，返回字节准确 |
| 第二片已到代理 | 停止临时 MinIO 并放行 | 第三片被拒绝三次，短读 131072 B |
| 源站仍离线 | 新下载且继续施压 | 两次拒绝后熔断，后续不回源，目录 200 |
| 原桶重启 | 冷却后并发请求 | 一次探测，其他 503，续传哈希正确 |
| 16 个客户端占满名额 | 第 17 个到达后关闭全部原连接 | 新请求 503 且无回源，屏障放行前租约清零，后续下载成功 |

## 14. Observability

[故障夹具](../../tools/course/check_outage.py) 记录 API 与源站 PID、真实连接拒绝、断点、传输恢复时长和 SHA-256。[性能基线](phase-1-baseline.md) 记录查询计数、CPU、采样内存及端到端分位数。

完整回归在 API 58315 执行。临时 MinIO 58169 停止，原目录由 58359 重开，未重新上传。代理观察到 3 + 2 次拒绝。客户端短读 131072 B，续传剩余 150784 B，目录查询 200，结束时 read_leases 为空。停机至整文件校验及清理耗时 5.491 s，包含冷却期。v8 的 SHA-256 为 `81e8ca3857072d8a46de2797b6b6e330c61b6785a8ea359ec120889ce362ecf2`。另用 16 条在途下载验证超额拒绝、主动断连和租约归零。

## 15. Risks & Open Questions

当前只验单机无缓存直连路径。0.6 的共享缓存组合故障留在 16.4，跨实例续传留在 7.3。熔断阈值尚未用生产分布标定。未证明长期稳定吞吐或云端 10 万混合 QPS。

## 16. References

[可用性约定](../../AVAILABILITY.md) · [第一阶段验收](../../check) · [面试手册](../interview-level-04.md) · [HTTP Range](https://www.rfc-editor.org/rfc/rfc9110#section-14)
