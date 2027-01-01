#include "flight.hpp"
#include <iostream>
#include <future>
#include <thread>
using namespace metadata;
using namespace std::chrono_literals;

// 1000 个异步请求同时未完成，不创建 1000 个 OS 线程。登记第一项后观察加载线程
// 到达屏障；只有其余 999 个调用全部加入后才允许真实 Redis 和 PostgreSQL 访问。
int main(int argc,char** argv) {
    if (argc!=4) return 2;
    ManifestSlice layout{1,argv[1],argv[2],281856,65536,0,0};
    Flights table;
    std::promise<void> entered,release;
    auto gate=release.get_future();
    std::jthread worker;
    int jobs=0,completed=0;
    auto submit=[&](Flights::Job job) {
        if (++jobs==1) worker=std::jthread([&,job] { entered.set_value(); gate.wait(); job(); });
    };
    auto loader=[&](const Active& active) { return load(layout,Clock::now()+2s,active); };
    auto done=[&](Result result) {
        if (result && result->size()==1 && result->front().object==argv[3] &&
            result->front().size==65536) ++completed;
    };
    bool admitted=true;
    for (int i=0;i<1000;i++) {
        admitted &= table.join(layout.key,[]{return true;},done,loader,submit,config().merge);
        if (!i) entered.get_future().wait();
    }
    release.set_value();
    worker.join();
    std::cout<<"5.5 jobs="<<jobs<<" completed="<<completed<<std::endl;
    if (!admitted || jobs!=1 || completed!=1000) return 1;

    // 先取消第一人，另一个仍然可以完成。全体退出后同键立刻换代，
    // 再让旧任务迟到，验证它没有摘除新一代。最后抛异常并重新登记。
    std::vector<Flights::Job> tasks;
    auto hold=[&](Flights::Job job){ tasks.push_back(std::move(job)); };
    bool first=true;
    auto live=[&]{ return first; };
    auto always=[]{ return true; };
    auto fake=[](const Active&){ return std::make_shared<Descriptors>(); };
    int success=0,failed=0;
    auto count=[&](Result r){ r ? ++success : ++failed; };
    table.join("k",live,[&](Result r){if (first) count(r);},fake,hold);
    table.join("k",always,count,fake,hold);
    first=false;
    tasks.at(0)();
    table.join("k",live,count,fake,hold);
    table.join("k",always,count,fake,hold);
    tasks.at(1)();
    table.join("k",always,count,fake,hold);
    tasks.at(2)();
    table.join("k",always,count,[](const Active&)->Result{throw 1;},hold);
    tasks.at(3)();
    table.join("k",always,count,fake,hold);
    tasks.at(4)();
    if (tasks.size()!=5 || success!=4 || failed!=2) return 1;
    std::cout<<"5.5 cancel, generation, exception, retry OK\n";
}
