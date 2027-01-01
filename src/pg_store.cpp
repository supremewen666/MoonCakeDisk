#include <poll.h>
#include "object_store.hpp"
#include "redis.hpp"
#include <trantor/utils/Logger.h>
#include <limits>
#include "publish.hpp"
#include "verification.hpp"
#include "pg_store.hpp"
#include "folder_sql.hpp"

#include <libpq-fe.h>
#include <array>
#include <chrono>
#include <mutex>
#include <semaphore>
#include <cstdlib>
#include <initializer_list>

namespace {
using Connection = std::unique_ptr<PGconn, decltype(&PQfinish)>;
using Result = std::unique_ptr<PGresult, decltype(&PQclear)>;

Connection connect_database() {
    if (!std::getenv("PGDATABASE") || !std::getenv("PGHOST")) {
        throw StorageFailure("database not configured");
    }
    Connection db(PQconnectdb("connect_timeout=3 client_encoding=UTF8 application_name=mooncakedisk"),
                  PQfinish);
    if (!db || PQstatus(db.get()) != CONNECTION_OK) throw StorageFailure("connect");
    return db;
}

// 每个进程最多两条连接。名额包括建连中的会话，避免冷启动并发超出预算。
// mutex 只保护空闲槽位，不跨越网络 I/O。一次借用覆盖整个事务。
struct ConnectionPool {
    static constexpr int limit = 2;
    std::counting_semaphore<limit> slots{limit};
    std::mutex mutex;
    std::array<Connection, limit> idle{Connection(nullptr, PQfinish), Connection(nullptr, PQfinish)};
};
ConnectionPool pool;

class Lease {
    Connection connection_{nullptr, PQfinish};
public:
    Lease() {
        if (!pool.slots.try_acquire_for(std::chrono::milliseconds(200))) {
            throw StorageFailure("pool busy");
        }
        try {
            {
                std::lock_guard guard(pool.mutex);
                for (auto& slot : pool.idle) {
                    if (slot) { connection_ = std::move(slot); break; }
                }
            }
            if (!connection_) connection_ = connect_database();
        } catch (...) {
            pool.slots.release();
            throw;
        }
    }
    PGconn* get() const { return connection_.get(); }
    ~Lease() noexcept {
        // 只复用健康、没有未完成事务的会话。失联或回滚失败时丢弃。
        if (PQstatus(get()) == CONNECTION_OK && PQtransactionStatus(get()) == PQTRANS_IDLE) {
            std::lock_guard guard(pool.mutex);
            for (auto& slot : pool.idle) {
                if (!slot) { slot = std::move(connection_); break; }
            }
        }
        connection_.reset();
        pool.slots.release();
    }
};

class PgWork : public UnitOfWork, public MembershipWork,
                     private TenantRepository, private MemberRepository {
    Lease db_;
    bool active_ = false;

protected:
    // 只有可合并的切片查询走此路径。等待时周期性检查全体等待者，
    // 最后一个退出才撤销 SQL。必须消费到最后一个结果再归还连接，
    // 失败路径由工作单元析构回滚，statement_timeout 是取消消息丢失的兜底。
    Result cancellable_parts(std::initializer_list<const char*> params,const std::function<bool()>& active) {
        auto db=db_.get();
        if (!active() || !PQsendQueryParams(db,folder_sql::download_parts,params.size(),nullptr,
                                            params.begin(),nullptr,nullptr,0))
            throw StorageFailure("slice send");
        while (PQisBusy(db)) {
            if (!active()) {
                std::unique_ptr<PGcancel,decltype(&PQfreeCancel)> cancel(PQgetCancel(db),PQfreeCancel);
                char error[256]{};
                if (cancel) PQcancel(cancel.get(),error,sizeof error);
                break;
            }
            pollfd fd{PQsocket(db),POLLIN,0};
            auto n=poll(&fd,1,10);
            if (n<0 && errno==EINTR) continue;
            if (n<0 || (n && !PQconsumeInput(db))) throw StorageFailure("slice receive");
        }
        Result result(PQgetResult(db),PQclear);
        while (auto more=PQgetResult(db)) PQclear(more);
        if (!result || PQresultStatus(result.get())!=PGRES_TUPLES_OK || !active())
            throw StorageFailure("slice cancelled or failed");
        return result;
    }

    Result execute(const char* sql, std::initializer_list<const char*> args = {}) {
        // 参数和 SQL 文本分离。同步调用结束前，args 中的字符串由调用者持有。
        Result result(PQexecParams(db_.get(), sql, static_cast<int>(args.size()), nullptr,
                                   args.begin(), nullptr, nullptr, 0), PQclear);
        const auto status = PQresultStatus(result.get());
        if (status != PGRES_COMMAND_OK && status != PGRES_TUPLES_OK) {
            throw StorageFailure("statement");
        }
        return result;
    }

    std::int64_t insert_tenant(const std::string& name) override {
        auto result = execute("INSERT INTO tenants(name) VALUES ($1) RETURNING tenant_id",
                              {name.c_str()});
        if (PQntuples(result.get()) != 1) throw StorageFailure("tenant insert");
        return std::stoll(PQgetvalue(result.get(), 0, 0));
    }

    void insert_root(std::int64_t id) override {
        auto result = execute("INSERT INTO folders(tenant_id,name) VALUES($1,'/')", {std::to_string(id).c_str()});
        if (std::string_view(PQcmdTuples(result.get())) != "1") throw StorageFailure("root insert");
    }

    void insert_admin(std::int64_t tenant_id, std::int64_t user_id) override {
        const auto tenant = std::to_string(tenant_id);
        const auto user = std::to_string(user_id);
        auto result = execute("INSERT INTO tenant_members(tenant_id,user_id,role,joined_at) "
                              "VALUES ($1,$2,'admin',CURRENT_TIMESTAMP)", {tenant.c_str(), user.c_str()});
        // 触发器可能跳过插入。即使 SQL 没有报错，也要确认首位管理员确实写入了一行。
        if (std::string_view(PQcmdTuples(result.get())) != "1") throw StorageFailure("admin insert");
    }

public:
    PgWork() {
        execute("BEGIN ISOLATION LEVEL READ COMMITTED");
        execute("SET LOCAL statement_timeout = '3s'");
        active_ = true;
    }

    // 同步装饰器借用当前工作单元。调用者先检查租户、成员，业务回调负责资源级授权。
    // 空键仅为旧客户端保留。传入键时，先争用唯一索引，再在同一事务内执行业务。
    template<class Operation>
    Snapshot once(const std::string& tenant, const std::string& actor, const char* name,
                  const std::string& key, const Json::Value& params, Operation&& operation) {
        if (key.empty()) {
            auto result = operation(nullptr);
            if (result.status < 300) commit();
            return result;
        }
        const auto encoded = Json::writeString(Json::StreamWriterBuilder{}, params);
        const std::initializer_list<const char*> scope{tenant.c_str(),actor.c_str(),name,key.c_str()};
        // 冲突后旧行可能刚被定时器删除。重新尝试占位，不能在没拿到资格时执行写操作。
        for (int attempt=0; attempt<3; ++attempt) {
            auto inserted = execute(R"SQL(
                INSERT INTO idempotency_records(tenant_id,user_id,operation,idempotency_key,request_params)
                VALUES($1,$2,$3,$4,$5)
                ON CONFLICT (tenant_id,user_id,operation,idempotency_key) DO NOTHING RETURNING tenant_id
            )SQL", {tenant.c_str(),actor.c_str(),name,key.c_str(),encoded.c_str()});
            if (!PQntuples(inserted.get())) {
                // READ COMMITTED 的新语句才能看见刚刚提交的赢家。
                auto row = execute(R"SQL(
                    SELECT expires_at<=clock_timestamp(),request_params=$5::jsonb,response_status,response_body
                    FROM idempotency_records WHERE tenant_id=$1 AND user_id=$2 AND operation=$3
                      AND idempotency_key=$4 FOR UPDATE
                )SQL", {tenant.c_str(),actor.c_str(),name,key.c_str(),encoded.c_str()});
                if (!PQntuples(row.get())) continue;
                if (*PQgetvalue(row.get(),0,0)=='t') {
                    execute("DELETE FROM idempotency_records WHERE tenant_id=$1 AND user_id=$2 "
                            "AND operation=$3 AND idempotency_key=$4", scope);
                    continue;
                }
                if (*PQgetvalue(row.get(),0,1)!='t') return api_error(409,"idempotency_conflict");
                if (PQgetisnull(row.get(),0,2)) throw StorageFailure("unfinished record");
                Snapshot saved{std::stoi(PQgetvalue(row.get(),0,2)),{}};
                const auto* body = PQgetvalue(row.get(),0,3);
                std::unique_ptr<Json::CharReader> reader(Json::CharReaderBuilder{}.newCharReader());
                if (!reader->parse(body,body+PQgetlength(row.get(),0,3),&saved.body,nullptr))
                    throw StorageFailure("invalid snapshot");
                // 命中缓存仍须检查目标当前权限。只读返回时工作单元自动释放锁。
                return operation(&saved);
            }
            execute("SAVEPOINT business");
            auto result = operation(nullptr);
            if (result.status >= 300) {
                if (!result.remember_failure) return result;
                execute("ROLLBACK TO SAVEPOINT business");
            }
            auto saved = execute(R"SQL(
                UPDATE idempotency_records SET response_status=$5,response_body=$6
                WHERE tenant_id=$1 AND user_id=$2 AND operation=$3 AND idempotency_key=$4
                RETURNING tenant_id
            )SQL", {tenant.c_str(),actor.c_str(),name,key.c_str(),std::to_string(result.status).c_str(),
                     Json::writeString(Json::StreamWriterBuilder{},result.body).c_str()});
            if (PQntuples(saved.get())!=1) throw StorageFailure("snapshot update");
            commit();
            return result;
        }
        throw StorageFailure("idempotency contention");
    }

    bool lock_tenant(std::int64_t id) override {
        // 添加不同成员可以同时持有 SHARE。解散、降级等使用 UPDATE，必须等待本事务结束。
        auto row = execute("SELECT 1 FROM tenants WHERE tenant_id=$1 AND status='active' FOR SHARE",
                           {std::to_string(id).c_str()});
        return PQntuples(row.get()) == 1;
    }

    std::optional<std::string> find_role(std::int64_t id, std::int64_t actor) override {
        // 统一顺序：企业在前，操作者成员行在后。持有到提交，阻止授权在使用前被撤销。
        auto row = execute("SELECT role FROM tenant_members WHERE tenant_id=$1 AND user_id=$2 FOR SHARE",
                           {std::to_string(id).c_str(), std::to_string(actor).c_str()});
        if (!PQntuples(row.get())) return std::nullopt;
        return PQgetvalue(row.get(), 0, 0);
    }

    bool try_insert(const AddedMember& member) override {
        // 沿用第 1.3 关的联合唯一约束，冲突时保留第一次加入的时间和角色。
        auto row = execute("INSERT INTO tenant_members(tenant_id,user_id,role,joined_at) "
                           "VALUES ($1,$2,$3,CURRENT_TIMESTAMP) "
                           "ON CONFLICT (tenant_id,user_id) DO NOTHING RETURNING user_id",
                           {std::to_string(member.tenant_id).c_str(), std::to_string(member.user_id).c_str(),
                            member.role.c_str()});
        return PQntuples(row.get()) == 1;
    }

    DissolveResult dissolve(std::int64_t id, std::int64_t actor) {
        const auto tenant = std::to_string(id);
        auto row = execute("SELECT 1 FROM tenants WHERE tenant_id=$1 AND status='active' FOR UPDATE",
                           {tenant.c_str()});
        if (!PQntuples(row.get())) return DissolveResult::Missing;
        if (find_role(id, actor) != "admin") return DissolveResult::Forbidden;
        // 仅提交解散意图。不能在前台请求中删除整家企业的历史数据。
        execute("UPDATE tenants SET status='deleting', deletion_requested_at=clock_timestamp() "
                "WHERE tenant_id=$1", {tenant.c_str()});
        commit();
        return DissolveResult::Accepted;
    }

    // 调用方必须先锁住配额行，再删除相应预留。计数变更失败时事务会恢复被删的记录。
    void release_bytes(const std::string& tenant, const char* bytes) {
        auto row = execute("UPDATE tenant_quotas SET reserved_bytes=reserved_bytes-$2,"
                           "updated_at=clock_timestamp() WHERE tenant_id=$1 RETURNING tenant_id",
                           {tenant.c_str(),bytes});
        if (PQntuples(row.get())!=1) throw StorageFailure("release quota");
    }

    void reclaim_expired(const std::string& tenant, const std::string& upload, const std::string& number) {
        auto old = execute("DELETE FROM quota_reservations WHERE tenant_id=$1 AND upload_id=$2 "
                           "AND part_number=$3 AND expires_at<=clock_timestamp() RETURNING reserved_bytes",
                           {tenant.c_str(),upload.c_str(),number.c_str()});
        if (PQntuples(old.get())) release_bytes(tenant,PQgetvalue(old.get(),0,0));
    }

    void clean_batch() {
        // 多个实例可跳过别的清理器占用的行。每批独立提交，崩溃最多重做一批。
        auto job = execute("SELECT tenant_id FROM tenants WHERE status='deleting' "
                           "ORDER BY deletion_requested_at,tenant_id LIMIT 1 FOR UPDATE SKIP LOCKED");
        if (!PQntuples(job.get())) return;
        const char* id = PQgetvalue(job.get(), 0, 0);
        execute("DELETE FROM tenant_members WHERE tenant_id=$1 AND user_id IN "
                "(SELECT user_id FROM tenant_members WHERE tenant_id=$1 ORDER BY user_id LIMIT 100)",
                {id});
        // 企业已不可访问。分批删 ACL，再从叶子向根删除，任意一次提交后都没有孤儿目录。
        execute("DELETE FROM folder_acl WHERE tenant_id=$1 AND (folder_id,user_id) IN "
                "(SELECT folder_id,user_id FROM folder_acl WHERE tenant_id=$1 LIMIT 100)", {id});
        execute("DELETE FROM folders WHERE tenant_id=$1 AND id IN "
                "(SELECT f.id FROM folders f WHERE f.tenant_id=$1 "
                "AND NOT EXISTS(SELECT FROM folder_acl WHERE tenant_id=$1) "
                "AND NOT EXISTS(SELECT FROM folders c WHERE c.tenant_id=$1 AND c.parent_id=f.id) LIMIT 100)", {id});
        execute("UPDATE tenants SET status='deleted',deleted_at=clock_timestamp() "
                "WHERE tenant_id=$1 AND NOT EXISTS(SELECT FROM tenant_members WHERE tenant_id=$1) "
                "AND NOT EXISTS(SELECT FROM folders WHERE tenant_id=$1) "
                "AND NOT EXISTS(SELECT FROM folder_acl WHERE tenant_id=$1)", {id});
        commit();
    }

    TenantRepository& tenants() override { return *this; }
    MemberRepository& members() override { return *this; }

    void commit() override {
        Result result(PQexec(db_.get(), "COMMIT"), PQclear);
        active_ = false;  // 已发送提交。未确认时关闭连接，不能擅自重试。
        if (!result || PQstatus(db_.get()) != CONNECTION_OK) throw CommitUnknown("commit");
        if (PQresultStatus(result.get()) != PGRES_COMMAND_OK ||
            std::string_view(PQcmdStatus(result.get())) != "COMMIT") {
            throw StorageFailure("commit rejected");
        }
    }

    // 异常退出时先尽力回滚，再由连接的删除器关闭会话。析构期间不向外抛异常。
    ~PgWork() noexcept override {
        if (active_) PQclear(PQexec(db_.get(), "ROLLBACK"));
    }
};

