# Stage 8 · Nginx 分流、摘除与租户限流

## 0. INTENT

B2，Gap 8.1–8.3，沿用 [Stage 7](stage_7.md) 人员和授权。仅修改 deploy/b2、tools/course 网关及双进程夹具、check、两关文档和总案进度。Codex 实现及自审，所有者审批契约。仅在回环地址验证候选入口，保留原直连接口。

[B2 详细架构与六项决策](b2-architecture.md) · [Docker 实验](../b2-docker.md)

## 1. Background & Motivation

两台 API 能恢复状态，但客户端无法预知故障落在哪台。网关应让新请求到达可用节点，已经交付的字节只能由客户端决定保留多少。

## 2. Requirements

连接拒绝后 2 s 内由 B 提供正确续传和新读。双端停机后 2 s 内串行十次请求最多各试一个节点一次，B 恢复后在故障起点 4 s 内取到正确内容。超额返回 429，不消耗另一租户额度。吞吐只作观察。

## 3. System Architecture

```mermaid
flowchart LR
    Sandbox -->|mTLS + JWT| Nginx
    Nginx --> A
    Nginx --> B
    Nginx -->|主节点均不可用| Reject[回环 503]
    A & B --> State[(共享主库和存储)]
```

[模板](../../deploy/b2/nginx.conf.in) 与 [Compose](../../deploy/b2/compose.yaml) 共用。MCD_EDGE_TLS 目录只放 ca.crt、server.crt 和 server.key。服务端证书应覆盖 127.0.0.1。入口 18443，后端 18081/18082，备用拒绝端点 18083。不要挂载 CA 私钥。

## 4. API Contract

实验入口额外要求专用 CA 的客户端证书。代理保留 Authorization、Range、查询串和 Idempotency-Key，清除 X-Tenant-Id。代理超额 429，证书主体未登记或额度与路径不符 403，备用 503。上游 401、404、416 原样返回。代理不缓存与拼接下载。单次读写空闲 10 s，连接 200 ms，仅适用于回环。5 MiB 请求体与 API 分片上限一致。

## 5. Data Model

```mermaid
erDiagram
    CERTIFICATE }o--|| TENANT_BUCKET : identifies
    UPSTREAM_ZONE ||--o{ PEER : tracks
```

专用 CA 签发 CN=tenant-1、CN=tenant-4，映射到 1 MiB 共享限流区。上游区 256 KiB，只存路由状态。授权和版本数据继续由 API 从主库读取。重启丢失临时额度与失败历史。

## 6. Core Algorithm

```mermaid
sequenceDiagram
    Client->>Proxy: GET latest
    Proxy->>A: JWT
    A-->>Client: 经代理交付前缀
    Note over A: 第三片阻塞，进程退出
    Client->>Proxy: 新请求 v7 Range
    Proxy->>B: 独立授权
    B-->>Client: 206
    Client->>Proxy: GET latest
    Proxy->>A: 连接被拒
    Proxy->>B: 同一未输出的 GET
    B-->>Client: 200 v8
```

## 7. State Machine

```mermaid
stateDiagram-v2
    Eligible --> Excluded: 连接错误或超时
    Excluded --> Eligible: 冷却期届满且新请求到达
    Eligible --> Serving: 成功
    Serving --> Eligible: 请求完成
    Serving --> ShortRead: 流中断
```

两端均摘除时走备用拒绝端点。单次最多 3 跳。未启用 non_idempotent 重放，已送出的 POST 由发布者决定是否原键重试。

## 8. Concurrency & Consistency

单 worker，256 连接，代理一条流至少占前后端各一条。每端 32 活动连接是 16 个流加 16 个控制请求的实验预算，无法保证控制流预留。8 条空闲上游连接。10 r/s 是方便 100 ms 粒度观察的实验速率，burst 16 对应单节点下载槽数。突发按证书租户独立计数，不保证跨网关公平。

## 9. C++23 Implementation Design

API 沿用 Stage 7 二进制。Nginx 以 HTTP/1.1 转发，关闭响应缓冲。验收先检查 nginx -t、mTLS、两进程 /health，再根据上游地址选定待杀进程。停止由 ExitStack 逆序管理，超时终止。部署启动就绪由 Compose healthcheck 管理，运行期为被动摘除。

## 10. Security & Multi-Tenancy

证书只给出网关计费主体。JWT 仍由 API 校验。替换 40 次租户头不能跨桶，租户 4 证书配租户 1 路径返回 403。审计日志只记时间、请求 ID、状态和上游地址。X-Route 仅限隔离实验，公网接入前去除。生产需另行确定证书生命周期和动态租户注册。

## 11. Failure Recovery

