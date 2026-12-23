#pragma once

#include <cstdint>
#include <expected>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

inline constexpr std::int64_t max_part_bytes = 5 * 1024 * 1024;
inline constexpr std::int64_t max_parts = 65536;

struct UploadTarget {
    std::int64_t tenant;
    std::int64_t actor;
    std::string id;
};

struct UploadLayout {
    std::int64_t folder;
    std::string filename;
    std::int64_t bytes;
    std::int64_t part_bytes;

    // 分片上限同时限制缺失序号数组的长度。通过商和余数避免上取整时溢出。
    std::int64_t count() const { return bytes / part_bytes + (bytes % part_bytes != 0); }
    bool operator==(const UploadLayout&) const = default;
};

struct VerificationStatus {
    std::string state;
    std::int64_t revision;
    std::string error;
};

struct UploadProgress {
    UploadLayout layout;
    bool created;
    std::int64_t received_bytes = 0;
    std::vector<int> missing;
    VerificationStatus verification;
    std::string publish_status;
};

struct StoredPart {
    std::string sha256;
    bool created;
};

enum class UploadError { Hidden, ReadOnly, Expired, Conflict, BadNumber, BadSize, Incomplete, Busy, Full, Lost, DiskFull };
using ProgressResult = std::expected<UploadProgress, UploadError>;
using PartResult = std::expected<StoredPart, UploadError>;

// 无创建参数时只读。body 借用工作线程持有的请求，返回前完成摘要与落盘。
ProgressResult upload_session(const UploadTarget& target, const std::optional<UploadLayout>& create);
PartResult upload_part(const UploadTarget& target, int number, std::string_view body);
