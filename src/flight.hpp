#pragma once
#include "manifest_cache.hpp"
#include <mutex>
#include <unordered_map>

namespace metadata {
// 合并的是正在进行的一次读取，没有 L1 驻留。每个等待者有独立的存活判断与交付函数。
// active 只能读原子位和连接状态，不能重入本表。finish 总在锁外投递给连接线程。
class Flights {
public:
    using Finish=std::function<void(Result)>;
    using Job=std::function<void()>;
    using Submit=std::function<void(Job)>;
    using Loader=std::function<Result(const Active&)>;
private:
    struct Waiter { Active active; Finish finish; };
    struct Group { std::vector<Waiter> waiters; };
    using Ticket=std::shared_ptr<Group>;
    std::mutex mutex_;
    std::unordered_map<std::string,Ticket> index_;
    unsigned running_{};
    bool draining_{};

    static bool alive(const Ticket& group) {
        return std::any_of(group->waiters.begin(),group->waiters.end(),
                           [](const Waiter& w){ return w.active(); });
    }
    void complete(const std::string& key,const Ticket& group,Result result) {
        std::vector<Waiter> notify;
        {
            std::lock_guard guard(mutex_);
            auto it=index_.find(key);
            // 旧任务取消后可以有同键新一代。不能用 erase(key) 无条件摘除。
            if (it!=index_.end() && it->second==group) index_.erase(it);
            notify.swap(group->waiters);
            --running_;
        }
        for (auto& waiter:notify) {
            try { waiter.finish(result); }
            catch (...) { /* 单个已失效连接的投递异常不影响其他等待者 */ }
        }
    }
public:
    void drain() {
        std::lock_guard guard(mutex_);
        draining_=true;
    }
    bool join(const std::string& key,Active active,Finish finish,Loader loader,
              const Submit& submit,bool merge=true) {
        Ticket group;
        {
            std::lock_guard guard(mutex_);
            auto it=index_.find(key);
            if (draining_) return false;
            if (merge && it!=index_.end() && alive(it->second)) {
                auto& waiters=it->second->waiters;
                if (waiters.size()>=1024) return false;
                waiters.push_back({std::move(active),std::move(finish)});
                return true;
            }
            if (running_>=16) return false;
            group=std::make_shared<Group>();
            group->waiters.push_back({std::move(active),std::move(finish)});
            if (merge) index_[key]=group;
            ++running_;
        }
        try {
            submit([this,key,group,loader=std::move(loader)] {
                Result result;
                try {
                    Active active=[this,group] {
                        std::lock_guard guard(mutex_);
                        return !draining_ && alive(group);
                    };
                    if (active()) result=loader(active);
                } catch (...) { /* 查询失败也要释放代次，统一由空结果映射 503 */ }
                complete(key,group,std::move(result));
            });
        } catch (...) { complete(key,group,{}); }
        return true;
    }
};
}
