#include <semaphore>
#include "local_cache.hpp"
#include "object_store.hpp"
#include "upload_http.hpp"
#include <charconv>

namespace metadata {
namespace {
// 定长 UUID、摘要和十进制长度。校验和覆盖键和全部有序记录，能识别错键和截断。
// Redis 必须处于可信服务域，普通摘要无法抵御能同时改写正文与摘要的攻击者。
std::string encode(const ManifestSlice& layout,const Descriptors& parts) {
    std::string body;
    for (const auto& part:parts)
        body+=part.object+part.digest+std::to_string(part.size)+"\n";
    return digest_hex(layout.key+"\n"+body)+body;
}
Result decode(const ManifestSlice& layout,std::string_view value) {
    if (value.size()<64 || value.substr(0,64)!=digest_hex(layout.key+"\n"+std::string(value.substr(64)))) return {};
    value.remove_prefix(64);
    auto parts=std::make_shared<Descriptors>();
    for (auto i=layout.first;i<=layout.last;++i) {
        auto pos=value.find('\n');
        if (pos<101 || pos>120 || !valid_upload_id(value.substr(0,36))) return {};
        auto digest=value.substr(36,64);
        if (digest.find_first_not_of("0123456789abcdef")!=digest.npos) return {};
        std::uint64_t size{};
        auto [p,ec]=std::from_chars(value.data()+100,value.data()+pos,size);
        if (ec!=std::errc{} || p!=value.data()+pos ||
            size!=std::min(layout.stride,layout.size-i*layout.stride)) return {};
        parts->push_back({std::string(value.substr(0,36)),size,std::string(digest),{}});
        value.remove_prefix(pos+1);
    }
    return value.empty() ? parts : Result{};
}
}

Result load(const ManifestSlice& layout,Deadline end,const Active& active) {
    if (!active() || Clock::now()>=end) return {};
    // 在 Flights 选出加载者之后才触碰本地索引，避免同键等待者逐个争用 LRU 锁。
    // 所有路径共享同一份不可变结果。缓存不可分配时，仍然交付已验证的描述。
    const auto& cfg=config();
    static LocalCache<> local(cfg.local_entries,cfg.local_bytes,std::chrono::milliseconds(cfg.local_ttl_ms));
    if (auto parts=local.get(layout.key)) return parts;
    auto remember=[&](Result parts) {
        if (cfg.local_entries && active() && Clock::now()<end) {
            try { local.put(layout.key,parts); }
            catch (const std::bad_alloc&) { /* 可选优化，分配失败按未驻留处理 */ }
        }
        return parts;
    };
    auto reply=lookup(layout.key,end);
    if (reply.status==Status::Hit)
        if (auto parts=decode(layout,reply.value)) return remember(std::move(parts));
    if (!active() || Clock::now()>=end) return {};
    // PostgreSQL 池只有两条连接。一个许可覆盖借连接到事务销毁的整个区间。
    // Redis 往返和用户回调都不能占住许可，否则慢缓存会让无关键饥饿。
    using namespace std::chrono_literals;
    static std::binary_semaphore origin{1};
    if (!origin.try_acquire_until(std::min(end,Clock::now()+40ms))) return {};
    Result result;
    {
        struct ReturnSlot { ~ReturnSlot() { origin.release(); } } guard;
        if (!active() || Clock::now()>=end) return {};
        result=std::make_shared<Descriptors>(fetch_descriptors(layout,end,active));
    }
    if (active() && reply.status!=Status::Unavailable)
        fill(layout.key,encode(layout,*result),end);
    return remember(std::move(result));
}
}
