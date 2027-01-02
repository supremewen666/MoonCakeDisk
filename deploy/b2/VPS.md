# B2 · Debian 13 x86_64 单机实验

已在目标服务器执行安装、配置并发起部署，断线后最终状态待核对。参见[部署记录](../../docs/b2-docker.md)。仅回环监听，无公网入口。1 核、1 GiB 只适合顺序功能测试，不能沿用开发机的性能结果。

1. 在独立目录展开源包，执行 `sh deploy/b2/vps.sh preflight`。确认架构、可用内存、交换空间、磁盘、容器和端口。不得覆盖现有同名项目。依赖 Docker Engine、Buildx、Compose、Python 3、OpenSSL、iproute2 和 procps。源码编译的峰值内存不受运行时 mem_limit 约束。若资源不足先停止，不改系统 swap。
2. `sh deploy/b2/vps.sh config` 在服务器目录内生成本次实验凭据。不要把 lab.env、service.env 和任何私钥上传到 Git。初始化只在新卷上执行，实验账户只可用于独立环境。B2 证书一天有效。
3. `sh deploy/b2/vps.sh up` 先以单编译任务构建 Linux 镜像，再启动 PostgreSQL、Redis、MinIO、建桶任务、两个 API 和 Nginx。只使用服务器 Docker default context。核对 `sh deploy/b2/vps.sh ps`、`docker stats --no-stream` 和各容器 OOMKilled。上限合计 720 MiB，其中建桶任务完成后释放 32 MiB。剩余空间还要供内核、Docker 和既有进程使用，不能由配额推导通过。
4. `sh deploy/b2/vps.sh smoke` 检查 mTLS 与两条上游路由。`sh deploy/b2/vps.sh probe` 在独立库添加一个随机测试企业、上传小文件并验证异节点读取、越权拒绝、发布重放和 Range。该探测会持久化测试数据，不对生产库执行。它不覆盖 SIGKILL。
5. `sh deploy/b2/vps.sh down` 仅停止本实验项目，保留命名卷。不要覆盖已有服务器配置，也不做全局清理。4.57 GB 的流量字段未确认口径，先核实余量再执行镜像下载或负载实验。
