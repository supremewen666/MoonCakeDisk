# MoonCakeDisk

A high-performance, high-availability and high-concurrency netdisk for distributed cloud storage, targeted at AI sandbox storage.

MoonCakeDisk 面向 AI 沙箱的分布式云存储场景。多个沙箱同时访问同一个工作目录时，服务需要隔离不同租户的数据，并在并发创建、删除和请求重试时保持目录结构一致。

**当前实现**覆盖 C++23、Drogon 和 PostgreSQL 构建的多租户元数据服务。高性能、高可用和高并发是设计目标，目前已验证单实例下的事务与双连接竞争。已支持单实例分片上传与断点恢复。跨节点续传、共享块缓存和带宽隔离仍在规划中。

## 已实现的能力

- **分片上传**　独立会话支持乱序补片，重传核对服务端摘要。[架构图与面试手册](docs/interview-level-03.md)
- **身份与租户隔离**　通过 RS256 验证访问令牌，在数据库中检查企业成员身份与角色。
- **目录权限**　沿祖先链计算 ACL，支持同名目录复用和空目录删除。
- **并发一致性**　创建子目录与删除父目录锁定同一行。创建先提交时删除返回 409，删除先提交时创建返回 404。
- **故障恢复**　事务失败时回滚目录与权限变更，企业解散后分批清理元数据。

[架构与路线图](ARCHITECTURE.md) · [版本发布与续传设计](AVAILABILITY.md) · [MIT License](LICENSE)

## 快速验证

安装下方开发依赖及 Node.js、npm 后，在仓库根目录运行完整回归。脚本会启动临时 PostgreSQL 和本地 HTTP 服务，验证 SQL、认证、租户权限、并发写入与回滚。

```sh
./check 3.1
```

用 Node.js 和 npm 复验第 1 关，首次运行自动安装锁定版本的 PGlite。数据只在本次检查期间保留。

```sh
./check
./check hint
./check hint2
```

第一条命令检查进度，后两条逐级展开当前步骤的提示。[第 1 关的五步练习](docs/level-01.md#sql-练习)

## 本地开发

构建需要支持 C++23 的编译器、CMake 3.21+、Make、OpenSSL、Drogon、libpq 和 Python 3.9+。HTTP 验收调用 openssl 命令，2.2 还需 PostgreSQL 的 pg_config、initdb、pg_ctl 和 psql。macOS 可用 `brew install drogon postgresql@17` 安装。测试使用随机回环端口和临时目录中的独立数据库，不需要启动系统数据库服务。首次配置会下载并校验 jwt-cpp v0.7.3。运行 `./check 2.1c` 复验凭证提取、验证器接口和库的签名往返。配置、构建、运行启动测试：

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

名称允许重名，长度 1 到 100 个 Unicode 码点，拒绝全 ASCII 空格和 ASCII 控制字符。拒绝额外字段。请求体最多 8192 字节。队列满或数据库不可用返回 503。当前没有持久化幂等键，提交结果未知或响应丢失时不要自动重发创建请求。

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

`DELETE /api/v1/tenants/{tenant_id}/folders/{folder_id}` 的操作者来自 JWT。当前 ACL 要求目标与祖先均可写，创建者没有特权。未认证 401，缺失、跨租户、隐藏或重复删除 404，只读或根目录 403，非空 409，成功 204 无正文。目录与 ACL 同事务删除，存储故障返回 503。仅支持空目录，后续引入文件时须扩展判空与统一锁协议。

## 3.1 分片上传

在已应用 007 的开发库执行 `psql -v ON_ERROR_STOP=1 -f sql/009_uploads.sql`。创建服务进程独占的可写目录，将其绝对路径设为环境变量 `MCD_UPLOAD_DIR`。本机测试存储按 UUID 保存对象，重启时使用相同目录和数据库。自动验收会自行创建临时目录。

路径前缀为 `/api/v1/tenants/{tenant_id}/uploads/{upload_id}`，上传 UUID 由客户端生成并跨重试复用。所有调用需要 Bearer 身份。

| 调用 | 输入及结果 |
|---|---|
| PUT 会话 | JSON 仅含 folder_id、filename、file_size_bytes、part_size_bytes。首次 201，重放 200，同 ID 异参 409 |
| PUT 会话下的 `/parts/{part_number}` | application/octet-stream 原始字节，编号从 0 开始。首次 201，同内容 200，异内容 409 |
| GET 会话 | 200 返回 data 中的 missing_parts、received_parts、received_bytes、total_parts 和状态。received 表示分片收齐 |

标准片长为 1 字节至 5 MiB，最多 65536 片。空文件为零片。会话仅上传者可见，仍须满足现有目录 ACL。新片首次入库刷新 24 小时空闲期，创建满 168 小时到期，过期返回 410。删除目录使原会话失效。失效数据和崩溃遗留对象的后台回收安排在第 11 关。