// 一个请求只使用一条连接。ID 来自已校验的 URL 和认证上下文，全部通过参数绑定。
class PgFolderWork : public PgWork, public FolderWork {
protected:
    const FolderTarget target_;
    const std::string tenant_, actor_;
    bool admin_ = false;
public:
    explicit PgFolderWork(FolderTarget target)
        : target_(target), tenant_(std::to_string(target.tenant)), actor_(std::to_string(target.actor)) {}

    void commit() override { PgWork::commit(); }

    std::optional<Folder> locate(bool for_update) override {
        return locate_at(target_.id, for_update);
    }

    bool lock_actor() {
        if (!lock_tenant(target_.tenant)) return false;
        const auto role = find_role(target_.tenant, target_.actor);
        if (role != "admin" && role != "member") return false;
        admin_ = role == "admin";
        return true;
    }

    std::optional<Folder> locate_at(std::optional<std::int64_t> id, bool for_update) {
        if (!lock_actor()) return std::nullopt;
        return lock_folder(id, for_update);
    }

    std::optional<Folder> lock_folder(std::optional<std::int64_t> id, bool for_update) {

        // root 是路由别名。普通读取无需独占锁；创建和删除都先锁住 URL 对应的行。
        Result row(nullptr, PQclear);
        if (id) {
            row = execute(for_update
                ? "SELECT id FROM folders WHERE tenant_id=$1 AND id=$2 FOR UPDATE"
                : "SELECT id FROM folders WHERE tenant_id=$1 AND id=$2 FOR SHARE",
                {tenant_.c_str(), std::to_string(*id).c_str()});
        } else {
            row = execute(for_update
                ? "SELECT id FROM folders WHERE tenant_id=$1 AND parent_id IS NULL FOR UPDATE"
                : "SELECT id FROM folders WHERE tenant_id=$1 AND parent_id IS NULL FOR SHARE",
                {tenant_.c_str()});
        }
        if (!PQntuples(row.get())) return std::nullopt;
        auto folder = execute(folder_sql::read, {actor_.c_str(), tenant_.c_str(), PQgetvalue(row.get(),0,0)});
        if (!PQntuples(folder.get())) return std::nullopt;
        return Folder{std::stoll(PQgetvalue(folder.get(),0,0)), PQgetvalue(folder.get(),0,1)};
    }

