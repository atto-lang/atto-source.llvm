#include "OwnedVersionedLeftRightSnapshotV1.h"
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <thread>
#include <vector>

// HOST_ONLY fixed-size copy-out microbenchmark. One writer, distinct slots,
// complete replacement including repair; no timing threshold or RT claim.
using Word = std::uint64_t;
using Value = std::array<Word, 64>;
Value value(Word generation) {
    Value v{};
    for (std::size_t i=0;i<v.size();++i) v[i]=generation ^ (Word(i)*0x9e3779b97f4a7c15ULL);
    return v;
}
void require(bool ok) { if(!ok) std::abort(); }
struct Locked {
    std::mutex m;
    Value v=value(0);
    Value read(unsigned) { std::lock_guard<std::mutex> l(m); return v; }
    void write(Word g) { std::lock_guard<std::mutex> l(m); v=value(g); }
};
struct SharedLocked {
    std::shared_mutex m;
    Value v=value(0);
    Value read(unsigned) { std::shared_lock<std::shared_mutex> l(m); return v; }
    void write(Word g) { std::unique_lock<std::shared_mutex> l(m); v=value(g); }
};
struct Immutable {
    std::shared_ptr<const Value> v=std::make_shared<const Value>(value(0));
    Value read(unsigned) { return *std::atomic_load(&v); }
    void write(Word g) { std::atomic_store(&v,std::make_shared<const Value>(value(g))); }
};
struct LeftRight {
    using Store=oreslang::OwnedVersionedLeftRightSnapshotV1<Value,5>;
    Store store{value(0)};
    Value read(unsigned slot) { auto s=store.try_read(slot); require(s.has_value()); return s->value(); }
    void write(Word g) {
        auto s=store.try_read(4); require(s.has_value() && s->revision()==g-1);
        require(store.try_publish_if(*s,value(g))==Store::Publish::published);
        for (;;) {
            auto step=store.try_step();
            if(step==Store::Step::repaired) break;
            require(step==Store::Step::waiting);
            std::this_thread::yield();
        }
    }
};
template<class Store> void run(const char* name,unsigned readers,unsigned reads,unsigned writes,unsigned repetition) {
    Store store;
    std::atomic<unsigned> ready{0}; std::atomic<bool> start{false};
    std::vector<std::thread> threads;
    std::array<Word,4> sums{};
    auto barrier=[&] { ++ready; while(!start.load()) std::this_thread::yield(); };
    for(unsigned id=0;id<readers;++id) threads.emplace_back([&,id] {
        barrier(); Word last=0, sum=0;
        for(unsigned i=0;i<reads;++i) {
            auto v=store.read(id); Word g=v[0];
            require(g>=last && g<=writes && v==value(g)); last=g; sum+=g;
        }
        sums[id]=sum;
    });
    threads.emplace_back([&] { barrier(); for(Word g=1;g<=writes;++g) store.write(g); });
    while(ready.load()!=readers+1) std::this_thread::yield();
    const auto begin=std::chrono::steady_clock::now(); start.store(true);
    for(auto& t:threads)t.join();
    const auto end=std::chrono::steady_clock::now();
    require(store.read(0)==value(writes));
    Word checksum=0; for(auto s:sums)checksum+=s;
    const auto ns=std::chrono::duration_cast<std::chrono::nanoseconds>(end-begin).count();
    require(ns>0);
    std::cout<<name<<','<<readers<<','<<Word(reads)*readers<<','<<writes<<','<<repetition<<','<<ns<<','<<checksum<<'\n';
}
int main() {
    std::cout<<"strategy,readers,reads,writes,repetition,elapsed_ns,read_generation_sum\n";
    for(unsigned n:{1U,2U,4U}) for(unsigned w:{100U,2000U}) for(unsigned rep=0;rep<3;++rep) {
        for(unsigned i=0;i<4;++i) switch((i+rep)%4) {
            case 0:run<Locked>("mutex",n,20000,w,rep);break;
            case 1:run<SharedLocked>("rwlock",n,20000,w,rep);break;
            case 2:run<Immutable>("immutable",n,20000,w,rep);break;
            case 3:run<LeftRight>("owned_left_right",n,20000,w,rep);break;
        }
    }
}
