#pragma once
#include "object_store.hpp"
#include "pg_store.hpp"
#include <drogon/drogon.h>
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
    ~Stream() { slots.release(); }

    void next() {
        auto conn = connection.lock();
        if (!conn || !conn->connected()) return;
        if (index == plan.parts.size()) return stream->close();
        if (index && conn->bytesSent()<watermark) {
            if (std::chrono::steady_clock::now()>=deadline) return conn->forceClose();
            conn->getLoop()->runAfter(0.01,[self=shared_from_this()] { self->next(); });
            return;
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
        },std::move(range));
    }
    void send(const std::string& data) {
        auto conn = connection.lock();
        if (!conn || !conn->connected()) return;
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
        if (!conn || !conn->connected()) return;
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
