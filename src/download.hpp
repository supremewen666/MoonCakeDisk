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
    ResponseStreamPtr stream;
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
        fetch_object(tenant,plan.parts[index].object,[self=shared_from_this()](ObjectReply r) {
            // 在移交给 Drogon 之前核对实际字节，避免在 HTTP 事件循环计算摘要。
            const auto& part=self->plan.parts[self->index];
            if (r.status==200 && (r.bytes.size()!=part.size || digest_hex(r.bytes)!=part.digest))
                r.status=0;
            if (auto conn=self->connection.lock()) {
                conn->getLoop()->queueInLoop([self,r=std::move(r)]() mutable {
                    self->received(std::move(r));
                });
            }
        });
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
        if (r.status!=200) {
            if (stream) return conn->forceClose();
            auto error = HttpResponse::newHttpResponse();
            error->setStatusCode(k503ServiceUnavailable);
            return reply(error);
        }
        if (stream) return send(r.bytes);
        // 首片成功才交付响应头。Drogon 的异步流使用 HTTP chunked 编码。
        auto response = HttpResponse::newAsyncStreamResponse(
            [self=shared_from_this(),data=std::move(r.bytes)](ResponseStreamPtr stream) {
                self->stream=std::move(stream);
                self->send(data);
            });
        response->setContentTypeCode(CT_APPLICATION_OCTET_STREAM);
        response->addHeader("Cache-Control","private, no-store");
        response->addHeader("X-Version-Id",plan.version);
        auto respond=std::move(reply);
        respond(response);
    }
};
}
