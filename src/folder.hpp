#pragma once

#include <cstdint>
#include <expected>
#include <optional>
#include <string>

struct Folder {
    std::int64_t id;
    std::string name;
    bool created = false;
};

enum class FolderError { Hidden, ReadOnly, InvalidName, RootProtected, NotEmpty };
using FolderResult = std::expected<Folder, FolderError>;

// 目标由 URL 指定，空 ID 表示企业根。角色须由数据库确认，不接受客户端自报。
struct FolderTarget {
    std::int64_t tenant;
    std::int64_t actor;
    std::optional<std::int64_t> id;
};

struct FolderWork {
    virtual ~FolderWork() = default;
    // 先锁企业、确认成员，再定位目录。创建锁父行，删除锁目标行，两者争用同一个目录。
    virtual std::optional<Folder> locate(bool for_update) = 0;
    virtual std::optional<FolderError> check_access(std::int64_t id, bool write) = 0;
    virtual std::optional<Folder> find_child(std::int64_t parent, const std::string& name) = 0;
    virtual Folder insert_child(std::int64_t parent, const std::string& name) = 0;
    // 调用者已在当前事务锁住 id。判空必须是拿锁后的独立语句。
    virtual bool has_children(std::int64_t id) = 0;
    virtual void erase_folder(std::int64_t id) = 0;
    virtual void commit() = 0;
};

// name 缺省走 GET；有名称时只确保当前父目录下存在这一个子目录。
FolderResult access_folder(FolderWork& work, const std::optional<std::string>& name);

// 成功无需返回目录内容，错误交给 HTTP 适配器翻译。
[[nodiscard]] std::expected<void, FolderError> delete_folder(FolderWork& work);
