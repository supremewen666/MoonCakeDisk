# 第四关面试手册 · 4.1 持久分片与全量下载

[设计与验收](design/stage_4.1.md) · [故障契约](../AVAILABILITY.md) · [第三关](interview-level-03.md)

## 1. 为什么数据库事务成功也不能证明文件完整？

PostgreSQL 保存业务状态和对象的逻辑标识。MinIO 负责持久字节。事务回滚只能撤销数据库变更。上传时按租户和独立 UUID 创建对象，先预留配额，远端写入后再用原令牌登记。API 崩溃可能留下未引用对象，回收前必须检查上传会话和发布引用。

```mermaid
flowchart LR
    U[客户端] --> A[Drogon 控制面]
    A --> P[(PostgreSQL)]
    A --> D[下载数据面]
    D --> M[(MinIO)]
    D --> U
    W[校验 Worker] --> M
    W --> P
```

[DownloadPlan](../src/pg_store.hpp) 只持有版本 UUID、总长度和有序分片值。对象 ID 可以类比逻辑地址，存储服务内部可改变物理位置。一次查询固定清单，后续读取不跟随当前指针跳到别的版本。

## 2. PUT 超时后为什么还要 HEAD？

```mermaid
sequenceDiagram
    participant T as 数据库工作线程
    participant E as libcurl Multi
    participant M as MinIO
    participant W as 校验线程
    T->>T: 提交预留，释放数据库连接
    T->>E: 交接正文与对象键
    E->>M: 条件 PUT
    M--xE: 对象已写，响应丢失
    E->>M: HEAD 同一键
    M-->>E: 长度及可用校验和
    E->>T: 重新入队，复核令牌并登记
    W->>M: 完成上传后按序 GET
    W->>W: 核对分片与整文件 SHA-256
```

HEAD 的 Content-Length 表示对象长度。长度相同仍可能内容不同。可信摘要冲突时拒绝登记，摘要不可用时延迟验证。夹具在 HEAD 后翻转 GET 返回的一个字节，保持长度不变，验证 Worker 报 part_corrupt 且发布返回 409。

```mermaid
stateDiagram-v2
    [*] --> Reserved
    Reserved --> PendingVerification: 登记成功
    Reserved --> Released: 明确失败或预留到期
    PendingVerification --> Verified: 远端重读通过
    PendingVerification --> Failed: 内容不符
    Verified --> Published: 事务提交
```

## 3. C++ 为什么可以用两个数据库线程处理慢网络请求？

[上传代码](../src/upload_http.cpp) 把一次请求拆成预留和登记两个短任务。[Multi 线程](../src/object_store.cpp) 负责网络等待和传输进度。等待期间数据库线程可以做别的工作。专用校验线程仍会等待 future，因此不能宣称整个服务无阻塞。

**追问：怎么验证？** 让真实 MinIO 完成两个 PUT，代理用屏障同时扣住响应。在放行前，第三个请求成功查询上传进度。这只证明数据库队列可继续推进，无法据此推断最大吞吐量。

## 4. 背压与负载均衡分别管什么？

若源站能提供 1024 MiB/s，客户端只消费 10 MiB/s，持续预读一秒理论上会增加 1014 MiB 积压，前提是文件足够大且没有其他限速。负载均衡选择服务实例。背压把下游发送进展反馈给上游，限制每条连接的预读量。

[下载流](../src/download.hpp) 逐片回源，检查连接的发送计数后再取下一片。发送计数无法证明客户端已写入磁盘。后续续传偏移必须由客户端根据已保存的字节报告。

## 5. 换 Go 能节省 API 带宽吗？

在同一代理拓扑下，1 GiB 冷读仍经过 API 接收和发送各约 1 GiB 有效载荷。Go 的网络轮询器能让等待网络的 goroutine 让出执行资源。C++ 利用事件循环也能复用线程。后续如做 Go 数据面实验，固定文件布局、并发和请求轨迹，分别记录 CPU、内存、尾延迟与收发字节。预签名直连另做拓扑对照，计入客户端组装与续签成本。

