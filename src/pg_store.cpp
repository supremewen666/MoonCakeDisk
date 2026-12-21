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
class PgFolderWork final : public PgWork, public FolderWork {
    const FolderTarget target_;
    const std::string tenant_, actor_;
    bool admin_ = false;
public:
    explicit PgFolderWork(FolderTarget target)
        : target_(target), tenant_(std::to_string(target.tenant)), actor_(std::to_string(target.actor)) {}

    void commit() override { PgWork::commit(); }

    std::optional<Folder> locate(bool for_update) override {
        if (!lock_tenant(target_.tenant)) return std::nullopt;
        const auto role = find_role(target_.tenant, target_.actor);
        if (role != "admin" && role != "member") return std::nullopt;
        admin_ = role == "admin";

        // root 是路由别名。普通读取无需独占锁；创建和删除都先锁住 URL 对应的行。
        Result row(nullptr, PQclear);
        if (target_.id) {
            row = execute(for_update
                ? "SELECT id FROM folders WHERE tenant_id=$1 AND id=$2 FOR UPDATE"
                : "SELECT id FROM folders WHERE tenant_id=$1 AND id=$2 FOR SHARE",
                {tenant_.c_str(), std::to_string(*target_.id).c_str()});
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
        auto row = execute("SELECT 1 FROM folders WHERE tenant_id=$1 AND parent_id=$2 LIMIT 1",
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