    std::optional<FolderError> check_access(std::int64_t id, bool write) override {
        auto row = execute(folder_sql::access, {actor_.c_str(), tenant_.c_str(), std::to_string(id).c_str()});
        // 管理员也不能跨企业或访问断链目录。普通成员遭遇任意一级 deny 都返回 404。
        if (PQgetvalue(row.get(),0,0)[0] != 't') return FolderError::Hidden;
        if (!admin_ && PQgetvalue(row.get(),0,1)[0] == 't') return FolderError::Hidden;
        if (!admin_ && write && PQgetvalue(row.get(),0,2)[0] == 't') return FolderError::ReadOnly;
        return std::nullopt;
    }

    bool has_children(std::int64_t id) override {
        // READ COMMITTED 下重新取得快照，才能看见持锁者刚提交的子目录。
        // 使用现有 (tenant_id,parent_id,name) 索引前缀，只需找到一行。
        auto row = execute("SELECT 1 FROM folders WHERE tenant_id=$1 AND parent_id=$2 "
                           "UNION ALL SELECT 1 FROM files WHERE tenant_id=$1 AND folder_id=$2 LIMIT 1",
                           {tenant_.c_str(), std::to_string(id).c_str()});
        return PQntuples(row.get()) != 0;
    }

    void erase_folder(std::int64_t id) override {
        // 无外键级联。企业共享锁阻止管理员同时改 ACL，删除失败时两步一起回滚。
        const auto folder = std::to_string(id);
        execute("DELETE FROM folder_acl WHERE tenant_id=$1 AND folder_id=$2",
                {tenant_.c_str(), folder.c_str()});
        auto row = execute("DELETE FROM folders WHERE tenant_id=$1 AND id=$2 AND parent_id IS NOT NULL",
                           {tenant_.c_str(), folder.c_str()});
        if (std::string_view(PQcmdTuples(row.get())) != "1") throw StorageFailure("folder delete");
    }

    std::optional<Folder> find_child(std::int64_t parent, const std::string& name) override {
        auto row = execute("SELECT id FROM folders WHERE tenant_id=$1 AND parent_id=$2 AND name=$3 FOR SHARE",
                           {tenant_.c_str(), std::to_string(parent).c_str(), name.c_str()});
        if (!PQntuples(row.get())) return std::nullopt;
        return Folder{std::stoll(PQgetvalue(row.get(),0,0)), name};
    }

    Folder insert_child(std::int64_t parent, const std::string& name) override {
        // 1.5 的 $4 从数据库序列分配；即使事务回滚，编号留空也没有问题。
        auto id = execute("SELECT nextval(pg_get_serial_sequence('folders','id'))");
        const char* next = PQgetvalue(id.get(),0,0);
        auto row = execute(folder_sql::insert, {actor_.c_str(), tenant_.c_str(),
                           std::to_string(parent).c_str(), next, name.c_str()});
        if (std::string_view(PQcmdTuples(row.get())) != "1") throw StorageFailure("folder insert");
        return {std::stoll(next), name, true};
    }

    AclResult configure(std::int64_t user, const std::string& permission) {
        // ACL 写操作独占企业行，与读取路径的共享锁互斥，防止检查后被撤权。
        auto lock = execute("SELECT 1 FROM tenants WHERE tenant_id=$1 AND status='active' FOR UPDATE",
                            {tenant_.c_str()});
        if (!PQntuples(lock.get())) return AclResult::Hidden;
        if (find_role(target_.tenant, target_.actor) != "admin") return AclResult::Forbidden;
        auto folder = locate(false);
        if (!folder || !find_role(target_.tenant, user)) return AclResult::Hidden;
        const auto id = std::to_string(folder->id);
        const auto subject = std::to_string(user);
        if (permission == "inherit") {
            execute("DELETE FROM folder_acl WHERE tenant_id=$1 AND folder_id=$2 AND user_id=$3",
                    {tenant_.c_str(), id.c_str(), subject.c_str()});
        } else {
            execute("INSERT INTO folder_acl(tenant_id,folder_id,user_id,permission) VALUES($1,$2,$3,$4) "
                    "ON CONFLICT(tenant_id,folder_id,user_id) DO UPDATE SET permission=excluded.permission",
                    {tenant_.c_str(), id.c_str(), subject.c_str(), permission.c_str()});
        }
        commit();
        return AclResult::Updated;
    }
};
// 沿用目录事务的锁顺序。会话参数不可变，先按租户和主体读取目录编号，随后锁定并复核目录。
// 目录行已消失即视作失效。新建同名目录有新 ID，不能重新激活旧会话。
class PgUploadWork final : public PgFolderWork {
    const std::string upload_;

    std::optional<UploadLayout> lookup() {
        auto row = execute("SELECT folder_id,filename,file_size_bytes,part_size_bytes FROM upload_sessions "
                           "WHERE tenant_id=$1 AND upload_id=$2 AND user_id=$3",
                           {tenant_.c_str(), upload_.c_str(), actor_.c_str()});
        if (!PQntuples(row.get())) return std::nullopt;
        return UploadLayout{std::stoll(PQgetvalue(row.get(),0,0)), PQgetvalue(row.get(),0,1),
                            std::stoll(PQgetvalue(row.get(),0,2)), std::stoll(PQgetvalue(row.get(),0,3))};
    }

    std::optional<UploadError> authorize(std::int64_t folder, bool write) {
        if (!locate_at(folder, false)) return UploadError::Hidden;
        auto denied = check_access(folder, write);
        if (!denied) return std::nullopt;
        if (*denied == FolderError::ReadOnly) return UploadError::ReadOnly;
        return UploadError::Hidden;
    }

    // 数据库时钟决定期限。只看首次插入的时间，GET 和冲突重放不会刷新空闲期。
    bool expired() {
        auto row = execute(R"SQL(
            SELECT clock_timestamp() >= LEAST(s.created_at + interval '168 hours',
                COALESCE((SELECT max(p.stored_at) FROM upload_parts p
                          WHERE p.tenant_id=s.tenant_id AND p.upload_id=s.upload_id),
                         s.created_at) + interval '24 hours')
            FROM upload_sessions s WHERE s.tenant_id=$1 AND s.upload_id=$2
        )SQL", {tenant_.c_str(), upload_.c_str()});
        return !PQntuples(row.get()) || PQgetvalue(row.get(),0,0)[0] == 't';
    }

public:
    explicit PgUploadWork(const UploadTarget& target)
        : PgFolderWork({target.tenant,target.actor,std::nullopt}), upload_(target.id) {}

    std::expected<UploadLayout, UploadError> existing(bool write) {
        auto layout = lookup();
        if (!layout) return std::unexpected(UploadError::Hidden);
        if (auto error = authorize(layout->folder, write)) return std::unexpected(*error);
        if (expired()) return std::unexpected(UploadError::Expired);
        return *layout;
    }

    // 预读只是决定先锁哪个目录。若文件在等待期间移动，必须退出当前事务，
    // 释放旧目录锁后从头定位。禁止持有文件锁去追锁新目录。
    struct Moved {};

    Snapshot publish(const std::optional<std::string>& base, const std::string& key) {
        if (!lock_actor()) return publish_response(std::unexpected(PublishFailure{PublishError::Hidden}));
        Json::Value params;
        params["upload_id"] = upload_;
        params["base_version_id"] = base ? Json::Value(*base) : Json::Value();
        return once(tenant_,actor_,"publish",key,params,[&](const Snapshot* saved) {
            auto outcome = apply_publication(base,saved);
            return outcome ? *outcome : publish_response(std::unexpected(outcome.error()));
        });
    }

