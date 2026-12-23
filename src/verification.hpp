#pragma once
#include "upload.hpp"
#include <stop_token>

struct VerificationPart {
    int number;
    std::int64_t size;
    std::string object;
    std::string digest;
};

// 领取事务结束后只转交值对象，不能把 PGresult 或池连接带入磁盘读取阶段。
struct VerificationJob {
    UploadTarget target;
    UploadLayout layout;
    std::int64_t revision;
    std::string expected;
    std::vector<VerificationPart> parts;
};

enum class Verdict { Valid, Corrupt, Mismatch, Retry };
using VerificationResult = std::expected<VerificationStatus, UploadError>;
VerificationResult complete_upload(const UploadTarget&, const std::string& digest,
                                   std::optional<std::int64_t> revision);
void recover_verifications();
std::optional<VerificationJob> claim_verification();
void finish_verification(const VerificationJob&, Verdict);
void verify_uploads(std::stop_token stop);
