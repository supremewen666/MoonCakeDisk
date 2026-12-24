#pragma once
#include "upload.hpp"
#include "idempotency.hpp"

// 请求和结果中的 UUID 均由值对象持有，结果不借用 PGresult 中的缓冲区。
struct Publication {
    std::int64_t file_id;
    std::string version_id;
    std::int64_t version_number;
};

enum class PublishError { Hidden, ReadOnly, Expired, NotVerified, NameTaken, StaleBase, ChangedRequest };
struct PublishFailure {
    PublishError reason;
    std::optional<Publication> current = std::nullopt;
};

using PublishResult = std::expected<Publication, PublishFailure>;
// 空基准仅允许创建。更新从版本反查稳定身份，忽略会话中的旧路径。
Snapshot publish_response(const PublishResult& result);
Snapshot publish_upload(const UploadTarget& target, const std::optional<std::string>& base,
                        const std::string& key);
