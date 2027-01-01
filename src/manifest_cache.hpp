#pragma once
#include "pg_store.hpp"
#include "redis.hpp"
#include <functional>
#include <memory>

namespace metadata {
using Result=std::shared_ptr<const Descriptors>;
using Active=std::function<bool()>;
Result load(const ManifestSlice& layout, Deadline end, const Active& active);
}
