#pragma once
#include "object_store.hpp"
#include "flight.hpp"
#include <trantor/utils/ConcurrentTaskQueue.h>
#include "pg_store.hpp"
#include <drogon/drogon.h>
#include <atomic>
#include <random>
#include <semaphore>

namespace download {
using namespace drogon;
using Reply = std::function<void(const HttpResponsePtr&)>;
inline std::counting_semaphore<16> slots{16};

// 单个下载只允许一个回源请求。网络线程交接完整分片后，由连接所属的
// EventLoop 串行推进游标。慢客户端不触发下一片 GET，下载结束归还全局名额。
struct Stream : std::enable_shared_from_this<Stream> {
    std::int64_t tenant{};
    DownloadPlan plan;
    std::weak_ptr<trantor::TcpConnection> connection;
    trantor::AsyncStreamPtr stream;
    Reply reply;
    size_t index{};
    size_t watermark{};
    std::chrono::steady_clock::time_point deadline;
    using Clock = std::chrono::steady_clock;
    using Dispatch = std::function<bool(std::function<void()>)>;
    Dispatch dispatch;
    std::atomic_bool stopped{false}; // 仅停止标志允许 Multi 线程跨线程读取
    unsigned retries{};
    bool waiting{}; // 仅连接循环读写，超时和成功只允许一方接管回复

    ~Stream() {
        // 断连、回源错误和正常完成共用清理。队列拥塞、进程退出时靠数据库 TTL 兜底。
        // 归还下载名额之前必须完成清理尝试，否则新流会复用仍在排队的释放额度。
        if (dispatch && dispatch([t=tenant,v=plan.version,id=plan.lease.id] {
            try { release_read(t,v,id); }
            catch (...) { LOG_WARN << "read lease release deferred"; }
            slots.release();
        })) return;
        slots.release();
    }

    Clock::time_point cutoff() const {
        // 留出 TTL 的 10% 作为调度和漂移余量。只有确认提交的续租才能移动此界限。
        return plan.lease.start+plan.lease.ttl*9/10;
    }
    bool usable() {
        if (stopped) return false;
        if (Clock::now()<cutoff()) return true;
        stop();
        return false;
    }
    void stop() {
        stopped=true;
        if (waiting) {
            waiting=false;
            auto error=HttpResponse::newHttpResponse();
            error->setStatusCode(k503ServiceUnavailable);
            return reply(error);
        }
        if (auto conn=connection.lock()) conn->forceClose();
    }
    // 定时器不拥有下载。所有可变状态只在连接循环读写，数据库线程仅接收值副本。
    // 独立截止定时器覆盖慢客户端、等待 MinIO 和卡在数据库队列中的续租。
    void guard_deadline(Clock::time_point expected) {
        auto conn=connection.lock();
        // 上一轮的定时器不能打断已经续约的新一轮。若定时器因精度提前唤醒则补排。
        if (!conn || expected!=cutoff() || !usable()) return;
        auto delay=std::chrono::duration<double>(expected-Clock::now()).count();
        conn->getLoop()->runAfter(std::max(0.001,delay),[weak=weak_from_this(),expected] {
            if (auto self=weak.lock()) self->guard_deadline(expected);
        });
    }
    void schedule() {
        auto conn=connection.lock();
        if (!conn || !usable()) return;
        auto weak=weak_from_this();
        guard_deadline(cutoff());
        auto when=plan.lease.start+plan.lease.ttl/3;
        conn->getLoop()->runAfter(std::max(0.001,std::chrono::duration<double>(when-Clock::now()).count()),
            [weak]{ if (auto self=weak.lock()) self->renew(); });
    }
    void retry() {
        if (auto conn=connection.lock())
            conn->getLoop()->runAfter(0.25,[weak=weak_from_this()] {
                if (auto self=weak.lock()) self->renew();
            });
    }
    void renew() {
        auto conn=connection.lock();
        if (!conn || !conn->connected() || !usable()) return;
        auto attempt=plan.lease;
        attempt.start=Clock::now();
        if (!dispatch([weak=weak_from_this(),loop=conn->getLoop(),t=tenant,v=plan.version,attempt] {
            auto result=Renewal::Retry;
            try { result=renew_read(t,v,attempt); }
            catch (...) { LOG_WARN << "read lease renewal unconfirmed"; }
            loop->queueInLoop([weak,result,start=attempt.start] {
                auto self=weak.lock();
                if (!self || !self->usable()) return;
                if (result==Renewal::Lost) return self->stop();
                if (result==Renewal::Retry) return self->retry();
                self->plan.lease.start=start;
                self->schedule();
            });
        })) retry();
    }