参考 [Go 网络轮询器](https://go.dev/src/runtime/netpoll.go)、[libcurl Multi](https://curl.se/libcurl/c/libcurl-multi.html)、[S3 HeadObject](https://docs.aws.amazon.com/AmazonS3/latest/API/API_HeadObject.html)。

## 6. 4.2 为什么用商定位分片，用余数定位字节？

分片像固定大小的页，地址由片号与片内偏移组成。这里的物理对象标识要从版本清单查找，分片大小也不保证是 2 的幂。直接用整除和取模即可。

```text
文件偏移       0       8       16      24 26
               |-------|-------|-------|--|
逻辑 [6,21)          ██ ████████ █████
片内请求            6–7   全片    0–4
```

**为什么只减去实际读取长度？** 第一片只有 2 B 可用，剩余长度从 15 变成 13。第二片取 8 B，剩余 5 B。第三片取 5 B 后结束。直接减去标准片长会错误地跳过字节，且无符号数可能回绕。

**为什么不用 end / stride 求末片？** 右端点 end 不属于半开区间。例如 [0,8) 的最后一个字节是 7。空区间必须先返回，防止 end − 1 下溢。

**校验怎么取舍？** 命中整片时保留摘要校验。命中局部时按对象内的坐标验证源站 Content-Range，给客户端的 Content-Range 则描述整个文件的坐标。即使二者长度相同也不能直接透传。例子中首片源站返回 bytes 6-7/8，客户端收到 bytes 6-20/26。

**异步传输一定需要 chunked 吗？** 4.2 的响应长度可以在回源前确定。Drogon 1.9.14 的 ResponseStream 会额外编码块长与结束帧，所以 [下载流](../src/download.hpp) 以定长头配合 Trantor 原始异步流，测试复用同一连接来检查帧边界。

详见 [4.2 SPEC](design/stage_4.2.md) 和 [单区间验收](../tools/course/check_range.py)。

## 7. 4.3 断线后如何保证没有把两个版本拼在一起？

甲下载 v7 的前 75000 字节后断开。此时主库切换到更长的 v8。只发送 Range 也可能收到合法的 206，但正文会来自 v8。首次响应要保存 X-Version-Id，续传时同时指定原 UUID 和已保存的连续前缀长度。

```http
GET /api/v1/tenants/1/files/2/content?version_id=12345678-1234-4234-8234-123456789abc HTTP/1.1
Range: bytes=75000-
```

示例省略认证头。v7 总长 150000 字节时，客户端应核对 206、原版本 ID、Content-Range 为 bytes 75000-149999/150000、Content-Length 为 75000。核对通过才允许追加，最后比较整文件 SHA-256。若响应是 200，不能直接追加。

**TCP ACK 能代表下载进度吗？** ACK 表示接收端 TCP 已经确认对应序列空间。即使应用还没读取数据，内核也可能发出 ACK。夹具在文件写入后执行 flush 和 fsync，断开连接后用已同步文件的长度恢复。生产客户端还需处理恢复记录与临时文件之间的崩溃一致性。

**为什么知道版本 UUID 仍然要查文件和目录？** UUID 选中一份不可变内容，权限随当前成员和目录变化。把 Alice 有权限的文件 A 和文件 B 的历史 UUID 拼在一起，必须查不到记录。先查权限再处理越界，避免从 416 推断隐藏版本长度。

**撤权和续传并发时谁先执行？** 两者在租户行上互斥。管理员先取得 FOR UPDATE 后，读请求的 FOR SHARE 会等待。放行后再用新语句读取 ACL，原 JWT 仍可验证，但本次下载返回 404。若读请求先获准，锁只覆盖生成下载计划的短事务。需要中途撤销已开始的流时，还要额外的中断机制。

**为什么没有为所有过滤列再建联合索引？** 版本主键已能定位至多一行，租户与文件条件用于核对归属。用真实 SQL 观察 EXPLAIN (ANALYZE, BUFFERS) 后再评估额外索引的读收益、写放大和空间成本。查询按 UUID 读单个版本，按文件列出全部历史属于另一种访问模式。

详见 [4.3 SPEC](design/stage_4.3.md)、[历史版本查询](../sql/download_version.sql) 和 [续传验收](../tools/course/check_resume.py)。
