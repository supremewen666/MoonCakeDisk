#pragma once

#include <cstdint>
#include <expected>
#include <memory>
#include <optional>
#include <string>

// Stage 2.3c · 只实现添加成员用例。此文件提供输入输出契约和测试所需的最小端口。
// 进入用例前，Filter 已完成认证，Controller 已验证三个 ID 都是正整数。
// 只有 target_user_id 和 role 来自 JSON。禁止从 JSON 读取 actor_id 或是否为管理员。
struct AddMemberCommand {
    std::int64_t actor_id;        // JWT 中已经验证的 sub
    std::int64_t tenant_id;       // URL 中的目标企业
    std::int64_t target_user_id;  // 要加入企业的用户
    std::string role;             // 申请的初始角色，仍需用例校验
};

struct AddedMember {
    std::int64_t tenant_id;
    std::int64_t user_id;
    std::string role;
};

// 业务层只表达失败原因，HTTP 状态码及 code/message/data 由后续适配器处理。
enum class AddMemberError { InvalidRole, TenantNotFound, Forbidden, AlreadyMember };
using AddMemberResult = std::expected<AddedMember, AddMemberError>;

// 工作单元只服务一次添加。后续接入 PostgreSQL 时，下面所有方法必须共用一个事务。
// 此处用窄接口隔离 2.2 的建企业流程，便于用测试替身验证权限检查和提交时机。
struct MembershipWork {
    virtual ~MembershipWork() = default;
    // 返回 false 表示目标企业不存在。成功时持有该企业的行锁直到事务结束。
    virtual bool lock_tenant(std::int64_t tenant_id) = 0;
    // 查询操作者在目标企业中的角色。没有成员关系返回 nullopt，查库失败抛异常。
    virtual std::optional<std::string> find_role(std::int64_t tenant_id, std::int64_t user_id) = 0;
    // 沿用 1.3 的唯一约束。冲突返回 false，绝不覆盖原角色或加入时间。
    virtual bool try_insert(const AddedMember& member) = 0;
    // 只有新成员写入成功才提交。未提交时由具体工作单元析构清理。
    virtual void commit() = 0;
};

struct MembershipStore {
    virtual ~MembershipStore() = default;
    virtual std::unique_ptr<MembershipWork> begin() = 0;
};

[[nodiscard]] inline AddMemberResult add_member(MembershipStore& store, const AddMemberCommand& command) {
    // 1. 这是给目标用户申请的角色。非法输入可以直接返回，无需占用数据库连接。
    if (command.role != "member" && command.role != "admin") {
        return std::unexpected(AddMemberError::InvalidRole);
    }

    // 2. work 是独占本次工作单元的 unique_ptr。下面所有操作都通过同一个对象执行。
    // 删除企业、撤销管理员也要先锁同一行，才能避免检查权限后、写入前状态被改掉。
    auto work = store.begin();
    if (!work->lock_tenant(command.tenant_id)) {
        return std::unexpected(AddMemberError::TenantNotFound);
    }

    // 3. 查 Alice 在目标企业的实际角色。optional 为空表示她不是该企业成员。
    // || 会短路，只有存在角色时才会执行 *actor_role。查库异常直接向外传播。
    const auto actor_role = work->find_role(command.tenant_id, command.actor_id);
    if (!actor_role || *actor_role != "admin") {
        return std::unexpected(AddMemberError::Forbidden);
    }

    // 4. 写入的是 Bob。由仓储在插入时判断唯一性，不提前查询再插入。
    // 冲突时保留原角色及加入时间，不能通过重复添加给已有成员提权。
    AddedMember member{command.tenant_id, command.target_user_id, command.role};
    if (!work->try_insert(member)) {
        return std::unexpected(AddMemberError::AlreadyMember);
    }

    // 5. 只有提交正常返回才报告成功。异常或提前返回时，unique_ptr 自动销毁
    // 工作单元，由具体实现清理尚未提交的事务。提交结果未知时不自动重试。
    work->commit();
    return member;
}
