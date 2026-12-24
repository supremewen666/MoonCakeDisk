# MoonCakeDisk

MoonCakeDisk 是面向 AI 沙箱的多租户文件存储服务。多个沙箱共享工作目录时，服务需要隔离租户、控制访问权限，并保证文件更新不会打断正在进行的下载。

**第一阶段已通过单机验收。** 当前可用 C++23、Drogon、PostgreSQL 和 MinIO 完成分片上传、校验、版本发布和断点续传。第二阶段从 Redis 元数据缓存开始，先测单实例性能，再验证多实例故障恢复。

[架构与路线图](ARCHITECTURE.md) · [故障与恢复契约](AVAILABILITY.md) · [单机性能基线](docs/design/phase-1-baseline.md) · [MIT License](LICENSE)

## 一次文件更新，两个下载者

沙箱 A 正在下载 v7，发布者此时提交 v8。沙箱 B 随后请求最新版，应立即读到 v8。A 如果断线，可以在权限和保留期允许的情况下，带上 v7 的版本 ID 和已保存的字节偏移继续下载。两次响应拼出的文件必须与原始 v7 的 SHA-256 一致。

当前已验证这条单机路径。后续要让 A 换到另一台 API 实例后也能续传，并在共享缓存停机或其他租户占用大量带宽时，仍能按约定的时限完成下载。

## 已完成的能力

| 能力 | 已验证的行为 |
|---|---|
| [租户与目录](docs/interview-level-02.md) | RS256 验证身份，按成员角色和祖先目录 ACL 鉴权。并发创建子目录和删除父目录时，通过行锁避免孤儿目录 |
| [上传与校验](docs/interview-level-03.md) | 支持乱序上传、查询缺片和重复传片。服务端按逻辑顺序异步校验整文件，验证通过后生成候选清单 |
| [原子发布](docs/design/stage_3.3.md) | 同一基准版本的两个并发更新只有一个成功，另一方收到 409。提交前进程退出，旧版本仍可读 |
| [幂等与配额](docs/design/stage_3.4.md) | 分片写入预留容量，发布时结算。提交后丢失响应，使用同一幂等键重试可取回原结果，版本和配额只计一次 |
| [下载与保留](docs/interview-level-04.md) | 从 MinIO 读取持久分片，支持全量、跨片单区间和固定版本续传。新请求复核当前权限，读取租约保护进行中的下载 |
| [源站故障恢复](docs/design/stage_4.5.md) | 限制分片重试并对故障端点熔断。响应头发出前失败返回 503，发出后中断连接。客户端识别短读，恢复后续传并校验整文件 |

## 后续目标

| 阶段 | 计划交付 | 如何验证 |
|---|---|---|
| 第二阶段 · 高并发后端（5–11） | Redis 与进程内缓存、双 API、Nginx、HTTPS 与 CDN、Kafka Outbox、后台任务与回收 | 比较缓存前后的查库次数与 P99，验证旧缓存不会遮住新版、跨节点重试不重复扣费、消费者故障后可接管 |
| 第三阶段 · 传输与共享缓存（12–17） | 异步传输、背压、本地块缓存、MiniMooncake 跨进程共享块缓存、多租户调度 | 跨实例热读减少回源字节，缓存中断后仍读对版本，热点租户不能让其他租户长期停顿 |
| 第四阶段 · 系统验收（18–21） | 在混合负载下验证容量、依赖切换和带载恢复 | 云端稳态目标为每秒成功完成超过 100,000 个外部混合业务请求，同时满足下载完成率、首字节 P99、吞吐和恢复时间要求 |

**当前性能证据**来自 Apple M2 单机 Debug 构建，4 个闭环客户端，每组测量 5 秒。读取最新版首字节为 774.68 QPS，固定版本全量下载为 83.90 MiB/s。两组负载不同，均为单次观测。云端混合 QPS 目标尚未验证。详见[实验条件与局限](docs/design/phase-1-baseline.md)和[原始数据](docs/phase-1-baseline.json)。

## 快速验证

安装下方构建依赖及 Node.js、npm、PostgreSQL、MinIO 和支持 `--aws-sigv4` 的 curl。确保 `pg_config` 可用，MinIO 可放在 PATH 或 `build/dev/bin/minio`，也可设置 `MINIO_BIN`。在仓库根目录运行以下命令，验收脚本会启动隔离的临时数据库、HTTP 服务和 MinIO。

