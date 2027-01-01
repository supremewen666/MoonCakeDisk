#pragma once
#include <chrono>
#include <string>

namespace metadata {
using Clock = std::chrono::steady_clock;
using Deadline = Clock::time_point;
enum class Status { Hit, Miss, Corrupt, Unavailable, Cancelled };
struct Reply {
    Status status;
    std::string value{};
};
struct Config {
    int port, ttl_ms, timeout_ms;
    bool negative, merge, whole;
    int local_entries, local_bytes, local_ttl_ms;
};
const Config& config();
std::string scoped(long long tenant, const std::string& suffix);
Reply lookup(const std::string& key, Deadline deadline);
bool fill(const std::string& key, const std::string& value, Deadline deadline, bool negative=false);
}
