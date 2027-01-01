#include "local_cache.hpp"
#include "flight.hpp"
#include <atomic>
#include <barrier>
#include <iostream>
#include <thread>

using namespace metadata;
using namespace std::chrono_literals;
struct Manual {
    using time_point=Deadline;
    static inline Deadline tick{};
    static Deadline now() { return tick; }
};
void check(bool ok,const char* reason) {
    if (!ok) throw std::runtime_error(reason);
}
Result sample(std::string id) {
    return std::make_shared<const Descriptors>(Descriptors{{id,8,std::string(64,'a'),{}}});
}

int main(int argc,char** argv) {
    const std::string stage=argc>1?argv[1]:"6.3";
    auto a=sample("A"),b=sample("B"),c=sample("C");
    LocalCache<Manual> cache(2,4096,100ms);
    cache.put("A",a);
    auto charge=cache.usage().second;
    cache.put("B",b);
    auto held=cache.get("A");
    cache.put("C",c);
    check(held==a && !cache.get("B") && cache.get("A")==a && cache.get("C")==c,"6.1 LRU 顺序");
    LocalCache<Manual> small(8,charge,100ms);
    small.put("A",a);
    small.put("B",b);
    small.put("C",sample(std::string(4096,'x')));
    check(!small.get("A") && small.get("B")==b && !small.get("C") &&
          small.usage().second==charge,"6.1 字节预算或超大项旁路");
    std::weak_ptr<const Descriptors> weak=a;
    a.reset();
    cache.put("B",b);
    check(!cache.get("A") && !weak.expired() && held->front().object=="A","6.1 外部引用");
    held.reset();
    check(weak.expired(),"6.1 淘汰后泄漏");
    std::cout<<"6.1 LRU + byte cap + lifetime OK charge="<<charge<<std::endl;
    if (stage=="6.1") return 0;

    LocalCache<Manual> tenants(2,4096,100ms);
    tenants.put("mcd:1:1:p:same",b);
    tenants.put("mcd:1:2:p:same",c);
    Manual::tick+=99ms;
    check(tenants.get("mcd:1:1:p:same")==b && tenants.get("mcd:1:2:p:same")==c,"6.2 租户隔离");
    tenants.put("mcd:1:1:p:same",b);
    Manual::tick+=1ms;
    check(!tenants.get("mcd:1:1:p:same") && !tenants.get("mcd:1:2:p:same") &&
          tenants.usage().second==0,"6.2 到期边界或迟到回填");
    std::cout<<"6.2 two tenants, 99ms hit, 100ms expired"<<std::endl;
    if (stage=="6.2") return 0;

    // 真实线程并发修改索引。取出后继续使用对象，覆盖被其他线程同时淘汰的窗口。
    LocalCache<> shared(8,8192,1s);
    std::atomic<int> errors{};
    std::vector<std::jthread> threads;
    for(int i=0;i<8;++i) threads.emplace_back([&,i] {
        for(int j=0;j<3000;++j) {
            auto k=std::to_string((i+j)%19);
            shared.put(k,sample(k));
            if(auto v=shared.get(k); v && v->front().object!=k) ++errors;
            auto [n,bytes]=shared.usage();
            if(n>8 || bytes>8192) ++errors;
        }
    });
    threads.clear();
    check(!errors,"6.3 并发淘汰串值或超限");

    // 第一人先登记，所有线程加入后才释放任务。锁外重新进入 LRU，失败不留占位。
    Flights flights;
    for(bool fail:{true,false}) {
        std::atomic_bool leader{true};
        std::atomic<int> submitted{},loaded{},delivered{};
        Flights::Job pending;
        auto submit=[&](Flights::Job job){ if(++submitted==1) pending=std::move(job); };
        auto load=[&](const Active& active)->Result{
            ++loaded;
            if(!active() || fail) throw std::runtime_error("injected");
            shared.put("one",b);
            return shared.get("one");
        };
        auto finish=[&](Result r){ if(fail ? !r : r==b) ++delivered; };
        flights.join("one",[&]{return leader.load();},[&](Result r){if(leader) finish(r);},load,submit);
        std::barrier start(16);
        for(int i=0;i<16;++i) threads.emplace_back([&]{
            start.arrive_and_wait();
            if(!flights.join("one",[]{return true;},finish,load,submit)) ++errors;
        });
        threads.clear();
        leader=false;
        pending();
        check(!errors && submitted==1 && loaded==1 && delivered==16,"6.3 唤醒或重试");
    }
    std::cout<<"6.3 24000 concurrent operations, leader cancellation, failure and retry OK\n";
}
