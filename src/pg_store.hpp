#pragma once

#include "create_tenant.hpp"

class PgStore final : public TransactionFactory {
public:
    std::unique_ptr<UnitOfWork> begin() override;
};

#include "add_member.hpp"

// 同一 PostgreSQL 适配器的成员管理入口。begin() 的返回类型与建企业用例不同。
class PgMembershipStore final : public MembershipStore {
public:
    std::unique_ptr<MembershipWork> begin() override;
};

enum class DissolveResult { Accepted, Missing, Forbidden };
DissolveResult dissolve_tenant(std::int64_t tenant_id, std::int64_t actor_id);
// 一次事务最多处理一家企业的一批成员。下一轮按数据库中持久化的状态继续。
void clean_tenant_batch();

#include "folder.hpp"

std::unique_ptr<FolderWork> begin_folder(FolderTarget target);
// 只有本企业管理员可设置显式权限。inherit 删除本层配置，恢复从祖先继承。
enum class AclResult { Updated, Hidden, Forbidden };
AclResult set_folder_acl(FolderTarget target, std::int64_t user, const std::string& permission);

#include "upload.hpp"

std::expected<UploadLayout, UploadError> writable_upload(const UploadTarget& target);
using Reservation = std::expected<std::string,UploadError>;
Reservation reserve_part(const UploadTarget&, int number, std::int64_t bytes, const std::string& digest);
void cancel_reservation(const UploadTarget&, const std::string& token);
PartResult register_part(const UploadTarget& target, int number, std::int64_t bytes,
                         const std::string& digest, const std::string& object_id, const std::string& token);

void maintain_quota(bool audit);

#include "verification.hpp"
#include "byte_range.hpp"
struct ChunkRead {
    std::string object;
    std::uint64_t size;
    std::string digest;
    download::ByteRange slice; // 片内坐标，不能与 selection 的文件坐标混用
};
#include <chrono>
#include <functional>
struct ReadLease {
    std::string id;
    std::chrono::milliseconds ttl{};
    std::chrono::steady_clock::time_point start{};
};
enum class Renewal { Extended, Lost, Retry };
Renewal renew_read(std::int64_t tenant, const std::string& version, const ReadLease& lease);
void release_read(std::int64_t tenant, const std::string& version, const std::string& id);

// 跨事务只传不可变的主库布局。这里不含请求偏移、租约或任何 PGresult 视图。
struct ManifestSlice {
    std::int64_t tenant{};
    std::string manifest, key;
    std::uint64_t size{}, stride{}, first{}, last{};
};
using Descriptors = std::vector<ChunkRead>;
Descriptors fetch_descriptors(const ManifestSlice&, std::chrono::steady_clock::time_point,
                              const std::function<bool()>& active);

struct DownloadPlan {
    std::string version;
    std::uint64_t size;
    download::Selection selection;
    std::vector<ChunkRead> parts;
    ReadLease lease{};
    bool gone = false;
    ManifestSlice layout{};
    void crop(const Descriptors&);
};
std::optional<DownloadPlan> resolve_download(std::int64_t tenant, std::int64_t actor,
                                             std::int64_t file, std::string_view range,
                                             const std::optional<std::string>& version);
