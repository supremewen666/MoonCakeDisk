#include "redis.hpp"
#include <algorithm>
#include <arpa/inet.h>
#include <charconv>
#include <cstdlib>
#include <fcntl.h>
#include <mutex>
#include <poll.h>
#include <random>
#include <stdexcept>
#include <unistd.h>

namespace metadata {
using namespace std::chrono_literals;
namespace {
int setting(const char* name, int fallback, int low, int high) {
    auto raw=std::getenv(name);
    if (!raw) return fallback;
    int n{};
    std::string_view value(raw);
    auto end=raw+value.size();
    auto [p,ec]=std::from_chars(raw,end,n);
    if (p!=end || ec!=std::errc{} || n<low || n>high) throw std::invalid_argument(name);
    return n;
}

// 仅允许可信的回环 Redis。每个工作线程独占一条连接，没有请求流水线。
// 超时后整条连接作废，避免迟到的上一条回复被下一个租户消费。
struct Socket {
    int fd=-1;
    void reset() {
        if (fd>=0) close(fd);
        fd=-1;
    }
    ~Socket() { reset(); }

    bool ready(short event, Deadline end) {
        for (;;) {
            auto left=std::chrono::ceil<std::chrono::milliseconds>(end-Clock::now()).count();
            if (left<=0) return false;
            pollfd p{fd,event,0};
            auto n=poll(&p,1,static_cast<int>(left));
            if (n<0 && errno==EINTR) continue;
            return n>0 && (p.revents&event) && Clock::now()<end;
        }
    }

    bool open_local(Deadline end) {
        if (fd>=0) return true;
        fd=socket(AF_INET,SOCK_STREAM,0);
        if (fd<0 || fcntl(fd,F_SETFL,O_NONBLOCK)<0 || fcntl(fd,F_SETFD,FD_CLOEXEC)<0) return false;
#ifdef SO_NOSIGPIPE
        int yes=1;
        if (setsockopt(fd,SOL_SOCKET,SO_NOSIGPIPE,&yes,sizeof yes)) return false;
#endif
        sockaddr_in addr{};
        addr.sin_family=AF_INET;
        addr.sin_port=htons(config().port);
        addr.sin_addr.s_addr=htonl(INADDR_LOOPBACK);
        if (!connect(fd,reinterpret_cast<sockaddr*>(&addr),sizeof addr)) return true;
        if (errno!=EINPROGRESS || !ready(POLLOUT,end)) return false;
        int error{};
        socklen_t size=sizeof error;
        return !getsockopt(fd,SOL_SOCKET,SO_ERROR,&error,&size) && !error;
    }

    // 只解析 RESP2 GET/SET 的三种成功应答。先验证长度，再接收正文。
    // 短写、分段到达和 EINTR 共用一次绝对期限，慢速逐字节回复也不能无限续期。
    Reply exchange(std::string_view bytes, Deadline end, bool write) {
        if (!open_local(end)) return {Status::Unavailable};
        while (!bytes.empty() && ready(POLLOUT,end)) {
            auto n=send(fd,bytes.data(),bytes.size(),MSG_NOSIGNAL);
            if (n<0 && (errno==EINTR || errno==EAGAIN)) continue;
            if (n<=0) return {Status::Unavailable};
            bytes.remove_prefix(n);
        }
        std::string input;
        char buf[4096];
        while (bytes.empty() && ready(POLLIN,end)) {
            auto n=recv(fd,buf,sizeof buf,0);
            if (n<0 && (errno==EINTR || errno==EAGAIN)) continue;
            if (n<=0) break;
            input.append(buf,n);
            auto pos=input.find("\r\n");
            if (pos==input.npos && input.size()<=16) continue;
            if (write || input.starts_with('-'))
                return {write && input=="+OK\r\n" ? Status::Hit : Status::Unavailable};
            if (input=="$-1\r\n") return {Status::Miss};
            if (!input.starts_with('$') || pos>16 || pos<2) break;
            unsigned size{};
            auto [p,ec]=std::from_chars(input.data()+1,input.data()+pos,size);
            if (ec!=std::errc{} || p!=input.data()+pos || size>32768) return {Status::Corrupt};
            if (input.size()<pos+4+size) continue;
            if (input.size()==pos+4+size && input.ends_with("\r\n"))
                return {Status::Hit,input.substr(pos+2,size)};
            break;
        }
        return {Status::Unavailable};
    }
};

Reply command(std::initializer_list<std::string_view> args, Deadline deadline) {
    if (Clock::now()>=deadline) return {Status::Cancelled};
    if (!config().port) return {Status::Unavailable};
    std::string request="*"+std::to_string(args.size())+"\r\n";
    for (auto s:args) {
        request+="$"+std::to_string(s.size())+"\r\n";
        request.append(s).append("\r\n");
    }
    // 打开后只允许一个半开探测。失败递增代次，旧连接的成功不能关闭新一轮熔断。
    static std::mutex mutex;
    static Deadline retry{};
    static unsigned generation{};
    thread_local Socket socket;
    thread_local unsigned seen{};
    unsigned epoch;
    {
        std::lock_guard guard(mutex);
        if (Clock::now()<retry) return {Status::Unavailable};
        if (retry!=Deadline{}) retry=Deadline::max();
        epoch=generation;
    }
    if (seen!=epoch) socket.reset();
    seen=epoch;
    Reply result{Status::Unavailable};
    try {
        result=socket.exchange(request,std::min(deadline,Clock::now()+std::chrono::milliseconds(config().timeout_ms)),*args.begin()=="SET");
    } catch (...) { /* 分配失败也必须释放半开探测资格 */ }
    if (result.status==Status::Unavailable || result.status==Status::Corrupt) socket.reset();
    std::lock_guard guard(mutex);
    if (epoch==generation) {
        if (result.status==Status::Unavailable) {
            ++generation;
            retry=Clock::now()+250ms;
        } else retry={};
    }
    return result;
}
}

const Config& config() {
    static Config cfg{setting("MCD_REDIS_PORT",0,0,65535),setting("MCD_REDIS_TTL_MS",60000,100,3600000),
                      setting("MCD_REDIS_TIMEOUT_MS",25,1,100),
                      setting("MCD_REDIS_NEGATIVE",0,0,1)!=0,setting("MCD_REDIS_MERGE",1,0,1)!=0,
                      setting("MCD_REDIS_WHOLE",0,0,1)!=0,
                      setting("MCD_L1_ENTRIES",0,0,65536),
                      setting("MCD_L1_BYTES",4194304,1,67108864),
                      setting("MCD_L1_TTL_MS",5000,1,60000)};
    if (cfg.local_entries && !cfg.port) throw std::invalid_argument("L1 requires Redis");
    return cfg;
}
std::string scoped(long long tenant,const std::string& suffix) {
    return "mcd:1:"+std::to_string(tenant)+":"+suffix;
}
Reply lookup(const std::string& key, Deadline end) {
    return command({"GET",key},end);
}
bool fill(const std::string& key,const std::string& value,Deadline end,bool negative) {
    if (value.size()>32768) return false;
    thread_local std::mt19937 random(std::random_device{}());
    int ttl=negative ? 5000 : config().ttl_ms;
    ttl+=std::uniform_int_distribution<int>(-ttl/10,ttl/10)(random);
    return command({"SET",key,value,"PX",std::to_string(ttl)},end).status==Status::Hit;
}
}
