#include "../../src/add_member.hpp"

#include <iostream>
#include <stdexcept>

namespace {
using enum AddMemberError;
struct Fault : std::runtime_error { using runtime_error::runtime_error; };

// 每个用例创建独立状态。轨迹中的 B/L/R/I/C 分别代表开始、锁、查权限、插入和提交。
// 除了返回值，还要检查副作用，避免先写入再拒绝，或提前读到旧权限。
struct Scenario {
    const char* label;
    std::string requested = "member";
    std::optional<std::string> actor = "admin";
    bool exists = true;
    bool duplicate = false;
    char fault = '-';
    std::optional<AddMemberError> error = std::nullopt;
    std::string expected_trace = "BLRIC";
};

void require(bool condition, const std::string& detail) {
    if (!condition) throw std::logic_error(detail);
}

struct FakeStore final : MembershipStore {
    const Scenario& test;
    std::string trace;
    int active = 0;
    explicit FakeStore(const Scenario& scenario) : test(scenario) {}

    void step(char operation) {
        trace += operation;
        if (test.fault == operation) throw Fault("模拟存储故障");
    }

    struct Work final : MembershipWork {
        FakeStore& db;
        explicit Work(FakeStore& store) : db(store) { ++db.active; }
        ~Work() override { --db.active; }
        bool lock_tenant(std::int64_t tenant_id) override {
            require(tenant_id == 100, "锁错企业，预期 100");
            db.step('L');
            return db.test.exists;
        }
        std::optional<std::string> find_role(std::int64_t tenant_id, std::int64_t user_id) override {
            require(tenant_id == 100 && user_id == 42, "应查企业 100 中操作者 42 的角色");
            db.step('R');
            return db.test.actor;
        }
        bool try_insert(const AddedMember& member) override {
            require(member.tenant_id == 100 && member.user_id == 43 && member.role == db.test.requested,
                    "应给企业 100 添加目标用户 43，并保留本次申请角色");
            db.step('I');
            return !db.test.duplicate;
        }
        void commit() override { db.step('C'); }
    };

    std::unique_ptr<MembershipWork> begin() override {
        step('B');
        return std::make_unique<Work>(*this);
    }
};

std::string describe(std::optional<AddMemberError> error) {
    if (!error) return "成功";
    switch (*error) {
        case InvalidRole: return "InvalidRole";
        case TenantNotFound: return "TenantNotFound";
        case Forbidden: return "Forbidden";
        case AlreadyMember: return "AlreadyMember";
    }
    return "未知错误";
}

void run(const Scenario& test) {
    FakeStore db(test);
    try {
        auto result = add_member(db, {42, 100, 43, test.requested});
        require(test.fault == '-', "存储异常应原样传播");
        std::optional<AddMemberError> actual;
        if (!result) actual = result.error();
        require(actual == test.error, "预期 " + describe(test.error) + "，实际 " + describe(actual));
        if (result) {
            require(result->tenant_id == 100 && result->user_id == 43 && result->role == test.requested,
                    "返回的成员与写入目标不一致");
        }
    } catch (const Fault&) {
        require(test.fault != '-', "意外的存储错误");
    }
    require(db.active == 0, "工作单元未释放");
    require(db.trace == test.expected_trace, "预期轨迹 [" + test.expected_trace + "]，实际 [" + db.trace + "]");
}
}  // namespace

int main() {
    // 两个成功分支保证 admin 可以添加两种角色。失败分支验证每次都在正确的步骤停止。
    const Scenario cases[] = {
        {"管理员添加普通成员"},
        {"管理员添加管理员", "admin"},
        {"非法角色", "superadmin", "admin", true, false, '-', InvalidRole, ""},
        {"大小写不匹配", "Admin", "admin", true, false, '-', InvalidRole, ""},
        {"企业不存在", "member", "admin", false, false, '-', TenantNotFound, "BL"},
        {"普通成员尝试提权", "admin", "member", true, false, '-', Forbidden, "BLR"},
        {"非成员", "member", std::nullopt, true, false, '-', Forbidden, "BLR"},
        {"重复添加不能修改角色", "admin", "admin", true, true, '-', AlreadyMember, "BLRI"},
        {"查询权限失败", "member", "admin", true, false, 'R', {}, "BLR"},
        {"插入失败", "member", "admin", true, false, 'I', {}, "BLRI"},
        {"提交未确认", "member", "admin", true, false, 'C', {}, "BLRIC"}
    };
    for (const auto& test : cases) {
        try {
            run(test);
        } catch (const std::exception& error) {
            std::cerr << "2.3c · " << test.label << "，" << error.what()
                      << "。检查 src/add_member.hpp 的 add_member，或运行 ./check 2.3c hint\n";
            return 1;
        }
    }
    std::cout << "通过 2.3c · 添加成员用例 11/11，真实 SQL 与 HTTP 待验收。\n";
}
