#include "create_tenant.hpp"

#include <algorithm>
#include <utility>

CreateTenantResult create_tenant(TransactionFactory& database, std::int64_t creator, std::string name) {
    using enum CreateTenantError;
    if (name.find_first_not_of(" ") == std::string::npos) return std::unexpected(EmptyName);
    if (std::ranges::any_of(name, [](unsigned char c) { return c < 32 || c == 127; })) {
        return std::unexpected(InvalidNameCharacter);
    }
    // UTF-8 每个码点只有一个非续字节。数据库使用 UTF8 并校验编码。
    if (std::ranges::count_if(name, [](unsigned char c) { return (c & 0xc0) != 0x80; }) > 100) {
        return std::unexpected(NameTooLong);
    }

    // 名称校验通过后才占用连接。三次写入都成功后才能提交；中途异常由工作单元负责清理。
    auto work = database.begin();
    const auto id = work->tenants().insert_tenant(name);
    work->members().insert_admin(id, creator);
    // 企业、管理员和根目录必须同时可见，创建根失败也回滚前两次写入。
    work->tenants().insert_root(id);
    work->commit();
    return Tenant{id, std::move(name)};
}
