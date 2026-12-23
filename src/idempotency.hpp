#pragma once

#include <json/json.h>
#include "add_member.hpp"

// 只保存稳定响应。每次请求的追踪标识在 HTTP 边界重新生成。
struct Snapshot {
    int status;
    Json::Value body;
    bool remember_failure = false;
};

inline Snapshot api_error(int status, const char* code) {
    Json::Value body;
    body["error"] = code;
    return {status, std::move(body)};
}

Snapshot add_member_once(const AddMemberCommand& command, const std::string& key);
