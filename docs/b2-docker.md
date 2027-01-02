# 从一个 Linux 进程到 B2 的七个 Compose 服务

[架构与取舍](design/b2-architecture.md) · [Dockerfile](../deploy/b2/Dockerfile) · [基础部署](../deploy/b2/compose.yaml) · [实验覆盖配置](../deploy/b2/lab.yaml) · [实验脚本](../deploy/b2/lab.sh)

## 先分清四层

```mermaid
flowchart TB
    CLI["macOS · Docker CLI / Compose"] -->|context 选择 socket| Engine
    subgraph VM["Colima Linux VM"]
      Engine["dockerd 管理容器"] --> Containers["独立进程与文件系统视图"]
      Containers --> Net["共享 VM host 网络"]
      Net --> N["gateway 18443 → API 18081 / 18082"]
      Net --> PG["db 15432"]
      Net --> Redis["redis 16379"]
      Net --> S["origin 19000 ← bucket 一次性建桶"]
      PG --> V1[(pgdata)]
      S --> V2[(objects)]
    end
```

1. **客户端和守护进程**　docker 是向 Docker Engine 发请求的 CLI。Compose 把服务声明解析成创建网络、卷和容器的操作。context 选择要操作的 Engine。只有 Client 版本而没有 Server，不能说容器已经运行。
2. **虚拟机与容器**　macOS 的 Mach-O 可执行文件无法直接作为 Linux ELF 启动。Colima 提供 Linux 内核，容器共享这个内核。namespace 隔离进程能看到的资源，cgroup 负责记账和施加资源限制。创建容器本身不等于已经为每个服务设置了硬内存上限。当前实验限制 VM 总量和应用槽位，未做每个容器的 OOM 验收。[Docker 容器基础](https://docs.docker.com/get-started/docker-concepts/the-basics/what-is-a-container/)
3. **镜像和实例**　镜像是只读层和运行配置。A、B 使用同一镜像，拥有不同 PID、可写层、环境变量和 C++ 静态对象。共享镜像不会共享 LRU。构建阶段安装编译器，构建 Drogon 与业务程序，运行阶段只复制程序并安装动态库。检查 ldd 可以发现缺少的共享库。[多阶段构建](https://docs.docker.com/build/building/multi-stage/)
4. **数据生命周期**　容器停止、删除和卷删除有不同后果。PG 与对象使用命名卷，JWT 公钥及网关材料只读 bind mount，Redis 不持久化。删除 API 容器会丢失本进程的在途状态，重建后仍从主库恢复业务状态。卷不是备份，同一 VM 整体丢失仍会损失数据。[Docker Volumes](https://docs.docker.com/engine/storage/volumes/)

## 为什么没有 ports 映射

当前 API 监听 127.0.0.1，Redis 客户端也固定回环。普通 bridge 下两个容器的 localhost 不相通，单独添加 ports 不会令应用改为监听容器网卡。本实验使用 Linux host 网络，让网关和两个 API 共享 VM 网络命名空间，每个进程必须使用不同端口。代价是容器间网络隔离减弱，实验必须在专用 VM 内进行。macOS 宿主回环与 VM 回环仍要分开看，脚本从容器内部探测。[Host 网络](https://docs.docker.com/engine/network/drivers/host/)

若切到 bridge，需要为 API 设计安全的监听地址开关，Redis 地址支持服务名，把上游写为 api-a:端口和 api-b:端口，PGHOST 改为 db，仅将网关端口映射到宿主回环，并验证 DNS 更新。该迁移未实施。

## 动手实验

在仓库根目录操作。需要 Docker Engine、docker-compose、Buildx、Python 3 和 OpenSSL 3 或更高。Homebrew 的独立插件使用 docker-compose 命令。不要在已有数据的共享 Engine 上操作。

```sh
# 本机使用独立 CLI 配置，保留原有 Docker context 和全局配置
export DOCKER_CONFIG="$PWD/build/b2/docker-config"
mkdir -p "$DOCKER_CONFIG"
if [ ! -f "$DOCKER_CONFIG/config.json" ]; then
    printf '%s\n' '{"cliPluginsExtraDirs":["/opt/homebrew/lib/docker/cli-plugins"]}' > "$DOCKER_CONFIG/config.json"
fi
docker context ls
docker-compose version
sh deploy/b2/lab.sh config
```

首次配置会在 build/b2/docker-lab 创建独立密钥、一天有效的测试证书、迁移脚本和随机口令。只打印服务名。不要把完整的 config、容器环境变量或 lab.env 发到公开日志。初始化脚本只在空 PG 卷首次启动时执行，后续迁移不可依赖重启自动生效。实验使用测试管理员凭据，生产需改用最小权限角色和独立密钥管理。

```sh
colima start --profile mcd-b2 --cpu 2 --memory 4 --disk 10 --activate=false
export DOCKER_CONTEXT=colima-mcd-b2
docker version
docker buildx version
sh deploy/b2/lab.sh up
sh deploy/b2/lab.sh ps
sh deploy/b2/lab.sh smoke
```

先确认 context 名称与 docker context ls 相符。构建依赖 Debian、GitHub、Docker Hub 网络。脚本先构建 api-a，api-b 使用同一标签。PostgreSQL 通过 TCP 探测后才放行，bucket 成功退出是预期状态，两个 API 健康后启动网关。smoke 先检查两端 /health，再验证 mTLS 和两个 X-Route。只通过 smoke 不能替代 `./check 8.3` 的事务与故障测试。[Compose 启动顺序](https://docs.docker.com/compose/how-tos/startup-order/)

### 观察与排查

| 现象 | 先检查 | 原因与下一步 |
|---|---|---|
| config 成功但 docker version 只有 Client | context、socket、VM 状态 | 配置解析无需运行中的 Engine |
| API 立即退出 | 容器日志、镜像架构、动态库、公钥权限 | 首次构建检查 Linux arm64、ldd 和运行 UID 65532 |
| API 健康但业务请求失败 | PG 初始化日志、桶创建退出码、JWT 与 ACL | /health 只表示进程没有 draining |
| 一端端口被占用 | VM 内监听套接字和进程 | host 共享端口空间，不能简单 scale 两份相同端口 |
| 证书过期 | openssl x509 -in build/b2/docker-lab/tenant-1.crt -noout -dates | 重新签发测试材料并重新加载，保留原数据库凭据 |
| 启动后任务二次领取 | A 为 1 且 B 为 0，检查旧容器是否仍在运行 | 目标是全局一个校验线程。重启时先排空旧所有者 |

```sh
docker stats --no-stream
docker volume ls
sh deploy/b2/lab.sh down
colima stop --profile mcd-b2
```

down 保留命名卷，不执行清卷或全局 prune。不要丢弃已有口令后尝试复用旧卷。容器重建与宿主机灾难恢复应各做一次独立实验。

## 三个白板问题

- **如果健康检查失败，Compose 会自动把节点从 Nginx 移除吗？**　依赖条件管启动顺序。运行时网关使用自己的失败计数，状态不会自动同步。检查存活、业务就绪与流量摘除应分别设计。
- **Docker stop 和 kill 对本项目有什么不同？**　正常停止先发终止信号，服务有机会进入 draining、拒绝新流并清理租约。强杀跳过清理，原流短读，必须依靠租约期限与客户端恢复。容器内用 exec 让目标进程收到信号。原生夹具覆盖了流中断，Docker 复测另外验证强杀后新请求切换。
- **能否直接把 API 扩到 10 台？**　先算池连接至少按 2×10 预留，核算下载槽、对象连接、Redis 并发与主库容量。还要解决端口、服务发现和唯一校验者。副本数不会自动让数据库或单个热点文件分片。

## 2027-01-02 部署记录

### 本机实际运行方式

服务器连接中断后按所有者授权启用了本地备选方案。当前是 Colima 的 Linux arm64 环境，API A、API B、Nginx、PostgreSQL、Redis 共 5 个常驻容器。bucket 一次性建桶成功后退出。由于 MinIO 镜像拉取失败，另用宿主机的真实 MinIO，数据在 build/b2/docker-lab/objects，经仅回环的 SSH 转发供 VM 使用。测试密钥和 PG 卷与 VPS 独立。

下列命令适用于本轮已构建的本地环境。日常查看只需第一组，避免重复启动 MinIO。

```sh
export DOCKER_CONFIG="$PWD/build/b2/docker-config"
export DOCKER_CONTEXT=colima-mcd-b2 B2_HOST_ORIGIN=1
sh deploy/b2/lab.sh ps
sh deploy/b2/lab.sh smoke
lab=build/b2/docker-lab
curl --noproxy '*' --cacert "$lab/ca.crt" --cert "$lab/tenant-1.crt" --key "$lab/tenant-1.key" -i https://127.0.0.1:18443/health
```

如 VM 已停止，先用 `colima start --profile mcd-b2 --activate=false`。如宿主 MinIO 或隧道已停止，在独立终端执行 `sh deploy/b2/host-origin.sh` 并保持前台运行，等待 Colima 内 MinIO 已就绪。另一终端使用以上三个环境变量后运行 `sh deploy/b2/lab.sh resume`，复用镜像，无需重新编译。执行 `sh deploy/b2/lab.sh probe` 会新建一个随机测试企业并写入文件，勿对生产环境执行。停止时先 down，再停止宿主脚本和 VM。没有配置开机自启。本轮证书截止 2027-01-03 01:27:44 北京时间，之后需轮换实验 TLS 材料，勿覆盖 PG 和对象口令。

- 本机 macOS 直接通过 mTLS 成功访问回环 18443。跨 API 创建、查询、异租户拒绝、分片上传、异步校验、同键发布重放、固定版本 Range 均通过。初次记录在 build/b2/resume.log。
- 额外用 build/b2/check-deployment.py 针对本轮新建的租户 1 做故障检查。强杀 API A 并验证退出码 137 后，连续三次请求 bytes=5-，均由 B 返回 206、bytes 5-14/15 与正确版本及内容。计时包含 Docker 命令和三次请求，首轮 239 ms，复测 196 ms。重启 A 后两端均能服务，活跃租约为零。首轮外围 zsh 变量名冲突，复测退出 0，见 build/b2/docker-failover2.log。未模拟容器内在途流断开或整机故障。

### 远端状态

[Debian 13 部署入口](../deploy/b2/VPS.md) · [资源预算](../deploy/b2/vps.yaml)。已发起部署，连接中断后未核实远端构建、运行与业务验收结果。本地测试不能证明远端部署成功。
