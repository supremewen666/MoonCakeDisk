#include "download.hpp"
#include "idempotency.hpp"
#include "upload_http.hpp"
#include "verification.hpp"
#include <thread>
#include "bearer_token.hpp"
#include "jwt_token_verifier.hpp"
#include "pg_store.hpp"

#include <drogon/drogon.h>
#include <trantor/utils/ConcurrentTaskQueue.h>
#include <chrono>
#include <cstdlib>
#include <charconv>
#include <fstream>
#include <iostream>
#include <semaphore>

namespace {
using namespace drogon;
// Drogon 为每个请求提供一个回复回调。每条处理路径只能回复一次。
using Reply = std::function<void(const HttpResponsePtr&)>;

HttpResponsePtr response(HttpStatusCode code, const Json::Value& json) {
    auto result = HttpResponse::newHttpJsonResponse(json);
    result->setStatusCode(code);
    // 身份响应按用户变化，禁止客户端和共享缓存保存这份响应。
    result->addHeader("Cache-Control", "no-store");
    return result;
}

HttpResponsePtr failure(HttpStatusCode code, const char* reason) {
    Json::Value body;
    body["error"] = reason;
    return response(code, body);
}

// 2.1f · false 禁用框架默认构造，注册时注入已配置的验证器。
// 多个请求可以共享只读验证器，当前用户只能保存在各自的请求中。
class AuthFilter final : public HttpFilter<AuthFilter, false> {
    std::shared_ptr<const TokenVerifier> verifier_;
public:
    explicit AuthFilter(std::shared_ptr<const TokenVerifier> verifier) : verifier_(std::move(verifier)) {}