    std::expected<Snapshot,PublishFailure> apply_publication(const std::optional<std::string>& base,
                                                            const Snapshot* saved_response) {
        using enum PublishError;
        auto reject = [](PublishError reason) { return std::unexpected(PublishFailure{reason}); };
        const char* requested = base ? base->c_str() : nullptr;
        // 先串行化同一上传的所有发布，避免两个不同目标同时消费同一清单。
        auto session = execute(R"SQL(
            SELECT folder_id,filename,verification_status,published_version_id,
                   base_version_id IS NOT DISTINCT FROM $4::uuid,verification_revision,file_size_bytes,quota_released_at
            FROM upload_sessions WHERE tenant_id=$1 AND upload_id=$2 AND user_id=$3 FOR UPDATE
        )SQL", {tenant_.c_str(),upload_.c_str(),actor_.c_str(),requested});
        if (!PQntuples(session.get())) return reject(Hidden);
        auto field = [&](int i) { return PQgetvalue(session.get(),0,i); };
        const bool replay = !PQgetisnull(session.get(),0,3);
        // 缓存的旧基准冲突也必须检查原目标权限，即便此会话后来已向别处发布。
        const char* anchor = saved_response && saved_response->status==409 ? requested :
                             replay ? field(3) : requested;
        std::int64_t folder = std::stoll(field(0));
        std::string file;
        std::int64_t number = 1;
        if (anchor) {
            // 已发布时从原结果定位，绝不向调用者泄露其任意传入的其他版本信息。
            auto hint = execute(R"SQL(
                SELECT f.file_id,f.folder_id,v.version_number FROM file_versions v
                JOIN files f USING(tenant_id,file_id) WHERE v.tenant_id=$1 AND v.version_id=$2
            )SQL", {tenant_.c_str(),anchor});
            if (!PQntuples(hint.get())) return reject(Hidden);
            file = PQgetvalue(hint.get(),0,0);
            folder = std::stoll(PQgetvalue(hint.get(),0,1));
            number = std::stoll(PQgetvalue(hint.get(),0,2));
        }
        if (!lock_folder(folder,false)) {
            if (anchor) throw Moved{};
            return reject(Hidden);
        }
        std::string current;
        if (anchor) {
            auto locked = execute("SELECT folder_id,current_version_id FROM files "
                                  "WHERE tenant_id=$1 AND file_id=$2 FOR UPDATE",
                                  {tenant_.c_str(),file.c_str()});
            if (!PQntuples(locked.get())) return reject(Hidden);
            if (folder != std::stoll(PQgetvalue(locked.get(),0,0))) throw Moved{};
            current = PQgetvalue(locked.get(),0,1);
        }
        if (auto denied = check_access(folder,true))
            return reject(*denied == FolderError::ReadOnly ? ReadOnly : Hidden);

        if (saved_response) return *saved_response;
        // 成功重放先于 TTL 和当前版本检查，但始终要求当前权限。
        if (replay) {
            if (*field(4) != 't') return reject(ChangedRequest);
            return publish_response(Publication{std::stoll(file),field(3),number});
        }
        if (!PQgetisnull(session.get(),0,7) || expired()) return reject(Expired);
        if (std::string_view(field(2)) != "verified") return reject(NotVerified);
        auto manifest = execute("SELECT manifest_id,gen_random_uuid() FROM upload_manifests "
                                "WHERE tenant_id=$1 AND upload_id=$2 AND verification_revision=$3",
                                {tenant_.c_str(),upload_.c_str(),field(5)});
        if (PQntuples(manifest.get()) != 1) throw StorageFailure("missing verified manifest");
        const char* version = PQgetvalue(manifest.get(),0,1);

        if (!base) {
            // 空文件行不能提前加锁。由同目录名称唯一约束仲裁首次发布。
            auto created = execute(R"SQL(
                INSERT INTO files(tenant_id,folder_id,filename,current_version_id) VALUES($1,$2,$3,$4)
                ON CONFLICT(tenant_id,folder_id,filename) DO NOTHING RETURNING file_id
            )SQL", {tenant_.c_str(),field(0),field(1),version});
            if (!PQntuples(created.get())) return reject(NameTaken);
            file = PQgetvalue(created.get(),0,0);
        } else {
            auto switched = execute("UPDATE files SET current_version_id=$3 WHERE tenant_id=$1 "
                                    "AND file_id=$2 AND current_version_id=$4 RETURNING file_id",
                                    {tenant_.c_str(),file.c_str(),version,requested});
            if (!PQntuples(switched.get())) {
                // 新语句取得持锁者刚提交的版本。这里仍持有文件锁，返回一致的冲突快照。
                auto latest = execute("SELECT version_number FROM file_versions WHERE tenant_id=$1 "
                                      "AND file_id=$2 AND version_id=$3",
                                      {tenant_.c_str(),file.c_str(),current.c_str()});
                if (current == *base || !PQntuples(latest.get())) throw StorageFailure("pointer update");
                return std::unexpected(PublishFailure{StaleBase,Publication{std::stoll(file),current,
                    std::stoll(PQgetvalue(latest.get(),0,0))}});
            }
            if (number == std::numeric_limits<std::int64_t>::max()) throw StorageFailure("version overflow");
            ++number;
        }

        // 新指针在提交前仅本事务可见。任何一步没有恰好写入一行，都让 RAII 回滚全部改动。
        auto inserted = execute(R"SQL(
            INSERT INTO file_versions(tenant_id,file_id,version_id,version_number,manifest_id,created_by)
            VALUES($1,$2,$3,$4,$5,$6) RETURNING version_id
        )SQL", {tenant_.c_str(),file.c_str(),version,std::to_string(number).c_str(),
                 PQgetvalue(manifest.get(),0,0),actor_.c_str()});
        if (PQntuples(inserted.get()) != 1) throw StorageFailure("version insert");
        auto saved = execute(R"SQL(
            UPDATE upload_sessions SET publish_status='published',base_version_id=$3,
                   published_version_id=$4,published_at=clock_timestamp()
            WHERE tenant_id=$1 AND upload_id=$2 AND publish_status='unpublished'
            RETURNING published_version_id
        )SQL", {tenant_.c_str(),upload_.c_str(),requested,version});
        if (PQntuples(saved.get()) != 1) throw StorageFailure("publish result");
        // 分片入库时已经占用容量。发布只转账，历史版本继续占用，重放不会到达此处。
        auto charged = execute(R"SQL(
            UPDATE tenant_quotas SET uploading_bytes=uploading_bytes-$2,
                   published_bytes=published_bytes+$2,updated_at=clock_timestamp()
            WHERE tenant_id=$1 AND uploading_bytes>=$2 RETURNING tenant_id
        )SQL",{tenant_.c_str(),field(6)});
        if (PQntuples(charged.get())!=1) throw StorageFailure("quota drift");
        return publish_response(Publication{std::stoll(file),version,number});
    }

    ProgressResult progress(const std::optional<UploadLayout>& create) {
        bool created = false;
        if (create) {
            if (auto error = authorize(create->folder, true)) return std::unexpected(*error);
            auto row = execute("INSERT INTO upload_sessions(tenant_id,upload_id,user_id,folder_id,"
                               "filename,file_size_bytes,part_size_bytes) VALUES($1,$2,$3,$4,$5,$6,$7) "
                               "ON CONFLICT (tenant_id,upload_id) DO NOTHING RETURNING upload_id",
                               {tenant_.c_str(), upload_.c_str(), actor_.c_str(),
                                std::to_string(create->folder).c_str(), create->filename.c_str(),
                                std::to_string(create->bytes).c_str(), std::to_string(create->part_bytes).c_str()});
            created = PQntuples(row.get()) == 1;
        }
        // 插入冲突可能等待对方提交，换一条语句获取新快照。检查所有权后才能返回冲突详情。
        // 首次创建已持有目标目录的共享锁，直接复用刚写入的布局。
        auto layout = created ? std::expected<UploadLayout, UploadError>(*create) : existing(create.has_value());
        if (!layout) return std::unexpected(layout.error());
        if (create && *layout != *create) return std::unexpected(UploadError::Conflict);

        auto result = snapshot(*layout, created);
        commit();
        return result;
    }

    // 让校验状态和缺口来自同一快照，避免 GET 混合最后一片提交前后的状态。
    UploadProgress snapshot(const UploadLayout& layout, bool created) {
        auto rows = execute(R"SQL(
            SELECT s.verification_status,s.verification_revision,s.verification_error,
                   p.part_number,p.size_bytes,s.publish_status
            FROM upload_sessions s LEFT JOIN upload_parts p USING(tenant_id,upload_id)
            WHERE s.tenant_id=$1 AND s.upload_id=$2
        )SQL", {tenant_.c_str(), upload_.c_str()});
        if (!PQntuples(rows.get())) throw StorageFailure("session disappeared");
        UploadProgress result{layout,created,0,{},
            {PQgetvalue(rows.get(),0,0),std::stoll(PQgetvalue(rows.get(),0,1)),PQgetvalue(rows.get(),0,2)},
            PQgetvalue(rows.get(),0,5)};
        std::vector<bool> received(layout.count());
        for (int i = 0; i < PQntuples(rows.get()); ++i) {
            if (PQgetisnull(rows.get(),i,3)) continue;
            received.at(std::stoi(PQgetvalue(rows.get(),i,3))) = true;
            result.received_bytes += std::stoll(PQgetvalue(rows.get(),i,4));
        }
        for (int i = 0; i < layout.count(); ++i) {
            if (!received[i]) result.missing.push_back(i);
        }
        return result;
    }

    VerificationResult request(const std::string& digest, std::optional<std::int64_t> revision) {
        auto layout = existing(true);
        if (!layout) return std::unexpected(layout.error());
        auto progress = snapshot(*layout, false);
        if (!progress.missing.empty() || progress.received_bytes != layout->bytes)
            return std::unexpected(UploadError::Incomplete);

        // 已登记分片不可替换。读到齐全后，只需对会话做条件更新，等待竞争者后由 PG 重判条件。
        auto updated = execute(R"SQL(
            UPDATE upload_sessions SET verification_status='pending',
                verification_revision=verification_revision+1,expected_sha256=decode($3,'hex'),
                verification_error=NULL,retry_count=0,next_retry_at=NULL
            WHERE tenant_id=$1 AND upload_id=$2 AND verification_revision=$4 AND
                (verification_status='not_requested' OR (verification_status='failed' AND
                   ((verification_error='digest_mismatch' AND expected_sha256<>decode($3,'hex'))
                    OR (verification_error='retry_exhausted' AND expected_sha256=decode($3,'hex')))))
            RETURNING verification_revision
        )SQL", {tenant_.c_str(),upload_.c_str(),digest.c_str(),std::to_string(revision.value_or(0)).c_str()});
        if (PQntuples(updated.get())) {
            VerificationStatus status{"pending",std::stoll(PQgetvalue(updated.get(),0,0)),{}};
            commit();
            return status;
        }
        auto replay = execute(R"SQL(
            SELECT verification_status,verification_revision FROM upload_sessions
            WHERE tenant_id=$1 AND upload_id=$2 AND expected_sha256=decode($3,'hex')
              AND verification_status IN ('pending','verifying','verified')
        )SQL", {tenant_.c_str(),upload_.c_str(),digest.c_str()});
        if (!PQntuples(replay.get())) return std::unexpected(UploadError::Conflict);
        auto current = std::stoll(PQgetvalue(replay.get(),0,1));
        if (revision && *revision != current) return std::unexpected(UploadError::Conflict);
        return VerificationStatus{PQgetvalue(replay.get(),0,0),current,{}};
    }

    void finish(const VerificationJob& job, Verdict verdict) {
        auto access = existing(true);
        const char* error = nullptr;
        if (!access) error = access.error() == UploadError::Expired ? "expired" : "access_revoked";
        else if (verdict == Verdict::Mismatch) error = "digest_mismatch";
        else if (verdict == Verdict::Corrupt) error = "part_corrupt";
        else if (verdict == Verdict::Retry) error = "transient";

        // 成功和失败共用轮次围栏。若写清单失败，verified 也随事务回滚。
        auto changed = execute(R"SQL(
            UPDATE upload_sessions SET
              verification_status=CASE WHEN $4::text IS NULL THEN 'verified'
                 WHEN $4='transient' AND retry_count<2 THEN 'pending' ELSE 'failed' END,
              verified_at=CASE WHEN $4 IS NULL THEN clock_timestamp() END,
              verification_error=CASE WHEN $4='transient' THEN
                 CASE WHEN retry_count>=2 THEN 'retry_exhausted' END ELSE $4 END,
              next_retry_at=CASE WHEN $4='transient' AND retry_count<2 THEN
                 clock_timestamp()+(retry_count+1)*interval '1 second' END,
              retry_count=retry_count+CASE WHEN $4='transient' AND retry_count<2 THEN 1 ELSE 0 END
            WHERE tenant_id=$1 AND upload_id=$2 AND verification_revision=$3
              AND verification_status='verifying' RETURNING upload_id
        )SQL", {tenant_.c_str(),upload_.c_str(),std::to_string(job.revision).c_str(),error});
        if (!PQntuples(changed.get())) return;
        if (!error) {
            auto manifest = execute(R"SQL(
                INSERT INTO upload_manifests(tenant_id,upload_id,verification_revision,file_size_bytes,sha256,parts)
                SELECT s.tenant_id,s.upload_id,s.verification_revision,s.file_size_bytes,s.expected_sha256,
                       COALESCE((SELECT jsonb_agg(jsonb_build_object('object_id',p.object_id,
                          'size_bytes',p.size_bytes,'sha256',encode(p.sha256,'hex')) ORDER BY p.part_number)
                          FROM upload_parts p WHERE p.tenant_id=s.tenant_id AND p.upload_id=s.upload_id),'[]'::jsonb)
                FROM upload_sessions s WHERE s.tenant_id=$1 AND s.upload_id=$2 RETURNING manifest_id
            )SQL", {tenant_.c_str(),upload_.c_str()});
            if (PQntuples(manifest.get()) != 1) throw StorageFailure("manifest insert");
        }
        commit();
    }

    // 会话共享锁只覆盖短事务，避免过期回收与登记交错。磁盘 I/O 由调用者在两段事务间完成。
    std::optional<UploadError> protect_part() {
        if (!lock_actor()) return UploadError::Hidden;
        auto row = execute("SELECT folder_id,quota_released_at FROM upload_sessions "
                           "WHERE tenant_id=$1 AND upload_id=$2 AND user_id=$3 FOR SHARE",
                           {tenant_.c_str(),upload_.c_str(),actor_.c_str()});
        if (!PQntuples(row.get())) return UploadError::Hidden;
        auto folder = std::stoll(PQgetvalue(row.get(),0,0));
        if (!lock_folder(folder,false)) return UploadError::Hidden;
        if (auto denied=check_access(folder,true))
            return *denied==FolderError::ReadOnly ? UploadError::ReadOnly : UploadError::Hidden;
        if (!PQgetisnull(row.get(),0,1) || expired()) return UploadError::Expired;
        return {};
    }

    void lock_capacity() {
        auto row = execute("SELECT tenant_id FROM tenant_quotas WHERE tenant_id=$1 FOR UPDATE",
                           {tenant_.c_str()});
        if (!PQntuples(row.get())) throw StorageFailure("missing tenant quota");
    }

    // 返回空字符串表示已经登记相同内容，调用者应直接返回 200，即使租户空间已满。
    Reservation reserve(const std::string& number, const std::string& size, const std::string& digest) {
        if (auto error=protect_part()) return std::unexpected(*error);
        auto duplicate = [&]() -> std::optional<Reservation> {
            auto part = execute("SELECT size_bytes=$4 AND sha256=decode($5,'hex') FROM upload_parts "
                                "WHERE tenant_id=$1 AND upload_id=$2 AND part_number=$3",
                                {tenant_.c_str(),upload_.c_str(),number.c_str(),size.c_str(),digest.c_str()});
            if (!PQntuples(part.get())) return {};
            if (*PQgetvalue(part.get(),0,0)=='t') return Reservation{std::string{}};
            return Reservation{std::unexpected(UploadError::Conflict)};
        };
        // 普通快照只排除明显超额的新片。已经登记或正在预留的同片必须走重放与回收路径。
        auto full = execute(R"SQL(
            SELECT 1 FROM tenant_quotas q WHERE tenant_id=$1
            AND quota_limit_bytes-published_bytes-uploading_bytes-reserved_bytes < $4
            AND NOT EXISTS(SELECT FROM upload_parts WHERE tenant_id=$1 AND upload_id=$2 AND part_number=$3)
            AND NOT EXISTS(SELECT FROM quota_reservations WHERE tenant_id=$1 AND upload_id=$2 AND part_number=$3)
        )SQL",{tenant_.c_str(),upload_.c_str(),number.c_str(),size.c_str()});
        if (PQntuples(full.get())) return std::unexpected(UploadError::Full);
        if (auto result=duplicate()) return *result;

        // 先锁配额，等待期间其他上传可能已经完成。新快照再查一次，避免重传重复扣费。
        lock_capacity();
        if (auto result=duplicate()) return *result;
        reclaim_expired(tenant_,upload_,number);
        auto token = execute(R"SQL(
            INSERT INTO quota_reservations(tenant_id,upload_id,part_number,reserved_bytes,created_at,expires_at)
            VALUES($1,$2,$3,$4,statement_timestamp(),statement_timestamp()+interval '10 seconds')
            ON CONFLICT(tenant_id,upload_id,part_number) DO NOTHING RETURNING reservation_id
        )SQL",{tenant_.c_str(),upload_.c_str(),number.c_str(),size.c_str()});
        if (!PQntuples(token.get())) return std::unexpected(UploadError::Busy);
        auto charged = execute(R"SQL(
            UPDATE tenant_quotas SET reserved_bytes=reserved_bytes+$2,updated_at=clock_timestamp()
            WHERE tenant_id=$1 AND quota_limit_bytes-published_bytes-uploading_bytes-reserved_bytes >= $2
            RETURNING tenant_id
        )SQL",{tenant_.c_str(),size.c_str()});
        if (!PQntuples(charged.get())) return std::unexpected(UploadError::Full);
        std::string id = PQgetvalue(token.get(),0,0);
        commit();
        return id;
    }

    void cancel(const std::string& token) {
        lock_capacity();
        auto removed = execute("DELETE FROM quota_reservations WHERE tenant_id=$1 AND upload_id=$2 "
                               "AND reservation_id=$3 RETURNING reserved_bytes",
                               {tenant_.c_str(),upload_.c_str(),token.c_str()});
        if (!PQntuples(removed.get())) return;
        release_bytes(tenant_,PQgetvalue(removed.get(),0,0));
        commit();
    }

    PartResult record(const std::string& number, const std::string& size, const std::string& digest,
                      const std::string& object, const std::string& token) {
        if (auto error=protect_part()) return std::unexpected(*error);
        lock_capacity();
        // 按 token、逻辑片和截止时间消费一次。旧令牌既不能登记，也不能抵扣新令牌的容量。
        auto consumed = execute(R"SQL(
            DELETE FROM quota_reservations WHERE tenant_id=$1 AND upload_id=$2 AND part_number=$3
              AND reserved_bytes=$4 AND reservation_id=$5 AND expires_at>clock_timestamp()
            RETURNING reservation_id
        )SQL",{tenant_.c_str(),upload_.c_str(),number.c_str(),size.c_str(),token.c_str()});
        if (!PQntuples(consumed.get())) return std::unexpected(UploadError::Lost);
        auto row = execute("INSERT INTO upload_parts(tenant_id,upload_id,part_number,size_bytes,sha256,object_id) "
                           "VALUES($1,$2,$3,$4,decode($5,'hex'),$6) RETURNING object_id",
                           {tenant_.c_str(),upload_.c_str(),number.c_str(),size.c_str(),digest.c_str(),object.c_str()});
        if (PQntuples(row.get())!=1) throw StorageFailure("register part");
        auto moved = execute("UPDATE tenant_quotas SET reserved_bytes=reserved_bytes-$2,"
                             "uploading_bytes=uploading_bytes+$2,updated_at=clock_timestamp() "
                             "WHERE tenant_id=$1 RETURNING tenant_id",{tenant_.c_str(),size.c_str()});
        if (PQntuples(moved.get())!=1) throw StorageFailure("confirm quota");
        StoredPart result{digest,true};
        commit();
        return result;
    }

};
}  // namespace

