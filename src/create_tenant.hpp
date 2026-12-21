#pragma once

#include <cstdint>
#include <expected>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>

struct Tenant {
    std::int64_t tenant_id;
    std::string name;
};

enum class CreateTenantError { EmptyName, NameTooLong, InvalidNameCharacter };
using CreateTenantResult = std::expected<Tenant, CreateTenantError>;

struct StorageFailure : std::runtime_error { using runtime_error::runtime_error; };
// 提交时失联可能已经写入成功。调用方必须保留这个状态，不能自动再次创建。
struct CommitUnknown : StorageFailure { using StorageFailure::StorageFailure; };

struct TenantRepository {
    virtual ~TenantRepository() = default;
    virtual void insert_root(std::int64_t tenant_id) = 0;
    virtual std::int64_t insert_tenant(const std::string& name) = 0;
};

struct MemberRepository {
    virtual ~MemberRepository() = default;
    virtual void insert_admin(std::int64_t tenant_id, std::int64_t user_id) = 0;
};

// 工作单元拥有事务控制权。仓储引用只在工作单元存活期间有效，不能交给异步任务。
// 禁用复制，避免两个控制对象分别尝试结束同一事务。
class UnitOfWork {
public:
    UnitOfWork() = default;
    UnitOfWork(const UnitOfWork&) = delete;
    UnitOfWork& operator=(const UnitOfWork&) = delete;
    virtual ~UnitOfWork() = default;
    virtual TenantRepository& tenants() = 0;
    virtual MemberRepository& members() = 0;
    virtual void commit() = 0;
};

struct TransactionFactory {
    virtual ~TransactionFactory() = default;
    virtual std::unique_ptr<UnitOfWork> begin() = 0;
};

[[nodiscard]] CreateTenantResult create_tenant(TransactionFactory& database,
                                               std::int64_t creator, std::string name);
