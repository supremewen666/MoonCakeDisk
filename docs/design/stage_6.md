# Stage 6 · C++23 进程内清单缓存

## 0. INTENT

B1 第二组件，基线 [Stage 5 PR #19](https://github.com/supremewen666/MoonCakeDisk/pull/19) 的 1533eee。Codex 设计、实现与自审，所有者负责契约和复盘。白名单限 src/local_cache.hpp、src/manifest_cache.*、src/redis.* 的配置、src/flight.hpp、check、CMakeLists.txt、tools/course/ 相关测试与压测、本 SPEC、docs/interview-level-06.md。保留发布、鉴权、主库查询、槽位与流式接口。经所有者授权提交 Stage 6 PR，不合并上游。

## 1. Background & Motivation

Stage 5 合并组固定版热读从 2088 降到 1922 QPS。假设复用只读描述能省去 Redis RTT 和重复解码。主库授权、租约和对象 I/O 仍在，收益由实测决定。

## 2. Requirements

关闭为默认。启用时需配置 Redis，启动空缓存，只容纳通过验证的正项。初始实验 1024 项，4 MiB 计费预算，平均每项 4096 B，容纳小切片并用字节上限挡住大切片。默认绝对 TTL 5 s，约为 Redis 基准的 1/12，限制冷项滞留，命中不续期。组件测试用两项，HTTP 过期验证用短 TTL。零错版、零越权，热读吞吐较关闭至少提升 10% 且读与发布 P99 回退不超过 5% 才考虑启用。

## 3. System Architecture

```mermaid
flowchart LR
 A[独立鉴权与租约] --> F[Flights]
 F --> L[进程私有 LRU]
 L -->|缺失或到期| R[Redis]
 R -->|未命中且有许可| P[主库清单切片]
 L --> D[按请求裁剪]
 D --> S[MinIO]
```

## 4. API Contract

GET 与错误语义不变。内部 get 返回只读共享指针或空；put 不接收负项，超限旁路。加载失败交给原来的 503、取消和清理路径。

| 环境变量 | 合法值 | 默认与作用 |
|---|---|---|
| MCD_L1_ENTRIES | 0–65536 | 默认 0 关闭，非零要求 MCD_REDIS_PORT 非零 |
| MCD_L1_BYTES | 1–67108864 | 默认 4194304，限制驻留计费字节 |
| MCD_L1_TTL_MS | 1–60000 | 默认 5000，从成功插入算起 |

配置沿用 [Redis 参数校验](../../src/redis.cpp)，非法值拒绝启动。设置 MCD_L1_ENTRIES=0 重启恢复第五关。再关闭 Redis 端口即恢复原下载事务。无迁移和清库步骤。

## 5. Data Model

沿用 Stage 5 租户、文件、版本、清单及片区间组成的规范正键。不记录请求偏移、授权、租约、响应或最新指针。
```mermaid
erDiagram
  MANIFEST ||--o{ SLICE_KEY : identifies
  SLICE_KEY ||--o| LOCAL_ENTRY : indexes
  LOCAL_ENTRY ||--|{ DESCRIPTOR : owns
```

[LocalCache](../../src/local_cache.hpp) 节点持有正键、不可变描述的共享所有权、到期时刻与计费量。每项按节点大小、键容量、vector 对象和备用容量、所有对象 ID 与摘要的字符串容量计费，再预留 128 B 覆盖部分指针和控制块开销。这个值只用于缓存准入，分配器碎片、哈希桶、历史读者仍持有的内容不纳入精确计量。每个正项沿用 256 片上限，HTTP 最多 16 份在途流，超长选区沿用原路径。

## 6. Core Algorithm

在已合并的加载任务中查本地。命中提升至 MRU，失效摘除，未命中释放锁后查 Redis，必要时按原许可回源。成功后尝试插入，按 LRU 淘汰到满足项数和字节上限。缓存插入失败不得丢弃已经验证的结果。

```text
get(k)  在锁内查索引并读取单调时钟
        now >= until 时删除；其余移动到表首，复制共享指针
put(k)  锁外计算成本，超限旁路
        锁内拒绝对有效同键重复续期
        当项数已满或剩余字节不足，逐次从尾部删除
        插入表首，索引分配失败则撤销新节点
```

命中均摊 O(1)。插入处理 k 片和 e 个淘汰节点，成本含 O(k+e) 的计费与索引操作，以及被释放描述的析构。过期采用访问时删除，未触碰的过期节点可暂时占用容量，不能再被读出。若发现大量过期节点压低命中率，再验证主动清理。

## 7. State Machine

```mermaid
stateDiagram-v2
 [*] --> Absent
 Absent --> Loading: 加入共享任务
 Loading --> Resident: 成功且可容纳
 Loading --> Absent: 失败或超限
 Resident --> Resident: 命中提升
 Resident --> Absent: 到期或淘汰
```

## 8. Concurrency & Consistency

```mermaid
sequenceDiagram
 participant A as 请求甲
 participant F as Flights
 participant L as L1
 participant B as 请求乙
 A->>F: 持独立租约登记
 F->>L: 短锁查询
 L-->>F: 缺失并解锁
 B->>F: 加入同键
 Note over F: 锁外访问 Redis 和主库
 A-->>F: 取消本次等待
 F->>L: 仍有等待者才回填
 F-->>B: 回到连接循环复核租约
```

保持主库提交可见点。旧读跨发布只会回填旧版本身份。并发淘汰不能使已取出的引用悬空。禁止在 LRU 锁内访问外部服务、调用等待者或进入 Flights。

## 9. C++23 Implementation Design

std::list + unordered_map，单互斥量，splice 保持迭代器稳定，均摊 O(1) 查找和提升。shared_ptr<const Descriptors> 在锁外交付，单调时钟可注入。沿用两条缓存工作线程，不改变线程数以避免混淆消除 Redis 往返的效果。

## 10. Security & Multi-Tenancy

沿用主库权限和生命周期检查。相同资源后缀在不同租户隔离。撤权、过期、布局无法确认不可走本地捷径。只在进程内共享，禁止跨信任域使用 Redis。

## 11. Failure Recovery

0.2 预热旧版后丢弃发布响应并阻断 Redis 写入。0.7 热键期间停止 Redis，冷键仍按预算回源，恢复后过期转回 Redis。禁用 L1 重启即撤回。主库切换和多节点另验。

## 12. Tradeoffs & Alternatives

| 方案 | 收益 | 代价与重审条件 |
|---|---|---|
| 不启用 | 无额外驻留和锁 | 保留基线 |
| 单锁严格 LRU | 确定顺序，便于测试 | 热点争锁实测成为瓶颈后再考虑分片 |
| 分片 LRU | 降低跨键争用 | 局部热点可提前淘汰，难以共享全局预算 |

## 13. Acceptance Criteria

| 命令 | Given | When | Then |
|---|---|---|---|
| ./check 6.1 | 容量两项 | 写 A、B，读 A，写 C | 仅 B 被淘汰，超大项旁路，外部引用仍可用 |
| ./check 6.2 | 同后缀跨租户，已热读 | 推进时钟并重放 0.2 | 不串值，过期查询真实 Redis，最新版仍为 v8 |
| ./check 6.3 | 同键请求重叠 | 加载成功、异常、首人取消与重试 | 单次加载，等待者终结，线程检查无竞争 |

## 14. Observability

预登记复用 Stage 5 夹具、种子、四组热读和混合负载。使用实际 GET、切片 SQL、清单容量、HTTP 状态、尾延迟、API CPU 和 RSS。原始记录放在 build/stage6。

### 验收与自审记录

使用 macOS arm64、dev Debug、真实 Redis 7.2.7、PostgreSQL 17.12 与 MinIO。本地日志均在 build/stage6。统一命令 `./check 6.3` 从第一关开始，退出 0。每关另有 fast、hint、hint2，6.3 编译独立的 ThreadSanitizer 二进制并设 halt_on_error=1。6.2、6.3 的 HTTP 实验使用 800 ms 本地 TTL，压测用 5 s。

| 子关 | 实际证据 | 学习 |
|---|---|---|
| 6.1 | A、B、读 A、写 C 后仅 B 消失。小样本每项计费 398 B，字节上限独立触发淘汰，超大项未驱逐热项。weak_ptr 证明最后一个外部引用释放才销毁描述 | 待复盘 |
| 6.2 | 原版同片两读 GET/SQL 为 2/1，red.log 退出 1。修订后 1/1，本地过期后 2/1。注入时钟 99 ms 命中、100 ms 到期。两个同后缀租户键各自命中。热读撤权 404，过期 410，均未再取对象 | 待复盘 |
| 6.3 | 8 线程共 24000 次并发循环，16 位等待者覆盖首人取消和异常后重试。组件 TSan 无报告。API 16253 下取消真实 PostgreSQL 后端 16254 的查询，8 个等待者都收到 503，重试只执行一次切片，再读命中 | 待复盘 |

- 0.2 先读 v7，随后保留 Redis 旧指针并拒绝 SET，丢弃发布响应、同键重试，核对 v8 全文、版本数和配额耗时 60 ms。0.7 关闭 Redis 后热键无切片 SQL，冷键增加一次。重启进程 16327 后，等待回填和再一次本地到期，确认真正命中 Redis 共 1.647 s，结束时租约归零。无跨节点结论。
- 审查了 [加载入口](../../src/manifest_cache.cpp) 的锁顺序、共享引用、重复插入与异常清理。索引借用链表键，必须先擦除索引。缓存分配失败旁路。主库锁和 LRU 锁未跨越 Redis 请求。保留单锁方案，未证明分片锁有收益。
- Shell 测试发现 hint2 在中文句号旁解析变量失败，改为显式花括号。三关两级提示复测 6 项均通过。这一修正仅涉及提示分支。
- 复现见 [组件测试](../../tools/course/check_l1.cpp)、[HTTP 故障夹具](../../tools/course/check_local.py)、本地日志 `build/stage6/full.log`。TSan 覆盖缓存和合并表组件，未对整个 Drogon 与外部库做插桩。

发布前复核发现 Stage 5 可接受 l1 标签但不会启用 L1。现由 shell 与 Python 分层拒绝该组合，Stage 6 入口显式开启 L1。

### 串行对照

先执行 `./check 6.3 baseline`，随后依次设置 STAGE5_MODE 为 off、redis、merged 执行 `./check 5.8 baseline`。依次表示 L1 加合并和 Redis、全关、仅 Redis、Redis 加合并。四组均为同机 281856 B 五片文件，四客户端长连接各预热 1 s、测量 5 s。每格为有效 QPS / 完成 P99 ms。混合扫描另用种子 28133，64 并发栏记录 503，发布 P99 取 400/s 短窗口的十次发布成功样本。

| 模式 | 最新首字节 | 固定首字节 | 全读 | 跨片 | 64 并发拒绝 | 发布 P99 ms | 退出码 |
|---|---|---|---|---|---|---|---|
| off | 1188.9 / 9.043 | 963.0 / 15.015 | 199.7 / 238.346 | 251.1 / 90.899 | 153/200 | 2.887 | 0 |
| redis | 420.3 / 44.208 | 580.4 / 22.474 | 216.1 / 50.325 | 423.0 / 21.659 | 145/200 | 4.286 | 0 |
| merged | 394.9 / 38.512 | 437.8 / 30.935 | 164.2 / 130.790 | 423.1 / 19.907 | 147/200 | 6.896 | 0 |
| l1 | 1217.8 / 8.104 | 746.0 / 15.935 | 138.2 / 148.179 | 203.5 / 111.117 | 139/200 | 3.048 | 0 |

固定版 merged 组 2195 次请求，Redis 记录 1814 次命中和 0 次未命中，API CPU 51.66%，采样峰值 RSS 13.91 MiB。固定版 l1 组 3738 次请求，Redis 记录 1 次命中和 0 次未命中，API CPU 65.66%，采样峰值 RSS 20.73 MiB。

L1 相对全关闭的四组吞吐变化依次为 +2.4%、-22.5%、-30.8%、-19.0%。保留显式开关，默认关闭。本地原始对照记录 `build/stage6/comparison.json` 含 SQL、源站字节、混合请求响应与耗时。每配置一次短测，未做长稳态、Worker 数量扫描或独立压测机对照。不可据此归因线程数或声称生产加速。

## 15. Risks & Open Questions

功能验收与本地自审通过，学习待复盘。计费上限不代表进程 RSS 上限。单机样本不能证明长期容量。

### Stage 7 Handoff

B2 双 API 应给每个进程独立的 L1 与 Flights，共用主库、Redis 和 MinIO。优先验证单实例退出、另一实例重新鉴权续传与冷缓存启动。跨实例同键可能各执行一次回源。两台实例的许可上限应按主库总连接预算重新定标。进入下一批次前核对 B1 学习进度。

## 16. References

[面试手册与课程对照](../interview-level-06.md) · [Stage 5](stage_5.md) · [架构](../../ARCHITECTURE.md) · [可用性](../../AVAILABILITY.md)
