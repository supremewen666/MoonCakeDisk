#pragma once
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>

// 每个请求独占一个分片。回调在 Multi 线程执行，只交接所有权，不在回调里跑 SQL。
struct ObjectReply {
    long status{};
    std::string bytes;
    std::int64_t length{-1};
    std::string checksum;
    std::string content_range;
    // 仅上游暂时故障允许下载重试。队列拒绝、主动取消与 4xx 不消耗新的回源预算。
    bool retryable{};
};
using ObjectDone = std::function<void(ObjectReply)>;
bool remote_storage();
void start_storage();
void fetch_object(std::int64_t tenant, std::string id, ObjectDone done, std::string range = {},
                  std::function<bool()> cancelled = {});
void put_object(std::int64_t tenant, std::string id, std::string bytes,
                std::function<void(bool)> done);
std::string digest_hex(std::string_view bytes);
