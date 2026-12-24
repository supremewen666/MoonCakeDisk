#include "object_store.hpp"
#include "upload.hpp"
#include "upload_http.hpp"
#include <curl/curl.h>
#include <openssl/sha.h>
#include <openssl/evp.h>
#include <chrono>
#include <deque>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <strings.h>

namespace {
std::string setting(const char* key) {
    const auto value = std::getenv(key);
    if (!value || !*value) throw std::runtime_error(key);
    return value;
}

struct Transfer {
    CURL* easy = curl_easy_init();
    curl_slist* headers{};
    std::string input;
    ObjectReply reply;
    ObjectDone done;
    std::uint64_t generation{};
    std::function<bool()> cancelled;
    ~Transfer() {
        curl_easy_cleanup(easy);
        curl_slist_free_all(headers);
    }
    static size_t write(char* ptr, size_t size, size_t n, void* ctx) noexcept {
        auto& out = static_cast<Transfer*>(ctx)->reply.bytes;
        if (size*n > max_part_bytes - out.size()) return 0;
        try { out.append(ptr, size*n); } catch (...) { return 0; }
        return size*n;
    }
    static size_t header(char* ptr, size_t size, size_t n, void* ctx) noexcept {
        std::string_view line(ptr, size*n);
        auto& reply=static_cast<Transfer*>(ctx)->reply;
        // 只保存当前响应头。跨过 100 Continue 时丢弃前一组字段。
        if (line.starts_with("HTTP/")) {
            reply.content_range.clear();
            reply.checksum.clear();
        }
        auto field = [&](std::string_view key, std::string& out) {
            if (line.size()<key.size() || strncasecmp(ptr,key.data(),key.size())) return;
            auto value=line.substr(key.size());
            while (!value.empty() && (value.front()==' ' || value.front()=='\t')) value.remove_prefix(1);
            if (!out.empty()) out="duplicate";
            else out=value.substr(0,value.find_first_of("\r\n"));
        };
        try {
            field("x-amz-checksum-sha256:",reply.checksum);
            field("content-range:",reply.content_range);
        } catch (...) { return 0; }
        return size*n;
    }
};

// 4.5-01 一个 Engine 对应一个配置好的 Endpoint，所有连接、租户和操作共享状态。
// 只在 Multi 线程准入和结算，不让连接重建清空故障历史。代号隔离熔断前的在途结果。
class OriginCircuit {
    using Clock = std::chrono::steady_clock;
    enum class State { Closed, Open, HalfOpen };
    State state = State::Closed;
    Clock::time_point probe_after{};
    std::uint64_t generation{};
    unsigned failures{};

    void open() {
        state=State::Open;
        probe_after=Clock::now()+std::chrono::seconds(5);
        ++generation;
    }
public:
    bool admit(Transfer& job) {
        if (state==State::HalfOpen) return false;
        if (state==State::Open) {
            if (Clock::now()<probe_after) return false;
            state=State::HalfOpen;
        }
        job.generation=generation;
        return true;
    }
    void abandon(const Transfer& job) {
        // 被取消的探测没有健康证据。放回探测资格，不把本地错误计入上游。
        if (job.generation==generation && state==State::HalfOpen) state=State::Open;
    }
    void complete(Transfer& job, CURLcode code) {
        const long status=job.reply.status;
        const bool transient=code==CURLE_COULDNT_CONNECT || code==CURLE_COULDNT_RESOLVE_HOST ||
            code==CURLE_OPERATION_TIMEDOUT || code==CURLE_RECV_ERROR || code==CURLE_SEND_ERROR ||
            code==CURLE_GOT_NOTHING || code==CURLE_PARTIAL_FILE ||
            status==500 || status==502 || status==503 || status==504;
        if (job.generation!=generation) return;
        if (transient) {
            if (state==State::HalfOpen || ++failures>=5) open();
            else job.reply.retryable=true;
        } else if (code==CURLE_OK && status>=200 && status<500) {
            // 403/404 也能证明端点可达，业务层仍须拒绝这次读写。
            failures=0;
            state=State::Closed;
        } else {
            abandon(job);
        }
    }
};

// 只有事件线程可修改 Multi 和活跃集合。跨线程提交只入队并唤醒 poll，
// 不占用数据库工作线程。每个传输有超时，满载直接失败，禁止无限排队。
class Engine {
    using Job = std::unique_ptr<Transfer>;
    std::string endpoint = setting("MCD_S3_ENDPOINT") + "/" + setting("MCD_S3_BUCKET");
    std::string credentials = setting("MCD_S3_ACCESS_KEY") + ":" + setting("MCD_S3_SECRET_KEY");
    std::string signature = "aws:amz:" + setting("MCD_S3_REGION") + ":s3";
    CURLM* multi = curl_multi_init();
    std::mutex mutex;
    std::deque<Job> pending;
    std::unordered_map<CURL*,Job> active;
    OriginCircuit circuit;
    std::jthread thread;