    void doFilter(const HttpRequestPtr& request, FilterCallback&& reject,
                  FilterChainCallback&& next) override {
        // 提取的 string_view 借用请求头。仅在请求存活期间同步使用，不交给后台任务。
        const auto token = extract_bearer_token(request->getHeader("authorization"));
        // 默认分支为 MalformedToken。没有 Bearer 凭证时跳过验签，走统一拒绝路径。
        AuthResult result;
        if (token) {
            try {
                result = verifier_->verify(*token);
            } catch (const std::system_error&) {
                // 验签组件故障无法确定用户身份，停止处理，并与客户端凭证无效的 401 区分。
                return reject(failure(k503ServiceUnavailable, "auth_unavailable"));
            }
        }
        // get_if 只在 variant 当前保存 AuthIdentity 时返回非空指针。
        // 指针指向局部 result 内部，因此复制 *id 到本次请求，避免过滤器返回后悬空。
        if (const auto* id = std::get_if<AuthIdentity>(&result)) {
            request->attributes()->insert("identity", *id);
            // 放行到下一环节，同时退出过滤器，防止下面的 401 再回复一次。
            return next();
        }
        // 不向客户端泄漏具体验签失败步骤。挑战头说明这个接口接受 Bearer 认证。
        auto denied = failure(k401Unauthorized, "unauthorized");
        denied->addHeader("WWW-Authenticate", "Bearer");
        reject(denied);
    }
};

HttpResponsePtr create_response(std::int64_t creator, std::string name) {
    PgStore database;
    try {
        auto result = create_tenant(database, creator, std::move(name));
        if (!result) {
            switch (result.error()) {
                case CreateTenantError::EmptyName: return failure(k400BadRequest, "empty_name");
                case CreateTenantError::NameTooLong: return failure(k400BadRequest, "name_too_long");
                case CreateTenantError::InvalidNameCharacter: return failure(k400BadRequest, "invalid_name_character");
            }
        }
        Json::Value body;
        body["tenant_id"] = Json::Int64(result->tenant_id);
        body["name"] = result->name;
        body["role"] = "admin";
        return response(k201Created, body);
    } catch (const CommitUnknown&) {
        LOG_ERROR << "create_tenant commit_unknown";
        return failure(k503ServiceUnavailable, "commit_unknown");
    } catch (const StorageFailure& error) {
        LOG_ERROR << "create_tenant storage_failure " << error.what();
        return failure(k503ServiceUnavailable, "storage_failure");
    } catch (const std::exception&) {
        LOG_ERROR << "create_tenant unexpected_failure";
        return failure(k500InternalServerError, "internal_error");
    }
}

// 2.2 · 线程数限制同时运行的数据库操作，信号量限制排队和运行的操作总数。
// 成员逆序析构，先销毁队列，再释放任务回调借用的信号量。
struct DatabaseWorkers {
    std::counting_semaphore<32> capacity{32};
    // 16 条在途流各预留一次续租和一次释放，不与普通请求争入队资格。
    // 共用原来的两条工作线程和两条连接，池大小保持不变。
    std::counting_semaphore<32> lease_capacity{32};
    std::binary_semaphore cleanup{1};
    metadata::Flights flights;
    trantor::ConcurrentTaskQueue metadata_queue{2, "metadata"};
    trantor::ConcurrentTaskQueue queue{2, "tenant"};
};

// ID 必须是完整的正整数。拒绝 42abc 之类只能解析前缀的路径参数。
std::optional<std::int64_t> parse_id(std::string_view text) {
    std::int64_t id{};
    const auto end = text.data() + text.size();
    const auto [pos, ec] = std::from_chars(text.data(), end, id);
    if (ec != std::errc{} || pos != end || id <= 0) return std::nullopt;
    return id;
}

HttpResponsePtr member_response(const AddMemberCommand& command) {
    PgMembershipStore db;
    const auto result = add_member(db, command);
    if (!result) {
        switch (result.error()) {
            case AddMemberError::InvalidRole: return failure(k400BadRequest, "invalid_role");
            case AddMemberError::TenantNotFound: return failure(k404NotFound, "tenant_not_found");
            case AddMemberError::Forbidden: return failure(k403Forbidden, "forbidden");
            case AddMemberError::AlreadyMember: return failure(k409Conflict, "already_member");
        }
    }
    Json::Value body;
    body["code"] = 0;
    body["message"] = "success";
    body["data"]["tenant_id"] = Json::Int64(result->tenant_id);
    body["data"]["user_id"] = Json::Int64(result->user_id);
    body["data"]["role"] = result->role;
    return response(k201Created, body);
}

// 队列持有回调和命令值，不能捕获局部变量引用。异常在工作线程内转换，避免逃出线程。
void submit_database(DatabaseWorkers& workers, Reply reply, std::function<HttpResponsePtr()> task) {
    if (!workers.capacity.try_acquire()) return reply(failure(k503ServiceUnavailable, "busy"));
    workers.queue.runTaskInQueue([capacity = &workers.capacity, reply = std::move(reply),
                                  task = std::move(task)] {
        HttpResponsePtr result;
        try {
            result = task();
        } catch (const CommitUnknown&) {
            result = failure(k503ServiceUnavailable, "commit_unknown");
        } catch (const StorageFailure& error) {
            LOG_ERROR << "tenant storage_failure " << error.what();
            result = failure(k503ServiceUnavailable, "storage_failure");
        } catch (const std::exception&) {
            result = failure(k500InternalServerError, "internal_error");
        }
        capacity->release();
        if (result) reply(result); // 空指针表示异步后续步骤已接管回复
    });
}

// 目录参数只接受正整数 ID 或 root 别名，企业 ID 和目录 ID 必须同时参与后续查询。
std::optional<FolderTarget> folder_target(const HttpRequestPtr& req, std::string_view tenant,
                                          std::string_view folder) {
    auto tid = parse_id(tenant);
    auto id = parse_id(folder);
    if (!tid || (!id && folder != "root")) return std::nullopt;
    return FolderTarget{*tid, req->attributes()->get<AuthIdentity>("identity").user_id, id};
}

// 目录 POST 与 ACL PUT 均只接受单字段 JSON。严格拒绝重复键及伪造的身份字段。
std::optional<std::string> single_string(const HttpRequestPtr& req, const char* field) {
    Json::CharReaderBuilder builder;
    Json::CharReaderBuilder::strictMode(&builder.settings_);
    builder["stackLimit"] = 16;
    std::unique_ptr<Json::CharReader> reader(builder.newCharReader());
    Json::Value body;
    const auto data = req->body();
    try {
        if (!data.empty() && reader->parse(data.data(), data.data()+data.size(), &body, nullptr) &&
            body.isObject() && body.size()==1 && body[field].isString()) return body[field].asString();
    } catch (const Json::Exception&) {
        return std::nullopt;
    }
    return std::nullopt;
}

// GET、创建和删除共享隐藏规则。只有已授权的请求才能收到非空冲突。
HttpResponsePtr folder_failure(FolderError error) {
    switch (error) {
        case FolderError::Hidden: return failure(k404NotFound, "folder_not_found");
        case FolderError::ReadOnly: return failure(k403Forbidden, "read_only");
        case FolderError::InvalidName: return failure(k400BadRequest, "invalid_name");
        case FolderError::RootProtected: return failure(k403Forbidden, "root_protected");
        case FolderError::NotEmpty: return failure(k409Conflict, "folder_not_empty");
    }
    return failure(k500InternalServerError, "unknown_folder_error");
}

HttpResponsePtr folder_response(FolderTarget target, const std::optional<std::string>& name) {
    auto work = begin_folder(target);
    const auto result = access_folder(*work, name);
    if (!result) return folder_failure(result.error());
    Json::Value body;
    body["id"] = Json::Int64(result->id);
    body["name"] = result->name;
    return response(result->created ? k201Created : k200OK, body);
}

void register_folders(const std::shared_ptr<DatabaseWorkers>& workers) {
    const std::string base = "/api/v1/tenants/{1}/folders/{2}";
    app().registerHandler(base, [workers](const HttpRequestPtr& req, Reply&& reply,
                                         std::string tenant, std::string folder) {
        auto target = folder_target(req, tenant, folder);
        if (!target) return reply(failure(k400BadRequest, "invalid_id"));
        submit_database(*workers, std::move(reply), [target] { return folder_response(*target, std::nullopt); });
    }, {Get, AuthFilter::classTypeName()});

    app().registerHandler(base, [workers](const HttpRequestPtr& req, Reply&& reply,
                                         std::string tenant, std::string folder) {
        auto target = folder_target(req, tenant, folder);
        if (!target) return reply(failure(k400BadRequest, "invalid_id"));
        // 只复制已认证身份与 URL 编号。等锁、判空、提交全部在数据库工作线程完成。
        submit_database(*workers, std::move(reply), [target] {
            auto work = begin_folder(*target);
            const auto result = delete_folder(*work);
            if (!result) return folder_failure(result.error());
            auto empty = HttpResponse::newHttpResponse();
            empty->setStatusCode(k204NoContent);
            return empty;
        });
    }, {Delete, AuthFilter::classTypeName()});

    app().registerHandler(base + "/children", [workers](const HttpRequestPtr& req, Reply&& reply,
                                                       std::string tenant, std::string folder) {
        if (req->contentType() != CT_APPLICATION_JSON)
            return reply(failure(k415UnsupportedMediaType, "json_required"));
        auto target = folder_target(req, tenant, folder);
        auto name = single_string(req, "name");
        if (!target || !name) return reply(failure(k400BadRequest, "invalid_request"));
        // 后台任务只持有自己的目标和名称，不能依赖 req->body() 的生命周期。
        submit_database(*workers, std::move(reply), [target, name = std::move(name)] {
            return folder_response(*target, name);
        });
    }, {Post, AuthFilter::classTypeName()});

    app().registerHandler(base + "/acl/{3}", [workers](const HttpRequestPtr& req, Reply&& reply,
                                      std::string tenant, std::string folder, std::string subject) {
        if (req->contentType() != CT_APPLICATION_JSON)
            return reply(failure(k415UnsupportedMediaType, "json_required"));
        auto target = folder_target(req, tenant, folder);
        auto user = parse_id(subject);
        auto permission = single_string(req, "permission");
        if (!target || !user || !permission || (*permission!="read" && *permission!="deny" &&
            *permission!="write" && *permission!="inherit")) return reply(failure(k400BadRequest, "invalid_request"));
        submit_database(*workers, std::move(reply), [target, user, permission] {
            auto result = set_folder_acl(*target, *user, *permission);
            if (result == AclResult::Hidden) return failure(k404NotFound, "not_found");
            if (result == AclResult::Forbidden) return failure(k403Forbidden, "forbidden");
            Json::Value body;
            body["permission"] = *permission;
            return response(k200OK, body);
        });
    }, {Put, AuthFilter::classTypeName()});
}

void register_membership(const std::shared_ptr<DatabaseWorkers>& workers) {
    app().registerHandler("/api/v1/tenants/{1}/members",
        [workers](const HttpRequestPtr& req, Reply&& reply, std::string raw_id) {
            const auto id = parse_id(raw_id);
            if (!id) return reply(failure(k400BadRequest, "invalid_id"));
            if (req->contentType() != CT_APPLICATION_JSON)
                return reply(failure(k415UnsupportedMediaType, "json_required"));
            // 拒绝重复字段和伪造的操作者 ID。唯一可信操作者来自认证过滤器。
            Json::Value body;
            Json::CharReaderBuilder builder;
            Json::CharReaderBuilder::strictMode(&builder.settings_);
            builder["stackLimit"] = 16;
            std::unique_ptr<Json::CharReader> reader(builder.newCharReader());
            const auto data = req->body();
            try {
                if (data.empty() || !reader->parse(data.data(), data.data()+data.size(), &body, nullptr) ||
                    !body.isObject() || body.size()!=2 || !body["user_id"].isInt64() ||
                    body["user_id"].type() == Json::realValue ||
                    body["user_id"].asInt64() <= 0 || !body["role"].isString())
                    return reply(failure(k400BadRequest, "invalid_request"));
            } catch (const Json::Exception&) {
                return reply(failure(k400BadRequest, "invalid_request"));
            }
            AddMemberCommand command{req->attributes()->get<AuthIdentity>("identity").user_id,
                                     *id, body["user_id"].asInt64(), body["role"].asString()};
            auto key = req->getHeader("idempotency-key");
            if (req->headers().contains("idempotency-key") && !valid_upload_id(key))
                return reply(failure(k400BadRequest,"invalid_idempotency_key"));
            submit_database(*workers, std::move(reply), [command,key] {
                if (key.empty()) return member_response(command);
                auto saved = add_member_once(command,key);
                return response(static_cast<HttpStatusCode>(saved.status),saved.body);
            });
        }, {Post, AuthFilter::classTypeName()});

    app().registerHandler("/api/v1/tenants/{1}",
        [workers](const HttpRequestPtr& req, Reply&& reply, std::string raw_id) {
            const auto id = parse_id(raw_id);
            if (!id) return reply(failure(k400BadRequest, "invalid_id"));
            const auto actor = req->attributes()->get<AuthIdentity>("identity").user_id;
            submit_database(*workers, std::move(reply), [actor, id] {
                const auto state = dissolve_tenant(*id, actor);
                if (state == DissolveResult::Missing) return failure(k404NotFound, "tenant_not_found");
                if (state == DissolveResult::Forbidden) return failure(k403Forbidden, "forbidden");
                Json::Value body;
                body["status"] = "deleting";
                return response(k202Accepted, body);
            });
        }, {Delete, AuthFilter::classTypeName()});

    // 待处理任务保存在 PostgreSQL。定时器只投递一批，后台慢时跳过本轮，防止堆积。
    if (std::getenv("PGHOST") && std::getenv("PGDATABASE")) {
        app().registerBeginningAdvice([workers] {
            app().getLoop()->runEvery(1.0, [workers, tick=0u]() mutable {
                if (!workers->cleanup.try_acquire()) return;
                workers->queue.runTaskInQueue([done = &workers->cleanup, audit=tick++ % 60 == 0] {
                    try {
                        clean_tenant_batch();
                    } catch (const std::exception&) {
                        LOG_ERROR << "tenant cleanup failed, retry on next tick";
                    }
                    if (remote_storage() || std::getenv("MCD_UPLOAD_DIR")) {
                        try { maintain_quota(audit); }
                        catch (const std::exception&) { LOG_ERROR << "quota maintenance failed"; }
                    }
                    done->release();
                });
            });
        });
    }
}

void register_uploads(const std::shared_ptr<DatabaseWorkers>& workers) {
    const std::string base = "/api/v1/tenants/{1}/uploads/{2}";
    // 只有分片路由可以提交大正文。旧接口和创建会话仍执行原来的 8 KiB 上限。
    app().registerSyncAdvice([](const HttpRequestPtr& req) -> HttpResponsePtr {
        const auto& path = req->path();
        const bool part = req->method() == Put && path.find("/uploads/") != std::string::npos
                          && path.find("/parts/") != std::string::npos;
        if (!part && req->body().size() > 8192) return failure(k413RequestEntityTooLarge, "too_large");
        return nullptr;
    });
    auto dispatch = [workers](const HttpRequestPtr& req, Reply reply, const std::string& tenant,
                              const std::string& id, std::optional<int> number, bool publish = false) {
        auto tid = parse_id(tenant);
        if (!tid || !valid_upload_id(id)) return reply(failure(k400BadRequest, "invalid_id"));
        UploadTarget target{*tid, req->attributes()->get<AuthIdentity>("identity").user_id, id};
        // 队列按值持有请求，body 视图直到任务结束都有效。摘要和阻塞 I/O 都离开事件循环。
        const auto start = std::chrono::steady_clock::now();
        const auto operation = publish ? "publish_upload" : number ? "put_part" : req->method() == Get ? "get_upload" :
                               req->method() == Post ? "complete_upload" : "put_upload";
        // 包装回复回调，同时覆盖队列已满和存储异常路径。日志不含令牌、文件名或正文。
        auto observed = [reply = std::move(reply), start, operation](const HttpResponsePtr& response) {
            const auto elapsed = std::chrono::steady_clock::now() - start;
            const auto request_id = drogon::utils::getUuid();
            response->addHeader("X-Request-Id", request_id);
#ifdef MCD_CLUSTER_TEST
            // 测试进程的私有工作目录是控制面。handle_publish 已返回且事务已销毁，
            // 此时尚未调用 Drogon 回复回调。只由夹具创建标记，HTTP 输入无法开启。
            if (std::string_view(operation) == "publish_upload" && response->statusCode() == k201Created
                && std::ifstream("arm-publish")) {
                std::ofstream("publish-committed") << request_id;
                const auto limit = std::chrono::steady_clock::now() + std::chrono::seconds(5);
                while (std::chrono::steady_clock::now() < limit && std::ifstream("arm-publish"))
                    std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
#endif
            LOG_INFO << "request_id=" << request_id << " operation=" << operation
                     << " status=" << static_cast<int>(response->statusCode())
                     << " elapsed_ms=" << std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count();
            reply(response);
        };
        if (number && remote_storage()) {
            submit_database(*workers, observed, [=] {
                return start_remote_part(req,target,*number,[workers,observed](FinishPart finish) {
                    submit_database(*workers,observed,std::move(finish));
                });
            });
            return;
        }
        submit_database(*workers, std::move(observed), [req, target, number, publish] {
            if (publish) return handle_publish(req, target);
            return handle_upload(req, target, number);
        });
    };
    app().registerHandler(base, [dispatch](const HttpRequestPtr& req, Reply&& reply,
                                           std::string tenant, std::string id) {
        dispatch(req, std::move(reply), tenant, id, std::nullopt);
    }, {Get, Put, AuthFilter::classTypeName()});
    app().registerHandler(base + "/publish", [dispatch](const HttpRequestPtr& req, Reply&& reply,
                                            std::string tenant, std::string id) {
        dispatch(req, std::move(reply), tenant, id, std::nullopt, true);
    }, {Post, AuthFilter::classTypeName()});
    app().registerHandler(base + "/complete", [dispatch](const HttpRequestPtr& req, Reply&& reply,
                                             std::string tenant, std::string id) {
        dispatch(req, std::move(reply), tenant, id, std::nullopt);
    }, {Post, AuthFilter::classTypeName()});
    app().registerHandler(base + "/parts/{3}", [dispatch](const HttpRequestPtr& req, Reply&& reply,
                                           std::string tenant, std::string id, std::string part) {
        int number{};
        const auto end = part.data() + part.size();
        auto [pos, error] = std::from_chars(part.data(), end, number);
        if (error != std::errc{} || pos != end || number < 0 || part.front() == '-')
            return reply(failure(k400BadRequest, "invalid_part_number"));
        dispatch(req, std::move(reply), tenant, id, number);
    }, {Put, AuthFilter::classTypeName()});
}

void register_routes(std::shared_ptr<const TokenVerifier> verifier) {
    app().registerFilter(std::make_shared<AuthFilter>(std::move(verifier)));
    auto draining=std::make_shared<std::atomic_bool>(false);
    app().registerHandler("/health", [draining](const HttpRequestPtr&, Reply&& reply) {
        if (*draining) return reply(failure(k503ServiceUnavailable,"draining"));
        Json::Value body;
        body["status"] = "ok";
        reply(response(k200OK, body));
    }, {Get});
    // 2.1g · GET 读取当前身份，无请求体，也不接收调用者指定的用户 ID。
    // 注册参数中的 AuthFilter 保证未经认证的请求无法执行下面的处理函数。
    app().registerHandler("/api/v1/me", [](const HttpRequestPtr& request, Reply&& reply) {
        Json::Value body;
        // 用与过滤器一致的键和类型取出身份。Json::Int64 保留 BIGINT 范围。
        // 这里只回显认证结果，不查用户资料或判断企业成员权限。
        body["user_id"] = Json::Int64(request->attributes()->get<AuthIdentity>("identity").user_id);
        reply(response(k200OK, body));
    }, {Get, AuthFilter::classTypeName()});

    auto workers = std::make_shared<DatabaseWorkers>();
    register_membership(workers);
    register_folders(workers);
    register_uploads(workers);
    if (remote_storage()) {
        if (metadata::config().port) {
            // 信号回调仅通知主循环。撤就绪后停止新下载，唤醒在途加载，
            // 留出元数据截止时间和清理余量，异常退出仍由数据库 TTL 兜底。
            auto shutdown=[workers,draining] {
                app().getLoop()->queueInLoop([workers,draining] {
                    if (draining->exchange(true)) return;
                    workers->flights.drain();
                    app().getLoop()->runAfter(2.25,[]{ app().quit(); });
                });
            };
            app().setTermSignalHandler(shutdown).setIntSignalHandler(shutdown);
        }
        app().registerHandler("/api/v1/tenants/{1}/files/{2}/content",
            [workers,draining](const HttpRequestPtr& req, Reply&& reply, std::string tenant, std::string file) {
                if (*draining) return reply(failure(k503ServiceUnavailable,"draining"));
                auto tid=parse_id(tenant), fid=parse_id(file);
                if (!tid || !fid) return reply(failure(k400BadRequest,"invalid_id"));
                auto actor=req->attributes()->get<AuthIdentity>("identity").user_id;
                auto connection=req->getConnectionPtr();
                // 在原始 query 上拆分后再解码，避免映射容器先吞掉重复键。
                // 只有真正缺省才允许选择最新版。队列按值捕获 UUID，不借用请求缓冲区。
                std::optional<std::string> version;
                std::string_view query=req->query();
                while (!query.empty()) {
                    auto end=query.find('&');
                    auto pair=query.substr(0,end);
                    auto eq=pair.find('=');
                    if (drogon::utils::urlDecode(pair.substr(0,eq))=="version_id") {
                        if (version || eq==pair.npos) return reply(failure(k400BadRequest,"invalid_version"));
                        version=drogon::utils::urlDecode(pair.substr(eq+1));
                        if (!valid_upload_id(*version)) return reply(failure(k400BadRequest,"invalid_version"));
                    }
                    if (end==query.npos) break;
                    query.remove_prefix(end+1);
                }
                auto range=req->getHeader("range");
                submit_database(*workers,reply,[=]() -> HttpResponsePtr {
                    auto plan=resolve_download(*tid,actor,*fid,range,version);
                    if (!plan) return failure(k404NotFound,"not_found");
                    if (plan->gone) {
                        auto gone=failure(k410Gone,"version_expired");
                        gone->addHeader("Cache-Control","private, no-store");
                        return gone;
                    }
                    if (!plan->selection.bytes.length) {
                        const bool outside=plan->selection.kind==download::Kind::Unsatisfiable;
                        auto empty=HttpResponse::newHttpResponse(
                            outside ? k416RequestedRangeNotSatisfiable : k200OK,CT_APPLICATION_OCTET_STREAM);
                        empty->addHeader("Accept-Ranges","bytes");
                        if (outside) empty->addHeader("Content-Range","bytes */"+std::to_string(plan->size));
                        empty->addHeader("Cache-Control","private, no-store");
                        empty->addHeader("X-Version-Id",plan->version);
                        return empty;
                    }
                    if (!download::slots.try_acquire()) {
                        release_read(*tid,plan->version,plan->lease.id);
                        return failure(k503ServiceUnavailable,"busy");
                    }
                    auto transfer=std::make_shared<download::Stream>();
                    transfer->plan=std::move(*plan);
                    transfer->tenant=*tid;
                    transfer->connection=connection;
                    transfer->reply=reply;
                    // 与普通 SQL 共享工作线程，独立计入租约预算。续租任务不能阻塞 EventLoop 或借用请求栈。
                    transfer->dispatch=[weak=std::weak_ptr(workers)](std::function<void()> job) {
                        auto pool=weak.lock();
                        if (!pool || !pool->lease_capacity.try_acquire()) return false;
                        pool->queue.runTaskInQueue([capacity=&pool->lease_capacity,job=std::move(job)] {
                            job();
                            capacity->release();
                        });
                        return true;
                    };
                    if (auto conn=connection.lock())
                        conn->getLoop()->queueInLoop([transfer,workers]{ transfer->start(workers->metadata_queue,workers->flights); });
                    return {};
                });
            }, {Get, AuthFilter::classTypeName()});
    }
    app().registerHandler("/api/v1/tenants", [workers](const HttpRequestPtr& request, Reply&& reply) {
        if (request->contentType() != CT_APPLICATION_JSON) {
            return reply(failure(k415UnsupportedMediaType, "json_required"));
        }
        // 只允许一个字符串字段 name。严格解析拒绝重复键，限制嵌套深度以控制解析成本。
        Json::CharReaderBuilder builder;
        Json::CharReaderBuilder::strictMode(&builder.settings_);
        builder["stackLimit"] = 16;
        std::unique_ptr<Json::CharReader> reader(builder.newCharReader());
        Json::Value body;
        auto data = request->body();
        try {
            if (data.empty() || !reader->parse(data.data(), data.data() + data.size(), &body, nullptr) ||
                !body.isObject() || body.size() != 1 || !body["name"].isString()) {
                return reply(failure(k400BadRequest, "invalid_request"));
            }
        } catch (const Json::Exception&) {
            return reply(failure(k400BadRequest, "invalid_request"));
        }
        const auto user = request->attributes()->get<AuthIdentity>("identity").user_id;
        auto name = body["name"].asString();
        submit_database(*workers, std::move(reply), [user, name = std::move(name)]() mutable {
            return create_response(user, std::move(name));
        });
    }, {Post, AuthFilter::classTypeName()});
}

std::string setting(const char* key, const char* fallback) {
    const auto value = std::getenv(key);
    return value ? value : fallback;
}
}  // namespace

int main() {
    try {
        std::ifstream input(setting("MCD_PUBLIC_KEY", ""));
        if (!input) throw std::runtime_error("missing key");
        std::string pem(std::istreambuf_iterator<char>{input}, {});
        auto verifier = std::make_shared<JwtTokenVerifier>(pem, setting("MCD_ISSUER", "mooncake-auth"),
                                                          setting("MCD_AUDIENCE", "mooncake-disk"));
        const auto port = setting("MCD_PORT", "8080");
        const auto number = std::stoi(port);
        if (number < 1 || number > 65535 || std::to_string(number) != port) {
            throw std::invalid_argument("port");
        }
        metadata::config();
        start_storage();
        register_routes(std::move(verifier));
        std::jthread verifier_worker;
        // Stage 3.2 的启动恢复会重新排队所有 verifying 行。B2 只允许指定实例
        // 执行恢复和消费。其他 API 仍能提交 pending，独立的校验线程从主库领取。
        // 兼容单机默认值，非法配置拒绝启动，不能静默开启第二个消费者。
        const auto verifier_role = setting("MCD_VERIFIER", "1");
        if (verifier_role != "0" && verifier_role != "1")
            throw std::invalid_argument("MCD_VERIFIER");
        if (verifier_role == "1" && (remote_storage() || !setting("MCD_UPLOAD_DIR", "").empty()))
            verifier_worker = std::jthread(verify_uploads);
        drogon::app().setThreadNum(2).setClientMaxBodySize(max_part_bytes).setFileTypes({})
                     .addListener("127.0.0.1", number).run();
    } catch (const std::exception&) {
        std::cerr << "MoonCakeDisk startup failed. Check MCD_PUBLIC_KEY, issuer, audience, port and MCD_VERIFIER.\n";
        return 1;
    }
}
