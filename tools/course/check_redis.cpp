#include "redis.hpp"
#include <iostream>
using namespace metadata;
using namespace std::chrono_literals;
int main(int argc,char** argv) {
    if (argc!=2) return 2;
    auto a=scoped(1,"same"), b=scoped(2,"same");
    auto start=Clock::now(), end=start+100ms;
    std::string mode=argv[1];
    if (mode=="healthy") {
        if (!fill(a,"apple",end) || !fill(b,"pear",end) || lookup(a,end).value!="apple" ||
            lookup(b,end).value!="pear" || lookup(a,start).status!=Status::Cancelled) return 1;
    } else {
        if (lookup(a,end).status!=Status::Unavailable || Clock::now()>end) return 1;
        auto elapsed=Clock::now()-start;
        if (mode=="timeout" && (elapsed<24ms || elapsed>50ms)) return 1;
    }
    std::cout<<"5.1 "<<mode<<" us="<<std::chrono::duration_cast<std::chrono::microseconds>(Clock::now()-start).count()<<'\n';
}
