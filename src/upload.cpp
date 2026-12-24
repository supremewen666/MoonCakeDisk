#include "object_store.hpp"
#include "upload.hpp"
#include "pg_store.hpp"

#include <drogon/utils/Utilities.h>
#include <trantor/utils/Logger.h>
#include <openssl/sha.h>
#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <filesystem>
#include <fcntl.h>
#include <unistd.h>

std::string digest_hex(std::string_view bytes) {
    unsigned char digest[SHA256_DIGEST_LENGTH];
    if (!SHA256(reinterpret_cast<const unsigned char*>(bytes.data()), bytes.size(), digest))
        throw StorageFailure("sha256");
    constexpr char hex[] = "0123456789abcdef";
    std::string result;
    result.reserve(2 * sizeof digest);
    for (unsigned char byte : digest) {
        result.push_back(hex[byte >> 4]);
        result.push_back(hex[byte & 15]);
    }
    return result;
}

namespace {
struct DiskFull {};
[[noreturn]] void fail_io(const char* operation) {
    if (errno==ENOSPC || errno==EDQUOT) throw DiskFull{};
    throw StorageFailure(operation);
}

// 本地测试存储。每次尝试独占一个对象，避免两个请求在 SQL 仲裁之前互相覆盖。
// 路径仅由受控目录和服务端 UUID 构成。构造成功后才取得删除权，碰撞时绝不删旧对象。
class PendingObject {
    std::filesystem::path path_;
    int fd_ = -1;
    bool owned_ = true;
public:
    const std::string id = drogon::utils::getUuid();
    PendingObject() {
        const char* root = std::getenv("MCD_UPLOAD_DIR");
        if (!root || !*root) throw StorageFailure("upload directory");
        path_ = std::filesystem::path(root) / id;
        fd_ = ::open(path_.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
        if (fd_ < 0) fail_io("object create");
    }
    PendingObject(const PendingObject&) = delete;
    PendingObject& operator=(const PendingObject&) = delete;

    void store(std::string_view remaining) {
        while (!remaining.empty()) {
            auto n = ::write(fd_, remaining.data(), remaining.size());
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) fail_io("object write");
            remaining.remove_prefix(static_cast<std::size_t>(n));
        }
        if (::fsync(fd_) != 0) fail_io("object sync");
        const int result = ::close(fd_);
        fd_ = -1;
        if (result != 0) fail_io("object close");
    }

    void retain() { owned_ = false; }
    ~PendingObject() {
        if (fd_ >= 0) ::close(fd_);
        // 删除失败时遗留孤儿，后续对账处理。析构期间不可覆盖原始异常。
        if (owned_ && ::unlink(path_.c_str()) != 0 && errno != ENOENT)
            LOG_ERROR << "upload orphan cleanup_failed object=" << id;
    }
};
} // namespace

PartResult upload_part(const UploadTarget& target, int number, std::string_view body) {
    // 预检事务先释放连接。磁盘 I/O 期间不占用目录行锁；最终提交前再次检查权限和期限。
    auto layout = writable_upload(target);
    if (!layout) return std::unexpected(layout.error());
    if (number < 0 || number >= layout->count()) return std::unexpected(UploadError::BadNumber);
    const auto offset = layout->part_bytes * number;
    const auto expected = std::min(layout->part_bytes, layout->bytes - offset);
    if (body.size() != static_cast<std::size_t>(expected)) return std::unexpected(UploadError::BadSize);

    const auto digest = digest_hex(body);
    auto token = reserve_part(target,number,expected,digest);
    if (!token) return std::unexpected(token.error());
    if (token->empty()) return StoredPart{digest,false};

    // 只有拿到新预留的线程能写磁盘。补偿失败留下过期任务，避免覆盖原异常。
    auto release = [&] {
        try { cancel_reservation(target,*token); }
        catch (...) { LOG_WARN << "quota compensation pending"; }
    };
    try {
        PendingObject object;
        object.store(body);
        try {
            auto result = register_part(target, number, expected, digest, object.id, *token);
            if (result) object.retain();
            else release();
            return result;
        } catch (const CommitUnknown&) {
            // 可能已经同时提交分片和配额转换，严禁无条件删除对象或再次扣减。
            object.retain();
            throw;
        }
    } catch (const CommitUnknown&) {
        throw;
    } catch (const DiskFull&) {
        release();
        return std::unexpected(UploadError::DiskFull);
    } catch (...) {
        release();
        throw;
    }
}