std::unique_ptr<UnitOfWork> PgStore::begin() {
    return std::make_unique<PgWork>();
}

std::unique_ptr<MembershipWork> PgMembershipStore::begin() {
    return std::make_unique<PgWork>();
}

DissolveResult dissolve_tenant(std::int64_t tenant_id, std::int64_t actor_id) {
    return PgWork{}.dissolve(tenant_id, actor_id);
}

void clean_tenant_batch() {
    PgWork{}.clean_batch();
}

std::unique_ptr<FolderWork> begin_folder(FolderTarget target) {
    return std::make_unique<PgFolderWork>(target);
}

AclResult set_folder_acl(FolderTarget target, std::int64_t user, const std::string& permission) {
    return PgFolderWork(target).configure(user, permission);
}

ProgressResult upload_session(const UploadTarget& target, const std::optional<UploadLayout>& create) {
    return PgUploadWork(target).progress(create);
}

std::expected<UploadLayout, UploadError> writable_upload(const UploadTarget& target) {
    return PgUploadWork(target).existing(true);
}

Reservation reserve_part(const UploadTarget& target, int number, std::int64_t bytes, const std::string& digest) {
    return PgUploadWork(target).reserve(std::to_string(number),std::to_string(bytes),digest);
}

void cancel_reservation(const UploadTarget& target, const std::string& token) {
    PgUploadWork(target).cancel(token);
}

