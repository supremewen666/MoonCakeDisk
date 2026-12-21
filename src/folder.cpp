#include "folder.hpp"

#include <algorithm>

FolderResult access_folder(FolderWork& work, const std::optional<std::string>& name) {
    using enum FolderError;
    // 单段名称不能穿越父级。UTF-8 的非续字节数是码点数，数据库再验证编码。
    if (name && (name->find_first_not_of(' ') == std::string::npos || *name == "." || *name == ".." ||
        std::ranges::any_of(*name, [](unsigned char c) { return c == '/' || c < 32 || c == 127; }) ||
        std::ranges::count_if(*name, [](unsigned char c) { return (c & 0xc0) != 0x80; }) > 255)) {
        return std::unexpected(InvalidName);
    }
    auto target = work.locate(name.has_value());
    if (!target) return std::unexpected(Hidden);
    if (auto error = work.check_access(target->id, name.has_value())) return std::unexpected(*error);

    if (name) {
        // 同一个父行锁下先查再建。复用已有目录也要检查子目录自己的权限，
        // 否则仅凭猜中名称就能绕过隐藏规则取得私有目录 ID。
        auto existing = work.find_child(target->id, *name);
        if (existing) {
            if (auto error = work.check_access(existing->id, true)) return std::unexpected(*error);
            target = std::move(existing);
        } else {
            target = work.insert_child(target->id, *name);
        }
    }
    work.commit();
    return std::move(*target);
}

std::expected<void, FolderError> delete_folder(FolderWork& work) {
    using enum FolderError;
    // 锁住可能被当作父目录使用的这一行。等待后若已被删除，禁止自动重建。
    const auto target = work.locate(true);
    if (!target) return std::unexpected(Hidden);
    // D 方案。有效写权限要求目标和全部祖先可写，覆盖父目录。
    // 先鉴权再判空，避免通过 409 泄露不可见目录中是否有内容。
    if (auto error = work.check_access(target->id, true)) return std::unexpected(*error);
    // 007 的 CHECK 约束保证只有根能叫 /，同时保护数字 ID 和 root 别名。
    if (target->name == "/") return std::unexpected(RootProtected);
    if (work.has_children(target->id)) return std::unexpected(NotEmpty);

    // 清理 ACL 与目录共用事务。此前任意提前返回或异常均由工作单元回滚。
    work.erase_folder(target->id);
    work.commit();
    return {};
}
