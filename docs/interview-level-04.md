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