PartResult register_part(const UploadTarget& target, int number, std::int64_t bytes,
                         const std::string& digest, const std::string& object_id, const std::string& token) {
    return PgUploadWork(target).record(std::to_string(number),std::to_string(bytes),digest,object_id,token);
}

namespace {
// 每个方法只持有一个短事务。不同任务独立提交，扫描失败不会重复释放已回收的容量。
class PgQuotaMaintenance final : public PgWork {
public:
    void keys() {
        execute(R"SQL(
            DELETE FROM idempotency_records WHERE ctid IN (
                SELECT ctid FROM idempotency_records WHERE expires_at<=statement_timestamp()
                ORDER BY expires_at LIMIT 100 FOR UPDATE SKIP LOCKED)
        )SQL");
        commit();
    }

    void reservations() {
        // 先选候选租户，再锁计数器。只消费仍过期的 UUID，和业务路径同序加锁。
        auto candidate = execute("SELECT tenant_id FROM quota_reservations WHERE expires_at<=statement_timestamp() "
                                 "ORDER BY expires_at LIMIT 1");
        if (!PQntuples(candidate.get())) return;
        std::string tenant = PQgetvalue(candidate.get(),0,0);
        auto lock = execute("SELECT tenant_id FROM tenant_quotas WHERE tenant_id=$1 FOR UPDATE SKIP LOCKED",
                            {tenant.c_str()});
        if (!PQntuples(lock.get())) return;
        auto expired = execute(R"SQL(
            WITH released AS (
                DELETE FROM quota_reservations WHERE tenant_id=$1 AND reservation_id IN (
                    SELECT reservation_id FROM quota_reservations WHERE tenant_id=$1
                    AND expires_at<=statement_timestamp() ORDER BY expires_at LIMIT 100)
                RETURNING reserved_bytes)
            SELECT sum(reserved_bytes) FROM released
        )SQL",{tenant.c_str()});
        if (!PQgetisnull(expired.get(),0,0)) release_bytes(tenant,PQgetvalue(expired.get(),0,0));
        commit();
    }

    void uploads() {
        // 与分片登记共享会话行协议。锁定后用新快照复核最后进度，绝不释放正式版本。
        auto candidate = execute(R"SQL(
            SELECT tenant_id,upload_id FROM upload_sessions s
            WHERE publish_status='unpublished' AND quota_released_at IS NULL
            AND created_at<=statement_timestamp()-interval '24 hours'
            AND (created_at<=statement_timestamp()-interval '168 hours' OR NOT EXISTS(
                SELECT FROM upload_parts p WHERE p.tenant_id=s.tenant_id AND p.upload_id=s.upload_id
                AND p.stored_at>statement_timestamp()-interval '24 hours'))
            ORDER BY created_at LIMIT 1 FOR UPDATE SKIP LOCKED
        )SQL");
        if (!PQntuples(candidate.get())) return;
        auto tenant = PQgetvalue(candidate.get(),0,0);
        auto upload = PQgetvalue(candidate.get(),0,1);
        auto released = execute(R"SQL(
            UPDATE upload_sessions s SET quota_released_at=clock_timestamp()
            WHERE tenant_id=$1 AND upload_id=$2 AND publish_status='unpublished' AND quota_released_at IS NULL
            AND (created_at<=statement_timestamp()-interval '168 hours' OR NOT EXISTS(
                SELECT FROM upload_parts p WHERE p.tenant_id=s.tenant_id AND p.upload_id=s.upload_id
                AND p.stored_at>statement_timestamp()-interval '24 hours'))
            RETURNING (SELECT coalesce(sum(size_bytes),0) FROM upload_parts WHERE tenant_id=$1 AND upload_id=$2)
        )SQL",{tenant,upload});
        if (!PQntuples(released.get())) return;
        auto updated = execute("UPDATE tenant_quotas SET uploading_bytes=uploading_bytes-$2,"
                               "updated_at=clock_timestamp() WHERE tenant_id=$1 RETURNING tenant_id",
                               {tenant,PQgetvalue(released.get(),0,0)});
        if (!PQntuples(updated.get())) throw StorageFailure("expired upload quota");
        commit();
    }