```sh
cmake --preset dev
./check 4.5
```

仅复测第 4 关可运行 `./check 4.5 fast`。复现单机性能基线时，确保 PostgreSQL 提供 `pg_stat_statements`，单独运行 `./check 4.5 baseline`。

用 Node.js 和 npm 复验第 1 关，首次运行自动安装锁定版本的 PGlite。数据只在本次检查期间保留。

```sh
./check
./check hint
./check hint2
```

第一条命令检查进度，后两条逐级展开当前步骤的提示。[第 1 关的五步练习](docs/level-01.md#sql-练习)

## 本地开发

构建需要支持 C++23 的编译器、CMake 3.21+、Make、OpenSSL、Drogon、libcurl 7.75+、libpq 和 Python 3.9+。HTTP 验收调用 openssl 命令，2.2 还需 PostgreSQL 的 pg_config、initdb、pg_ctl 和 psql。macOS 可用 `brew install drogon postgresql@17` 安装。测试使用随机回环端口和临时目录中的独立数据库，不需要启动系统数据库服务。首次配置会下载并校验 jwt-cpp v0.7.3。运行 `./check 2.1c` 复验凭证提取、验证器接口和库的签名往返。配置、构建、运行启动测试：

```sh
cmake --preset dev
cmake --build --preset dev
ctest --preset dev
```

可执行文件位于 `build/dev/mooncakedisk`。

## 本地运行 HTTP 服务

通过 `MCD_PUBLIC_KEY` 指向可信 RSA 公钥 PEM 文件，最少 2048 位。默认签发者为 `mooncake-auth`，受众为 `mooncake-disk`，可用 `MCD_ISSUER` 和 `MCD_AUDIENCE` 覆盖。只运行健康检查和身份接口时无需 PostgreSQL。

```sh
MCD_PUBLIC_KEY=/path/to/public.pem MCD_PORT=8080 ./build/dev/mooncakedisk
```

服务只监听 127.0.0.1。使用 `GET /health` 检查存活，数据库状态不在该检查范围内。其余接口需要 `Authorization: Bearer <访问令牌>`。本项目不提供令牌签发。

如需创建企业，启动前设置 PGHOST、PGDATABASE 和适用的 PGUSER、PGPORT 等 libpq 配置。在新的 UTF8 开发库依次执行 `psql -v ON_ERROR_STOP=1 -f sql/001_create_tenant_members.sql` 、`psql -v ON_ERROR_STOP=1 -f sql/005_create_tenants.sql` 和 `psql -v ON_ERROR_STOP=1 -f sql/006_tenant_lifecycle.sql`，最后执行 `psql -v ON_ERROR_STOP=1 -f sql/007_folders.sql`。验收脚本会自行建库，不需要手工配置。

| 路由 | 请求 | 成功 |
|---|---|---|
| GET /api/v1/me | 无请求体 | 200 和 user_id |
| POST /api/v1/tenants | application/json，仅含 `{"name":"月饼团队"}` | 201 和 tenant_id、name、role |

名称允许重名，长度 1 到 100 个 Unicode 码点，拒绝全 ASCII 空格和 ASCII 控制字符。拒绝额外字段。请求体最多 8192 字节。队列满或数据库不可用返回 503。创建企业接口尚未支持持久化幂等键，提交结果未知或响应丢失时不要自动重发创建请求。

## 成员管理与企业解散

已完成 001、005 的开发库需依次追加 006、007。仅在专用开发库试用删除接口，后台任务会实际删除成员、目录和 ACL，当前没有恢复功能。

- `POST /api/v1/tenants/{id}/members` 接收 `{"user_id":43,"role":"member"}`。管理员可以指定 member 或 admin，201 返回 code、message、data。重复添加返回 409 并保留旧记录。当前没有用户目录表，仅要求目标 ID 为正整数。
- `DELETE /api/v1/tenants/{id}` 仅管理员可用。提交解散意图后返回 202，随即拒绝新增成员。重复删除返回 404。每秒尝试清理一批，最多 100 人。重启后从 deleting 状态继续，清理结束记录 deleted_at。
- 两个数据库工作线程共用按需建立的连接池，最多两条连接。等待借用上限 200 ms，语句超时 3 秒。没有启用 libpq pipeline 或自动重试写操作。

## 目录接口

首次升级时暂停旧实例的写入，再应用 007，为每家 active 企业补一个根。003、004、008 是服务构建时嵌入的参数化查询，不是迁移。根目录用 root 或数字 ID 引用。所有路由均要求 Bearer 身份。

| 方法与路径 | 行为 |
|---|---|
| GET /api/v1/tenants/{tenant}/folders/{folder} | 200 返回 id 和 name，不枚举子项 |
| POST /api/v1/tenants/{tenant}/folders/{parent}/children | 仅收 `{"name":"Documents"}`，新建返回 201，复用返回 200 和同一个 ID |
| PUT /api/v1/tenants/{tenant}/folders/{folder}/acl/{user} | 管理员用 `{"permission":"read"}` 设置成员的子树权限。inherit 移除本层规则 |

名称仅允许单段，最多 255 个码点，区分大小写，不做 Unicode 归一化。复用要求对父目录和已有子目录均有写权限。祖先和目标中 deny 优先，其次 read，只读禁止创建或复用（403）。write 允许读写，无法解除上层限制。普通成员无规则默认读写，管理员可访问本企业全部合法目录。不可见、缺失、跨租户一律 404。

## 删除目录

`DELETE /api/v1/tenants/{tenant_id}/folders/{folder_id}` 的操作者来自 JWT。当前 ACL 要求目标与祖先均可写，创建者没有特权。未认证 401，缺失、跨租户、隐藏或重复删除 404，只读或根目录 403，非空 409，成功 204 无正文。目录与 ACL 同事务删除，存储故障返回 503。仅支持删除空目录，存在子目录或已发布文件时返回 409。

## 文件上传、发布与下载

手动运行完整服务时，在已应用 007 的全新开发库中按编号依次执行 009 至 014 的 [SQL 迁移](sql/)。使用已创建的 MinIO 存储桶，启动前设置 `MCD_S3_ENDPOINT`、`MCD_S3_BUCKET`、`MCD_S3_REGION`、`MCD_S3_ACCESS_KEY` 和 `MCD_S3_SECRET_KEY`。旧版本地上传模式使用 `MCD_UPLOAD_DIR`，不能与 S3 模式同时启用。下载路由仅在 S3 模式下注册。

路径前缀为 `/api/v1/tenants/{tenant_id}/uploads/{upload_id}`，上传 UUID 由客户端生成并跨重试复用。所有调用需要 Bearer 身份。

| 调用 | 输入及结果 |
|---|---|
| PUT 会话 | JSON 仅含 folder_id、filename、file_size_bytes、part_size_bytes。首次 201，重放 200，同 ID 异参 409 |
| PUT 会话下的 `/parts/{part_number}` | application/octet-stream 原始字节，编号从 0 开始。首次 201，同内容 200，异内容 409 |
| GET 会话 | 200 返回 data 中的 missing_parts、received_parts、received_bytes、total_parts 和状态。received 表示分片收齐 |
| POST 会话下的 `/complete` | 提交 `file_sha256`，查询会话等待校验通过 |
| POST 会话下的 `/publish` | 首次发布传 `{"base_version_id":null}`，更新传基准版本 UUID。建议首次请求设置 `Idempotency-Key`，重试复用同一键 |

标准片长为 1 字节至 5 MiB，最多 65536 片。空文件为零片。会话仅上传者可见，仍须满足现有目录 ACL。新片首次入库刷新 24 小时空闲期，创建满 168 小时到期，过期返回 410。删除目录使原会话失效。失效数据和崩溃遗留对象的后台回收安排在第 11 关。

### 下载与续传

`GET /api/v1/tenants/{tenant_id}/files/{file_id}/content` 默认从 PostgreSQL 主库解析最新版。客户端保存响应的 `X-Version-Id`。例如已落盘 131072 字节，重试时在原路径追加 `?version_id={保存的版本 UUID}`，并发送 `Range: bytes=131072-`。

确认返回 206、版本一致且 `Content-Range` 起点为 131072 后再追加数据。收到 200 时不能直接拼接。已授权的历史版本过期后返回 410，此时应从零开始下载最新版。详见[单区间契约](docs/design/stage_4.2.md)、[续传契约](docs/design/stage_4.3.md)和[读取租约](docs/design/stage_4.4.md)。
