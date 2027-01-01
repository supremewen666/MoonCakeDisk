#pragma once
#include "manifest_cache.hpp"
#include <list>
#include <mutex>
#include <unordered_map>

namespace metadata {
// 仅读取已授权、已获租且布局有效的正项。节点拥有唯一一份键，索引只借用键视图。
// 不在这里持有请求、连接或回调。读者拿到共享所有权后，节点淘汰也不影响在途裁剪。
template<class Time = Clock>
class LocalCache {
    using Stamp=typename Time::time_point;
    struct Entry {
        std::string key;
        Result value;
        Stamp until;
        std::size_t charge;
    };
    using Order=std::list<Entry>;
    using Position=typename Order::iterator;
    const std::size_t entries_, bytes_;
    const std::chrono::milliseconds ttl_;
    std::mutex mutex_;
    Order order_; // 首位最新。list::splice 不使迭代器和字符串地址失效。
    std::unordered_map<std::string_view,Position> index_;
    std::size_t used_{};

    // 计入 vector 的备用容量与每条记录的两个字符串容量。每项另预留索引、链表指针
    // 与共享控制块的开销。分配器碎片、哈希桶和淘汰后外部持有的引用另受项数/流数限制。
    static std::size_t weight(const std::string& key,const Descriptors& value) {
        std::size_t n=sizeof(Entry)+128+key.capacity()+1+sizeof(value)+value.capacity()*sizeof(ChunkRead);
        for (const auto& part:value) n+=part.object.capacity()+part.digest.capacity()+2;
        return n;
    }
    void remove(Position node) {
        index_.erase(node->key); // 先销毁借用关系，再释放拥有键的节点
        used_-=node->charge;
        order_.erase(node);
    }
public:
    LocalCache(std::size_t entries,std::size_t bytes,std::chrono::milliseconds ttl)
        : entries_(entries),bytes_(bytes),ttl_(ttl) {}

    Result get(const std::string& key) {
        if (!entries_) return {};
        std::lock_guard guard(mutex_);
        auto it=index_.find(key);
        if (it==index_.end()) return {};
        auto node=it->second;
        // 在锁内采样，避免等待锁期间过期却按旧时刻放行。命中只更新次序。
        if (Time::now()>=node->until) {
            remove(node);
            return {};
        }
        order_.splice(order_.begin(),order_,node);
        return node->value;
    }

    void put(const std::string& key,const Result& value) {
        if (!entries_ || !value || value->empty() || value->size()>256 || key.empty() || key.size()>256) return;
        // 分配和容量计算放在临界区外。超大项不能为了尝试插入而先清空正常工作集。
        Entry item{key,value,{},0};
        item.charge=weight(item.key,*value);
        if (item.charge>bytes_) return;
        std::lock_guard guard(mutex_);
        auto now=Time::now();
        if (auto it=index_.find(key); it!=index_.end()) {
            // 并行冷读的迟到结果不能延长已驻留值的 TTL。
            if (now<it->second->until) return;
            remove(it->second);
        }
        while (order_.size()>=entries_ || used_>bytes_-item.charge)
            remove(std::prev(order_.end()));
        item.until=now+ttl_;
        order_.push_front(std::move(item));
        try {
            index_.emplace(order_.front().key,order_.begin());
        } catch (...) {
            // 例如 rehash 分配失败时，不能留下索引找不到且没有计费的节点。
            order_.pop_front();
            throw;
        }
        used_+=order_.front().charge;
    }

    std::pair<std::size_t,std::size_t> usage() {
        std::lock_guard guard(mutex_);
        return {order_.size(),used_};
    }
};
}