    void audit() {
        // 一个 SELECT 的快照覆盖明细和聚合值，避免拆分查询造成误报。仅告警，不修账。
        auto drift = execute(R"SQL(
            SELECT f.tenant_id FROM quota_facts f LEFT JOIN tenant_quotas q USING(tenant_id)
            WHERE (q.published_bytes,q.uploading_bytes,q.reserved_bytes) IS DISTINCT FROM
                  (f.published_bytes,f.uploading_bytes,f.reserved_bytes) LIMIT 20
        )SQL");
        for (int i=0; i<PQntuples(drift.get()); ++i)
            LOG_ERROR << "quota_drift tenant_id=" << PQgetvalue(drift.get(),i,0);
    }
};

class PgVerificationQueue final : public PgWork {
public:
    // 仅单实例、单消费者可执行全局恢复。已成功提交的 verified 绝不会被重新排队。
    void recover() {
        execute("UPDATE upload_sessions SET verification_status='pending' WHERE verification_status='verifying'");
        commit();
    }

    std::optional<VerificationJob> claim() {
        auto row = execute(R"SQL(
            WITH ready AS (
                SELECT tenant_id,upload_id FROM upload_sessions WHERE verification_status='pending'
                  AND (next_retry_at IS NULL OR next_retry_at<=statement_timestamp())
                ORDER BY next_retry_at NULLS LAST,created_at LIMIT 1 FOR UPDATE SKIP LOCKED
            )
            UPDATE upload_sessions s SET verification_status='verifying',next_retry_at=NULL
            FROM ready r WHERE s.tenant_id=r.tenant_id AND s.upload_id=r.upload_id
            RETURNING s.tenant_id,s.user_id,s.upload_id,s.folder_id,s.filename,s.file_size_bytes,
                      s.part_size_bytes,s.verification_revision,encode(s.expected_sha256,'hex')
        )SQL");
        if (!PQntuples(row.get())) return {};
        auto field = [&](int i) { return PQgetvalue(row.get(),0,i); };
        VerificationJob job{{std::stoll(field(0)),std::stoll(field(1)),field(2)},
            {std::stoll(field(3)),field(4),std::stoll(field(5)),std::stoll(field(6))},
            std::stoll(field(7)),field(8),{}};
        auto parts = execute("SELECT part_number,size_bytes,object_id,encode(sha256,'hex') FROM upload_parts "
                             "WHERE tenant_id=$1 AND upload_id=$2 ORDER BY part_number", {field(0),field(2)});
        for (int i=0; i<PQntuples(parts.get()); ++i) {
            job.parts.push_back({std::stoi(PQgetvalue(parts.get(),i,0)),std::stoll(PQgetvalue(parts.get(),i,1)),
                                 PQgetvalue(parts.get(),i,2),PQgetvalue(parts.get(),i,3)});
        }
        commit();
        return job;
    }
};
} // namespace

VerificationResult complete_upload(const UploadTarget& target, const std::string& digest,
                                   std::optional<std::int64_t> revision) {
    return PgUploadWork(target).request(digest, revision);
}
void recover_verifications() { PgVerificationQueue{}.recover(); }
std::optional<VerificationJob> claim_verification() { return PgVerificationQueue{}.claim(); }
void finish_verification(const VerificationJob& job, Verdict verdict) {
    PgUploadWork(job.target).finish(job, verdict);
}

Snapshot publish_upload(const UploadTarget& target, const std::optional<std::string>& base, const std::string& key) {
    // 仅重试确认没有写入的目录变化。CommitUnknown 原样交给 HTTP 层返回 503。
    for (int attempt=0; attempt<3; ++attempt) {
        try {
            return PgUploadWork(target).publish(base,key);
        } catch (const PgUploadWork::Moved&) {
            continue;
        }
    }
    throw StorageFailure("unstable folder");
}

Snapshot add_member_once(const AddMemberCommand& command, const std::string& key) {
    if (command.role!="member" && command.role!="admin") return api_error(400,"invalid_role");
    PgWork tx;
    if (!tx.lock_tenant(command.tenant_id)) return api_error(404,"tenant_not_found");
    if (tx.find_role(command.tenant_id,command.actor_id)!="admin") return api_error(403,"forbidden");
    Json::Value params;
    params["user_id"] = Json::Int64(command.target_user_id);
    params["role"] = command.role;
    return tx.once(std::to_string(command.tenant_id),std::to_string(command.actor_id),
                   "add_member",key,params,[&](const Snapshot* cached) -> Snapshot {
        if (cached) return *cached;
        if (!tx.try_insert({command.tenant_id,command.target_user_id,command.role}))
            return api_error(409,"already_member");
        Json::Value body;
        body["code"] = 0;
        body["message"] = "success";
        body["data"] = params;
        body["data"]["tenant_id"] = Json::Int64(command.tenant_id);
        return {201,std::move(body)};
    });
}

void maintain_quota(bool audit) {
    PgQuotaMaintenance{}.keys();
    PgQuotaMaintenance{}.reservations();
    PgQuotaMaintenance{}.uploads();
    if (audit) PgQuotaMaintenance{}.audit();
}

// 控制面只返回自有值。先验证当前成员与目录，再用目录和租户约束重查文件，
// 单条查询固定发布指针与清单快照。全程不把连接、锁或 PGresult 交给网络回调。
namespace {
class DownloadWork final : public PgFolderWork {
public:
    using PgFolderWork::PgFolderWork;
    Descriptors parts(const ManifestSlice& layout,const std::function<bool()>& active={}) {
        auto first=std::to_string(layout.first),last=std::to_string(layout.last);
        const std::initializer_list<const char*> params{tenant_.c_str(),layout.manifest.c_str(),
                                                       first.c_str(),last.c_str()};
        auto rows=active ? cancellable_parts(params,active) : execute(folder_sql::download_parts,params);
        if (PQntuples(rows.get())!=layout.last-layout.first+1) throw StorageFailure("missing parts");
        Descriptors result;
        for (int i=0; i<PQntuples(rows.get()); ++i) {
            auto length=std::stoull(PQgetvalue(rows.get(),i,1));
            if (length!=std::min(layout.stride,layout.size-(layout.first+i)*layout.stride))
                throw StorageFailure("manifest size");
            result.push_back({PQgetvalue(rows.get(),i,0),length,PQgetvalue(rows.get(),i,2),{}});
        }
        return result;
    }
    Descriptors load(const ManifestSlice& layout, metadata::Deadline end,
                              const std::function<bool()>& active) {
        // 排队和借连接都消耗预算。SQL 仅获得剩余时间，不沿用普通事务的三秒上限。
        auto ms=std::chrono::duration_cast<std::chrono::milliseconds>(end-metadata::Clock::now()).count();
        if (ms<=0) throw StorageFailure("slice timeout");
        execute("SELECT set_config('statement_timeout',$1,true)",{std::to_string(ms).c_str()});
        auto result=parts(layout,active);
        commit();
        return result;
    }

    std::optional<std::string> authorize(const std::string& file) {
        if (!lock_actor()) return {};
        auto row = execute("SELECT folder_id FROM files WHERE tenant_id=$1 AND file_id=$2",
                           {tenant_.c_str(),file.c_str()});
        if (!PQntuples(row.get())) return {};
        auto folder = std::stoll(PQgetvalue(row.get(),0,0));
        if (!lock_folder(folder,false) || check_access(folder,false)) return {};
        return std::to_string(folder);
    }

    // 负项仅对这个文件的当前发布代次有效。目录锁之后重新确认归属，
    // 文件共享锁与发布互斥；返回的字符串在工作单元析构后依然有效。
    std::string generation(const std::string& file,const std::string& folder,const std::string& version) {
        auto row=execute("SELECT current_version_id FROM files WHERE tenant_id=$1 AND file_id=$2 "
                         "AND folder_id=$3 FOR SHARE",{tenant_.c_str(),file.c_str(),folder.c_str()});
        if (!PQntuples(row.get())) return {};
        return metadata::scoped(target_.tenant,"n:"+file+":"+version+":"+PQgetvalue(row.get(),0,0));
    }

    std::string probe(const std::string& file,const std::string& version) {
        auto folder=authorize(file);
        if (!folder) return {};
        auto key=generation(file,*folder,version);
        commit();
        return key;
    }