    void run(std::stop_token stop) {
        for (;;) {
            std::deque<Job> jobs;
            { std::lock_guard lock(mutex); jobs.swap(pending); }
            if (stop.stop_requested() && jobs.empty() && active.empty()) break;
            for (auto& job : jobs) {
                auto* easy = job->easy;
                if (active.size()>=32 || (job->cancelled && job->cancelled()) || !circuit.admit(*job)) {
                    job->done({});
                } else if (curl_multi_add_handle(multi,easy)!=CURLM_OK) {
                    circuit.abandon(*job);
                    job->done({});
                } else active.emplace(easy,std::move(job));
            }
            // 断连与失租不需要等到四秒网络超时。先摘除句柄，回调仍只交付一次。
            for (auto it=active.begin(); it!=active.end();) {
                auto& job=it->second;
                if (!job->cancelled || !job->cancelled()) { ++it; continue; }
                curl_multi_remove_handle(multi,it->first);
                circuit.abandon(*job);
                job->done({});
                it=active.erase(it);
            }
            int running{}, left{};
            curl_multi_perform(multi,&running);
            while (auto* msg = curl_multi_info_read(multi,&left)) {
                if (msg->msg != CURLMSG_DONE) continue;
                auto* easy = msg->easy_handle;
                auto job = std::move(active.at(easy));
                active.erase(easy);
                if (msg->data.result == CURLE_OK) {
                    curl_easy_getinfo(easy,CURLINFO_RESPONSE_CODE,&job->reply.status);
                    curl_off_t length = -1;
                    curl_easy_getinfo(easy,CURLINFO_CONTENT_LENGTH_DOWNLOAD_T,&length);
                    job->reply.length = length;
                }
                circuit.complete(*job,msg->data.result);
                curl_multi_remove_handle(multi,easy);
                job->done(std::move(job->reply));
            }
            curl_multi_poll(multi,nullptr,0,250,nullptr);
        }
    }
public:
    Engine() {
        if (!multi) throw std::runtime_error("curl multi");
        thread = std::jthread([this](std::stop_token stop){ run(stop); });
    }
    ~Engine() {
        thread.request_stop();
        curl_multi_wakeup(multi);
        thread.join();
        curl_multi_cleanup(multi);
    }
    void submit(std::string method, std::int64_t tenant, const std::string& id,
                std::string body, ObjectDone done, std::string range = {},
                std::function<bool()> cancelled = {}) {
        auto job = std::make_unique<Transfer>();
        auto* easy = job->easy;
        if (!easy || !valid_upload_id(id)) return done({});
        auto url = endpoint + "/tenants/" + std::to_string(tenant) + "/chunks/" + id;
        job->input = std::move(body);
        job->done = std::move(done);
        job->cancelled = std::move(cancelled);
        bool ok = true;
        auto set = [&](CURLoption option, auto value) {
            if (curl_easy_setopt(easy,option,value)!=CURLE_OK) ok=false;
        };
        set(CURLOPT_URL,url.c_str());
        set(CURLOPT_USERPWD,credentials.c_str());
        set(CURLOPT_AWS_SIGV4,signature.c_str());
        set(CURLOPT_NOSIGNAL,1L);
        set(CURLOPT_CONNECTTIMEOUT_MS,1500L);
        set(CURLOPT_TIMEOUT_MS,4000L);
        set(CURLOPT_WRITEFUNCTION,Transfer::write);
        set(CURLOPT_WRITEDATA,job.get());
        set(CURLOPT_HEADERFUNCTION,Transfer::header);
        set(CURLOPT_HEADERDATA,job.get());
        if (method=="PUT") {
            job->headers = curl_slist_append(nullptr,"If-None-Match: *");
            set(CURLOPT_CUSTOMREQUEST,"PUT");
            set(CURLOPT_POSTFIELDSIZE_LARGE,static_cast<curl_off_t>(job->input.size()));
            set(CURLOPT_POSTFIELDS,job->input.data());
        } else if (method=="HEAD") {
            job->headers = curl_slist_append(nullptr,"x-amz-checksum-mode: ENABLED");
            set(CURLOPT_NOBODY,1L);
        }
        // libcurl 复制该字符串并加上 bytes=。从已授权计划生成，不转发客户端原文。
        if (!range.empty()) set(CURLOPT_RANGE,range.c_str());
        set(CURLOPT_HTTPHEADER,job->headers);
        if (!ok || (method!="GET" && !job->headers)) return job->done({});
        {
            std::lock_guard lock(mutex);
            if (pending.size()<32) pending.push_back(std::move(job));
        }
        if (job) return job->done({});
        curl_multi_wakeup(multi);
    }
};
Engine& engine() { static Engine instance; return instance; }
}

bool remote_storage() { return std::getenv("MCD_S3_ENDPOINT") != nullptr; }
void start_storage() {
    if (remote_storage()) {
        if (std::getenv("MCD_UPLOAD_DIR") || curl_global_init(CURL_GLOBAL_DEFAULT)!=CURLE_OK)
            throw std::runtime_error("ambiguous storage");
        engine();
    }
}
void fetch_object(std::int64_t tenant, std::string id, ObjectDone done, std::string range,
                  std::function<bool()> cancelled) {
    engine().submit("GET",tenant,id,{},std::move(done),std::move(range),std::move(cancelled));
}
void put_object(std::int64_t tenant, std::string id, std::string bytes, std::function<void(bool)> done) {
    // HEAD 返回的 SHA-256 是 Base64。没有可信摘要时只准登记待验，发布仍须远端重读。
    unsigned char raw[32], encoded[45];
    SHA256(reinterpret_cast<const unsigned char*>(bytes.data()),bytes.size(),raw);
    EVP_EncodeBlock(encoded,raw,32);
    std::string expected(reinterpret_cast<char*>(encoded),44);
    auto size = static_cast<std::int64_t>(bytes.size());
    engine().submit("PUT",tenant,id,std::move(bytes),[=](ObjectReply put) {
        if (put.status) return done(put.status==200);
        engine().submit("HEAD",tenant,id,{},[=](ObjectReply head) {
            done(head.status==200 && head.length==size &&
                 (head.checksum.empty() || head.checksum==expected));
        });
    });
}
