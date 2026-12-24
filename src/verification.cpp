#include "object_store.hpp"
#include <future>
#include "verification.hpp"
#include <trantor/utils/Logger.h>
#include <openssl/evp.h>
#include <algorithm>
#include <chrono>
#include <cerrno>
#include <cstdlib>
#include <filesystem>
#include <fcntl.h>
#include <memory>
#include <stdexcept>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>

namespace {
class Sha256 {
    std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> ctx_{EVP_MD_CTX_new(), EVP_MD_CTX_free};
public:
    Sha256() {
        if (!ctx_ || EVP_DigestInit_ex(ctx_.get(), EVP_sha256(), nullptr) != 1)
            throw std::runtime_error("digest init");
    }
    void update(const char* data, std::size_t n) {
        if (EVP_DigestUpdate(ctx_.get(), data, n) != 1) throw std::runtime_error("digest update");
    }
    std::string finish() {
        unsigned char bytes[32];
        if (EVP_DigestFinal_ex(ctx_.get(), bytes, nullptr) != 1) throw std::runtime_error("digest finish");
        constexpr char hex[] = "0123456789abcdef";
        std::string result;
        for (auto byte : bytes) {
            result += hex[byte >> 4];
            result += hex[byte & 15];
        }
        return result;
    }
};

struct ObjectReader {
    int fd;
    explicit ObjectReader(const std::string& id)
        : fd(::open((std::filesystem::path(std::getenv("MCD_UPLOAD_DIR")) / id).c_str(),
                    O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK)) {}
    ObjectReader(const ObjectReader&) = delete;
    ObjectReader& operator=(const ObjectReader&) = delete;
    ~ObjectReader() { if (fd >= 0) ::close(fd); }
};

Verdict verify(const VerificationJob& job, std::stop_token stop) {
    Sha256 file;
    std::vector<char> buffer(256 * 1024);
    std::int64_t total = 0;
    int number = 0;
    for (const auto& part : job.parts) {
        if (part.number != number++ || part.size != std::min(job.layout.part_bytes, job.layout.bytes-total))
            return Verdict::Corrupt;
        if (remote_storage()) {
            // 专用校验线程一次只持有一个分片，等待时没有数据库连接。
            // 404 证明对象缺失，网络错误只能退避重试，不能误报内容损坏。
            auto result = std::make_shared<std::promise<ObjectReply>>();
            auto future = result->get_future();
            fetch_object(job.target.tenant,part.object,[result](ObjectReply r){ result->set_value(std::move(r)); });
            auto r = future.get();
            if (r.status==404) return Verdict::Corrupt;
            if (r.status!=200) return Verdict::Retry;
            if (r.bytes.size()!=part.size || digest_hex(r.bytes)!=part.digest) return Verdict::Corrupt;
            file.update(r.bytes.data(),r.bytes.size());
            total += part.size;
            continue;
        }
        ObjectReader object(part.object);
        if (object.fd < 0) return errno == ENOENT || errno == ELOOP ? Verdict::Corrupt : Verdict::Retry;
        struct stat info{};
        if (::fstat(object.fd, &info) < 0) return Verdict::Retry;
        if (!S_ISREG(info.st_mode) || info.st_size != part.size) return Verdict::Corrupt;

        // 短读不一定是 EOF。只喂入本次读到的原始字节，整文件上下文跨片保留。
        Sha256 piece;
        std::int64_t read_bytes = 0;
        while (!stop.stop_requested()) {
            const auto n = ::read(object.fd, buffer.data(), buffer.size());
            if (n < 0 && errno == EINTR) continue;
            if (n < 0) return Verdict::Retry;
            if (n == 0) break;
            read_bytes += n;
            if (read_bytes > part.size) return Verdict::Corrupt;
            piece.update(buffer.data(), n);
            file.update(buffer.data(), n);
        }
        if (stop.stop_requested()) return Verdict::Retry;
        if (read_bytes != part.size || piece.finish() != part.digest) return Verdict::Corrupt;
        total += read_bytes;
    }
    if (total != job.layout.bytes || number != job.layout.count()) return Verdict::Corrupt;
    return file.finish() == job.expected ? Verdict::Valid : Verdict::Mismatch;
}
} // namespace

void verify_uploads(std::stop_token stop) {
    using namespace std::chrono_literals;
    bool recover = true;
    std::optional<VerificationJob> job;
    while (!stop.stop_requested()) {
        try {
            if (recover) {
                recover_verifications();
                recover = false;
            }
            if (job) {
                // 上轮写库异常，按原轮次条件重试。若 COMMIT 已生效，更新零行。
                finish_verification(*job, Verdict::Retry);
                job.reset();
            }
            job = claim_verification();
            if (!job) {
                std::this_thread::sleep_for(100ms);
                continue;
            }
            auto verdict = verify(*job, stop);
            if (stop.stop_requested()) return;
            finish_verification(*job, verdict);
            job.reset();
        } catch (const std::exception&) {
            LOG_WARN << "verification unavailable, retrying";
            recover = !job;
            std::this_thread::sleep_for(500ms);
        }
    }
}