暂时拒绝可避免每次请求都拨号。连接错误后 2 s 冷却，按秒级时钟和下一次请求触发恢复。服务返回业务 503 不视为连接失败。回撤停止网关，使用已验证的内网直连路径，客户端继续按落盘偏移恢复。

## 12. Tradeoffs & Alternatives

| 选择 | 收益 | 代价与撤回条件 |
|---|---|---|
| 被动失败计数 | 无额外探测流量 | 首次尝试可能失败，若必须在请求前摘除则改主动健康检查 |
| mTLS 专用入口 | 测试可验证独立租户桶 | 仅两个预置主体，无法直接覆盖动态开户 |
| 本地 503 备用 | 冷却期可独立观察实际拨号 | 每次拒绝多一次本地跳转，饱和时需测连接预算 |

## 13. Acceptance Criteria

| Gap | Given | When | Then |
|---|---|---|---|
| 8.1 | 相同 JWT 和 URL | 直连和代理读跨片、单字节、匿名、越权和越界 | 两端均有请求，状态、正文、版本、范围、长度、认证挑战一致 |
| 8.2 | 第三片阻塞且前缀已同步 | 提交后杀 A | 短读，新请求由 B 返回 v7 尾段和完整 v8，冷却期不再调用 A |
| 8.3 | 证书与租户桶已配置 | 突发 40，停双端，重启 B | 429 无上游，另一租户成功，双端调用有界，恢复后返回原版 206 |

## 14. Observability

macOS arm64，dev Debug，Nginx 1.28.3 启用 http_ssl_module 和 PCRE2，Redis 7.2.7、PostgreSQL、MinIO。可指定 NGINX_BIN，或使用 PATH、build/b2/nginx/sbin/nginx。执行 `cmake --preset dev`、`./check 8.3`、`./check 8.3 baseline`，本轮均退出 0。单独运行加 fast、hint 或 hint2。原始记录在 build/b2/full.log 和 benchmark.log。

- 8.1 两端 60630/60771 与直连结果一致。8.2 A 39397、B 39463，第三片阻塞时已落盘 75000 B，杀 A 至续传完成 85 ms。下一次 latest 路由 60851 → 60986，随后只访问 B。v7、v8 逐字节一致，活跃租约归零。
- 8.3 40 次中 24 次 429。双端退出后十次 503 的地址链只含两次失败 API 尝试，分别为 61106 和 61240。B 就绪至首次正确 206 耗时 2948 ms。
- 自审修订了 64 KiB 上游区在本机 16 KiB 页下无法启动的问题，配置 256 KiB 留出超过 8 页的空间。补齐临时 CA 和叶证书扩展，保留客户端严格校验。加入证书与路径不匹配拒绝、恢复后活跃租约归零和预热屏障。首轮失败日志保留在 build/b2。

四条长连接固定版本首字节，每线程预热 10 次后同步，各测 100 次。双直连每端两条。全部启用 L1 和 Redis。代理压测临时设 10000 r/s，单独测试正常限流。每次校验 206、版本和字节，任一失败整组作废。

| 访问路径 | 正确数 | 秒 | QPS | P50 ms | P95 ms | P99 ms |
|---|---|---|---|---|---|---|
| 只访问 A | 400 | 1.314 | 304.3 | 12.012 | 23.278 | 32.319 |
| A/B 直连 | 400 | 1.342 | 298.0 | 10.584 | 32.312 | 42.097 |
| mTLS 网关 | 400 | 1.411 | 283.5 | 12.320 | 25.334 | 31.757 |

### 校验角色修订后复测

./check 8.3 与 ./check 8.3 baseline 均退出 0。build/b2/worker-full.log 中两端为 53037 和 53173。8.2 单独环境续传 72 ms，latest 经过 53232 → 53367。8.3 超额 24/40，十次故障请求对两个主端各尝试一次，B 就绪后 2592 ms 恢复。build/b2/worker-bench.log 中单端、双端、网关各 400 次成功，QPS 为 904.0、884.2、981.8，P99 为 12.793、14.381、7.232 ms。新旧短测排名变化，不能归因于后台线程，更不能据此认为代理能提高吞吐。

## 15. Risks & Open Questions

只证明同机、短窗口、串行故障下的功能。没有证据支持提速。未覆盖并发半开风暴、卡死但仍接受连接、跨机网络分区、完整稳态容量矩阵、生产证书管理和独立评审。Compose 状态见 [部署记录](../b2-docker.md)。不得据此宣称第 0 关整体完成。

## 16. References

[验收程序](../../tools/course/check_gateway.py) · [手册](../interview-level-08.md) · [B2 架构](b2-architecture.md) · [可用性](../../AVAILABILITY.md)