    std::optional<DownloadPlan> resolve(std::string file, std::string_view range,
                                        const std::optional<std::string>& version,
                                        const std::string& hit, std::string& absent) {
        auto folder=authorize(file);
        if (!folder) return {};
        std::string key;
        if (version && metadata::config().port && metadata::config().negative) {
            key=generation(file,*folder,*version);
            if (key.empty() || key==hit) return {};
        }
        // UUID 只决定读哪份内容。两条路径共用上面的当前成员和 ACL 检查，
        // 必须先通过授权再解析 Range，避免用 416 泄露受限文件的大小。
        const char* directory=folder->c_str();
        // 最新指针与替换事务互斥。等锁后再取新快照，不能拿旧指针回答最新版请求。
        if (!version) execute("SELECT 1 FROM files WHERE tenant_id=$1 AND file_id=$2 FOR SHARE",
                              {tenant_.c_str(),file.c_str()});
        auto rows = version
            ? execute(folder_sql::download_version,{tenant_.c_str(),file.c_str(),directory,version->c_str()})
            : execute(folder_sql::download_current,{tenant_.c_str(),file.c_str(),directory});
        if (version && !PQntuples(rows.get())) {
            // JOIN 零行也可能是已发布版本缺少清单，不能据此污染负缓存。
            if (!key.empty()) {
                auto present=execute("SELECT 1 FROM file_versions WHERE tenant_id=$1 AND file_id=$2 AND version_id=$3",
                                     {tenant_.c_str(),file.c_str(),version->c_str()});
                if (!PQntuples(present.get())) {
                    commit();
                    absent=key;
                }
            }
            return {};
        }
        if (PQntuples(rows.get())!=1) throw StorageFailure("invalid manifest count");
        auto field=[&](int col) { return PQgetvalue(rows.get(),0,col); };
        // 4.4-01 先锁稳定存在的生命周期行，直到租约插入提交。GC 必须取同一行排他锁。
        // 等锁之后再读主库时间。只有已授权且确属本文件的历史版本才能返回 410。
        auto lock=execute("SELECT 1 FROM version_lifetime WHERE tenant_id=$1 AND version_id=$2 FOR SHARE",
                          {tenant_.c_str(),field(0)});
        if (!PQntuples(lock.get())) throw StorageFailure("missing lifetime");
        auto live=execute("SELECT 1 FROM version_lifetime WHERE tenant_id=$1 AND version_id=$2 "
                          "AND NOT released AND (retain_until IS NULL OR retain_until>read_clock())",
                          {tenant_.c_str(),field(0)});
        if (!PQntuples(live.get())) {
            DownloadPlan expired{};
            expired.gone=true;
            return expired;
        }
        auto size=std::stoull(field(1));
        auto selected=download::select_range(range,size);
        DownloadPlan plan{field(0),size,selected,{}};
        if (!selected.bytes.length) {
            commit();
            return plan;
        }

        // 短尾片不会改变正常步长。先验证布局，再做除法。空文件在上面返回，
        // 因而 length-1 可安全使用，恰好读到边界时不会多请求下一片。
        std::uint64_t stride=std::stoull(field(4));
        if (!stride || stride>max_part_bytes || std::stoull(field(3))!=1+(size-1)/stride)
            throw StorageFailure("manifest layout");
        auto [offset,remaining]=selected.bytes;
        auto first=offset/stride, last=(offset+remaining-1)/stride;
        // 实验开关只扩大元数据覆盖范围，真实对象 GET 仍严格按请求裁剪。
        if (metadata::config().port && metadata::config().whole && (size-1)/stride<256) {
            first=0;
            last=(size-1)/stride;
        }
        plan.layout={target_.tenant,field(2),metadata::scoped(target_.tenant,"p:"+file+":"+
                     plan.version+":"+field(2)+":"+std::to_string(first)+":"+std::to_string(last)),
                     size,stride,first,last};
        // 关闭缓存或超出单项字节预算时保留原事务路径。有效小项先授租并提交，
        // 销毁 DownloadWork 归还池连接之后才允许向 Redis 发包。
        if (!metadata::config().port || last-first>=256)
            plan.crop(parts(plan.layout));
        // 空文件、416 无对象 I/O，前面直接提交。以请求发出前的单调时间覆盖数据库往返。
        plan.lease.start=std::chrono::steady_clock::now();
        auto grant=execute("INSERT INTO read_leases(tenant_id,version_id,expires_at) "
                           "VALUES($1,$2,read_clock()+lease_ms()*interval '1 ms') RETURNING lease_id,lease_ms()",
                           {tenant_.c_str(),field(0)});
        if (PQntuples(grant.get())!=1) throw StorageFailure("lease grant");
        plan.lease.id=PQgetvalue(grant.get(),0,0);
        plan.lease.ttl=std::chrono::milliseconds(std::stoi(PQgetvalue(grant.get(),0,1)));
        commit();
        return plan;
    }
};
}
Descriptors fetch_descriptors(const ManifestSlice& layout, metadata::Deadline end,
                              const std::function<bool()>& active) {
    return DownloadWork({layout.tenant,0,{}}).load(layout,end,active);
}

// 同一片可服务不同偏移。共享结果永远不写入请求自己的 slice 坐标。
void DownloadPlan::crop(const Descriptors& descriptors) {
    auto remaining=selection.bytes.length;
    auto local=selection.bytes.offset%layout.stride;
    auto skip=selection.bytes.offset/layout.stride-layout.first;
    for (const auto& part:descriptors) {
        if (skip) { --skip; continue; }
        if (!remaining) break;
        if (local>=part.size) throw StorageFailure("manifest offset");
        auto take=std::min(remaining,part.size-local);
        parts.push_back({part.object,part.size,part.digest,{local,take}});
        remaining-=take;
        local=0;
    }
    if (remaining) throw StorageFailure("manifest incomplete");
}

std::optional<DownloadPlan> resolve_download(std::int64_t tenant, std::int64_t actor,
                                             std::int64_t file, std::string_view range,
                                             const std::optional<std::string>& version) {
    using namespace std::chrono_literals;
    const auto id=std::to_string(file);
    std::string hit,absent;
    auto deadline=metadata::Clock::now()+2s;
    if (version && metadata::config().port && metadata::config().negative) {
        // 分号是临时工作单元的生命周期边界。两次 Redis 调用均不持有连接或锁。
        auto key=DownloadWork({tenant,actor,{}}).probe(id,*version);
        if (key.empty()) return {};
        auto reply=metadata::lookup(key,deadline);
        if (reply.status==metadata::Status::Hit && reply.value==digest_hex(key+"#absent")) hit=key;
    }
    auto plan=DownloadWork({tenant,actor,{}}).resolve(id,range,version,hit,absent);
    if (!absent.empty()) metadata::fill(absent,digest_hex(absent+"#absent"),deadline,true);
    return plan;
}

// 续租与准入共享版本锁。过期只阻止新流，原流必须持有仍然有效的同一个 UUID。
// 释放和续租都不允许 INSERT，迟到的任务无法复活已经关闭的流。
namespace {
struct ReadTransaction final : PgWork {
    using PgWork::execute;
};
}
Renewal renew_read(std::int64_t tenant, const std::string& version, const ReadLease& lease) {
    ReadTransaction tx;
    const auto t=std::to_string(tenant);
    auto life=tx.execute("SELECT 1 FROM version_lifetime WHERE tenant_id=$1 AND version_id=$2 "
                         "AND NOT released FOR SHARE",{t.c_str(),version.c_str()});
    if (!PQntuples(life.get())) return Renewal::Lost;
    auto row=tx.execute("SELECT 1 FROM read_leases WHERE tenant_id=$1 AND version_id=$2 AND lease_id=$3 "
                        "FOR UPDATE",{t.c_str(),version.c_str(),lease.id.c_str()});
    if (!PQntuples(row.get())) return Renewal::Lost;
    auto result=tx.execute("UPDATE read_leases SET expires_at=read_clock()+$4::int*interval '1 ms' "
                           "WHERE tenant_id=$1 AND version_id=$2 AND lease_id=$3 "
                           "AND expires_at>read_clock() RETURNING 1",
                           {t.c_str(),version.c_str(),lease.id.c_str(),std::to_string(lease.ttl.count()).c_str()});
    if (!PQntuples(result.get())) return Renewal::Lost;
    tx.commit();
    return Renewal::Extended;
}

void release_read(std::int64_t tenant, const std::string& version, const std::string& id) {
    ReadTransaction tx;
    tx.execute("DELETE FROM read_leases WHERE tenant_id=$1 AND version_id=$2 AND lease_id=$3",
               {std::to_string(tenant).c_str(),version.c_str(),id.c_str()});
    tx.commit();
}
