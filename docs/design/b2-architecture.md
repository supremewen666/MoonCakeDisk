# B2 架构导读 · 两台 API 如何接住一次中断

基线 d4d3258 加本地 B2 改动。配合 [Stage 7](stage_7.md)、[Stage 8](stage_8.md)、[Docker 实验](../b2-docker.md)、[7 问答](../interview-level-07.md)、[8 问答](../interview-level-08.md) 阅读。下文用项目所有者提供的《Designing Distributed Systems》模式清单做事后审查。原实现的直接依据是可用性契约 0.2、0.3 和第二阶段验收矩阵。没有证据表明此前逐章依照原书设计。

## 一张白板图

```mermaid
flowchart TB
  Client["甲 已同步 v7 前缀 / 乙 要最新"] -->|mTLS + JWT + Range| N["Nginx 单入口 · 18443"]
  N --> L["证书和路径匹配 → 租户桶 → RR"]
  L -->|18081| A
  L -->|18082| B
  L -->|两端不可用| R["18083 只返回 503"]
  subgraph A["A 进程"]
    EA["Drogon EventLoop ×2"] --> QA["数据库队列 → 池 ×2"]
    QA --> MA["Flights → L1 → Redis 查询"]
    VA["唯一 Verifier"] --> QA
  end
  subgraph B["B 进程"]
    EB["Drogon EventLoop ×2"] --> QB["数据库队列 → 池 ×2"]
    QB --> MB["Flights → L1 → Redis 查询"]
  end
  QA & QB --> PG[("PG 主库 · ACL、指针、幂等、配额、租约、清单")]
  MA & MB --> RD[("Redis · 只缓存描述")]
  MA & MB -->|两级未命中再取切片| PG
  EA & EB -->|每进程独立 curl Multi| S[("MinIO · 持久字节")]
  VA -->|事务外校验| S
```

端口对应 Compose，原生测试随机分配。图中 QA、QB 表示各进程的数据库工作，Verifier 是单独的线程，直接调用同一进程的仓储和连接池。缓存命中仍要读对象。实际持有关系见 [main.cpp](../../src/main.cpp)、[download.hpp](../../src/download.hpp)、[manifest_cache.cpp](../../src/manifest_cache.cpp)、[pg_store.cpp](../../src/pg_store.cpp)。

## 六个设计决策

| 子关与模式 | 约束、选择及收益 | 替代方案和代价 | 何时重新选型 |
|---|---|---|---|
| 7.1 Stateless Service、Replicated Service | 在线请求可换节点，两个进程共用 PG 和 MinIO，进程退出仅丢本地加速状态及在途资源。校验明确归 A | 粘性会话提高命中但 A 死后仍得从共享状态恢复。两套 Verifier 会互相重置任务 | 需要校验高可用时引入任务级租约、递增代次和条件提交，另验 11.2 |
| 7.2 Idempotent Receiver | 在同一事务里保存请求结果、版本、指针、配额，重试先核对主体和参数 | Redis 去重与 PG 提交之间存在崩溃窗口，分布式锁也无法告诉 B 原始返回值 | 幂等表膨胀时按客户端最长重试期限评估清理和分区 |
| 7.3 Client-driven Recovery | 客户端固定版本并持久化偏移，B 按现权限重新授租 | 整体重下简单却重复传输。只存偏移可能混版 | 过期返回 410，放弃前缀。工作区快照需要更高层的版本集合 |
| 8.1 Load Balancing | 同权轮询，内网 HTTP/1.1，代理不缓存响应 | least_conn 可适应长短流混合，但连接数不能表示剩余字节。哈希路由能提高局部命中也会聚集热点 | 比较混合流大小、两端排队、命中率及 P99 |
| 8.2 Passive Failover | 首个连接失败后摘除，已开始的流交由客户端重建 | 主动探针减少首次失败代价，但探针误判可能同时踢掉所有节点 | 接受 TCP 后卡死或依赖部分失效时另测。现有 10 s 空闲超时不支持此场景 2 s 接管 |
| 8.3 Rate Limiting、Circuit Breaking | 证书绑定租户，限速控制到达，max_conns 限制活动连接，备用端点限制失败拨号 | 多网关各自计数会放大总额度。共享限流引入远端故障与降级策略 | 需要跨入口总额度时先确定可容忍超发量，再设计共享配额 |

## 从单机到两节点的反例

```mermaid
sequenceDiagram
    participant A as A 校验线程
    participant P as PostgreSQL
    participant B as B 启动
    A->>P: pending → verifying 并提交
    A->>A: 等待分片 GET
    B->>P: 旧代码全表 verifying → pending
    B->>P: 同一 revision 可再次被领取
    A->>P: 迟到结果仍携带同一 revision
```

SKIP LOCKED 在领取事务结束后就不再保护任务。revision 标记业务轮次，同轮两次领取拥有相同值。之前的成功用例等校验结束后才启动 B，遗漏了这个窗口。新增 7.1 在真实分片 GET 屏障内启动 B，用审计触发器记录已提交的回退，修复前 1 次，修复后 0 次。未观察到重复计费，不能把风险写成已经发生的数据损坏。

当前通过部署配置指定 A 的 MCD_VERIFIER=1、B=0，单机默认 1。B 可受理 complete，任务留在主库 pending，A 故障期间校验进度停滞。恢复 A 前确保旧消费者已经退出。误配两个 1 仍然危险。此约束使 API 请求处理具备同质副本特征，整套进程还未完全同质。

## 故障域与证据边界

| 消失的组件 | 仍可依赖什么 | 客户端结果与待验点 |
|---|---|---|
| A | B、PG、MinIO | 0.2、0.3 已测，校验自动接管未实现 |
| 单个网关或整台主机 | 同机实验无第二入口 | 入口仍是单点，不能宣称跨机高可用 |
| Redis | 主库和仍有效的本地描述 | Stage 5–6 单节点已测，双节点联合停机与回源竞争未测 |
| PG、MinIO | 两份 API 都依赖相同权威数据 | 不能从旧缓存推断最新版或伪造正文 |
| 活跃 TCP 流 | 客户端已落盘前缀 | 服务端响应缓冲与客户端 fsync 进度不同，不迁移原连接 |

**容量算例**　两个进程各有 16 个下载槽、两条池连接和一个缓存切片回源许可，算术上限 32、4、2。分流不均时一个节点可提前拒绝。Little 定律 L=λW 只有在稳定窗口、相同边界和平均值下才能使用。假设 200 次/s、平均占槽 80 ms，则平均在途 16。将 P99 代替平均时长无法推算平均占用。

**模式边界**　分片属于文件布局，分布式 Sharding 还需要按键划分所有权与迁移协议。当前每流按顺序取片，没有 Scatter/Gather。curl Multi 属于进程内出站客户端，Nginx 是入站代理，均未部署每副本独立的 Ambassador 或 Sidecar。Compose 编排没有提供共识或数据库复制。请求 ID 能关联局部日志，尚无完整跨服务 Trace。上述扩展不自动进入路线图。

**验收口径**　六项原生功能、Docker 部署、独立评审和本人复盘分开记录。只有拆开这四项，才能区分框架跑通、可部署、可维护和能独立解释。
