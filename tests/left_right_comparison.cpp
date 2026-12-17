#include "OwnedVersionedLeftRightSnapshotV1.h"
#include <algorithm>
#include <array>
#include <string_view>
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
// Separate opt-in timing pass: per-operation clock reads perturb contention.
// Nearest-rank quantiles; small writer samples cannot resolve extreme tails.
using Clock = std::chrono::steady_clock;
Word elapsed(Clock::time_point begin) {
    const auto ns=std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now()-begin).count();
    require(ns>=0); return static_cast<Word>(ns);
}
Word percentile(const std::vector<Word>& sorted, unsigned permille) {
    require(!sorted.empty() && permille>0 && permille<=1000);
    // Bound multiplication by decomposing n / 1000 and n % 1000.
    const auto n=sorted.size();
    const auto rank=(n/1000)*permille+((n%1000)*permille+999)/1000;
    return sorted[rank-1];
}
void emit_latency(std::vector<Word>& samples) {
    std::sort(samples.begin(),samples.end());
    std::cout<<','<<samples.size();
    for(unsigned p:{500U,950U,990U,999U,1000U})std::cout<<','<<percentile(samples,p);
}
template<class Store,bool Latency> void run(const char* name,unsigned readers,unsigned reads,unsigned writes,unsigned repetition) {
    Store store;
    std::atomic<unsigned> ready{0}; std::atomic<bool> start{false};
    std::vector<std::thread> threads;
    std::array<Word,4> sums{};
    std::array<std::vector<Word>,4> read_times;
    std::vector<Word> write_times;
    if constexpr(Latency) {
        for(unsigned id=0;id<readers;++id)read_times[id].resize(reads);
        write_times.resize(writes);
    }
    auto barrier=[&] { ++ready; while(!start.load()) std::this_thread::yield(); };
    for(unsigned id=0;id<readers;++id) threads.emplace_back([&,id] {
        barrier(); Word last=0, sum=0;
        for(unsigned i=0;i<reads;++i) {
            Value v;
            if constexpr(Latency) {
                const auto begin=Clock::now(); v=store.read(id);
                read_times[id][i]=elapsed(begin);
            } else v=store.read(id);
            Word g=v[0];
            require(g>=last && g<=writes && v==value(g)); last=g; sum+=g;
        }
        sums[id]=sum;
    });
    threads.emplace_back([&] {
        barrier();
        for(Word g=1;g<=writes;++g) {
            if constexpr(Latency) {
                const auto begin=Clock::now(); store.write(g);
                write_times[g-1]=elapsed(begin);
            } else store.write(g);
        }
    });
    while(ready.load()!=readers+1) std::this_thread::yield();
    const auto begin=std::chrono::steady_clock::now(); start.store(true);
    for(auto& t:threads)t.join();
    const auto end=std::chrono::steady_clock::now();
    require(store.read(0)==value(writes));
    Word checksum=0; for(auto s:sums)checksum+=s;
    const auto ns=std::chrono::duration_cast<std::chrono::nanoseconds>(end-begin).count();
    require(ns>0);
    std::cout<<name<<','<<readers<<','<<Word(reads)*readers<<','<<writes<<','<<repetition<<','<<ns<<','<<checksum;
    if constexpr(Latency) {
        std::vector<Word> all;
        all.reserve(static_cast<std::size_t>(reads)*readers);
        for(auto& times:read_times)all.insert(all.end(),times.begin(),times.end());
        require(all.size()==static_cast<std::size_t>(reads)*readers && write_times.size()==writes);
        emit_latency(all); emit_latency(write_times);
    }
    std::cout<<'\n';
}
template<bool Latency> void run_all() {
    std::cout<<"strategy,readers,reads,writes,repetition,elapsed_ns,read_generation_sum";
    if constexpr(Latency)std::cout<<",read_samples,read_p50_ns,read_p95_ns,read_p99_ns,read_p999_ns,read_max_ns,write_samples,write_p50_ns,write_p95_ns,write_p99_ns,write_p999_ns,write_max_ns";
    std::cout<<'\n';
    for(unsigned n:{1U,2U,4U}) for(unsigned w:{100U,2000U}) for(unsigned rep=0;rep<3;++rep) {
        for(unsigned i=0;i<4;++i) switch((i+rep)%4) {
            case 0:run<Locked,Latency>("mutex",n,20000,w,rep);break;
            case 1:run<SharedLocked,Latency>("rwlock",n,20000,w,rep);break;
            case 2:run<Immutable,Latency>("immutable",n,20000,w,rep);break;
            case 3:run<LeftRight,Latency>("owned_left_right",n,20000,w,rep);break;
        }
    }
}
int main(int argc,char** argv) {
    const std::vector<Word> known{1,2,3,4,5};
    require(percentile(known,500)==3 && percentile(known,950)==5 && percentile(known,1000)==5);
    require(percentile(std::vector<Word>{7},999)==7);
    if(argc==1)run_all<false>();
    else if(argc==2 && std::string_view(argv[1])=="--latency")run_all<true>();
    else return 2;
}