    // 连接循环先启动租约保护，再交给有界缓存线程。后台只观察原子停止位和连接，
    // 完成时回到同一个 EventLoop 再核对最新租约，迟到的回调不能恢复已终止的流。
    void start(trantor::ConcurrentTaskQueue& queue,metadata::Flights& flights) {
        schedule();
        if (!plan.parts.empty()) return next();
        auto conn=connection.lock();
        if (!conn || !conn->connected() || !usable()) return;
        auto end=plan.lease.start+std::chrono::seconds(2);
        waiting=true;
        conn->getLoop()->runAfter(std::max(.001,std::chrono::duration<double>(end-Clock::now()).count()),
            [weak=weak_from_this()] {
                if (auto self=weak.lock(); self && self->waiting) self->stop();
            });
        auto active=[weak=weak_from_this()] {
            auto self=weak.lock();
            if (!self || self->stopped.load()) return false;
            auto c=self->connection.lock();
            return c && c->connected();
        };
        auto finish=[self=shared_from_this(),loop=conn->getLoop(),end](metadata::Result result) {
            loop->queueInLoop([self,end,result] {
                auto c=self->connection.lock();
                if (!c || !c->connected() || !self->usable()) return;
                self->waiting=false;
                if (result && Clock::now()<end) {
                    try { self->plan.crop(*result); }
                    catch (...) { return self->received({}); }
                    return self->next();
                }
                self->received({});
            });
        };
        if (!flights.join(plan.layout.key,active,finish,
                [layout=plan.layout,end](const metadata::Active& any) {
                    return metadata::load(layout,end,any);
                },
                [&queue](metadata::Flights::Job job){ queue.runTaskInQueue(std::move(job)); },
                metadata::config().merge)) return stop();

    }

    void next() {
        auto conn = connection.lock();
        if (!conn || !conn->connected() || !usable()) return;
        if (index && conn->bytesSent()<watermark) {
            if (std::chrono::steady_clock::now()>=deadline) return conn->forceClose();
            conn->getLoop()->runAfter(0.01,[self=shared_from_this()] { self->next(); });
            return;
        }
        if (index == plan.parts.size()) {
            stopped=true;
            return stream->close();
        }
        const auto& part=plan.parts[index];
        auto range=part.slice.length==part.size ? std::string{} : part.slice.inclusive();
        fetch_object(tenant,part.object,[self=shared_from_this()](ObjectReply r) {
            // 完整对象仍验证 SHA-256。局部内容无法用整片摘要校验，必须严格核对
            // 源站返回的闭区间和总长度，尤其不能接受源站忽略 Range 后的 200。
            const auto& part=self->plan.parts[self->index];
            const bool whole=part.slice.length==part.size;
            const bool valid=whole
                ? r.status==200 && digest_hex(r.bytes)==part.digest
                : r.status==206 && r.content_range=="bytes "+part.slice.inclusive()+"/"+std::to_string(part.size);
            if (!valid || r.length<0 || r.length!=part.slice.length || r.bytes.size()!=part.slice.length)
                r.status=0;
            if (auto conn=self->connection.lock()) {
                conn->getLoop()->queueInLoop([self,r=std::move(r)]() mutable {
                    self->received(std::move(r));
                });
            }
        },std::move(range),[weak=weak_from_this()] {
            auto self=weak.lock();
            if (!self || self->stopped.load()) return true;
            auto conn=self->connection.lock();
            return !conn || !conn->connected();
        });
    }
    void send(const std::string& data) {
        auto conn = connection.lock();
        if (!conn || !conn->connected() || !usable()) return;
        // 累计有效载荷下界。不能用源站完成时间推断客户端已消费数据。
        watermark = conn->bytesSent()+data.size();
        deadline = std::chrono::steady_clock::now()+std::chrono::seconds(60);
        if (stream->send(data)) {
            ++index;
            next();
        }
    }
    void received(ObjectReply r) {
        auto conn = connection.lock();
        if (!conn || !conn->connected() || !usable()) return;
        // 同一片在校验通过之前没有向下游写入任何字节，可以安全重取相同范围。
        // 退避不占用 Multi 线程。定时器持有流但不持有失败响应体，唤醒后 next()
        // 再检查连接和租约。无论失败多少次都只占一个下载名额。
        if (r.retryable && retries<2) {
            thread_local std::mt19937 random(std::random_device{}());
            const int base=50 << retries++;
            const auto ms=std::uniform_int_distribution<int>(base,2*base)(random);
            conn->getLoop()->runAfter(ms/1000.0,[self=shared_from_this()] { self->next(); });
            return;
        }
        retries=0;
        if (!r.status) {
            if (stream) return conn->forceClose();
            auto error = HttpResponse::newHttpResponse();
            error->setStatusCode(k503ServiceUnavailable);
            return reply(error);
        }
        if (stream) return send(r.bytes);
        // Drogon ResponseStream::send 会添加 chunked 帧。已知 Content-Length 时
        // 必须发送原始字节。等框架排好响应头后，在连接事件循环接管异步输出；
        // 空 buffer 是清理通知，不能再次启动下载。每个流只交接一次。
        auto response = HttpResponse::newStreamResponse(
            [self=shared_from_this(),data=std::move(r.bytes)](char* buffer,size_t) mutable -> size_t {
                if (buffer && !self->stream) {
                    if (auto conn=self->connection.lock()) {
                        self->stream=conn->sendAsyncStream();
                        self->send(data);
                        std::string{}.swap(data);
                    }
                }
                return 0;
            });
        const auto& selected=plan.selection;
        response->addHeader("Accept-Ranges","bytes");
        response->addHeader("Content-Length",std::to_string(selected.bytes.length));
        if (selected.kind==Kind::Partial) {
            response->setStatusCode(k206PartialContent);
            response->addHeader("Content-Range","bytes "+selected.bytes.inclusive()+"/"+std::to_string(plan.size));
        }
        response->setContentTypeCode(CT_APPLICATION_OCTET_STREAM);
        response->addHeader("Cache-Control","private, no-store");
        response->addHeader("X-Version-Id",plan.version);
        auto respond=std::move(reply);
        respond(response);
    }
};
}
