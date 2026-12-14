#include "LeftRightSnapshotV1.h"
#include <cassert>
#include <iostream>
#include <thread>
#include <vector>
struct Value { std::uint64_t id, inverse; std::array<std::uint64_t,8> payload; };
Value make(std::uint64_t id) { Value v{id,~id,{}}; v.payload.fill(id ^ 0xabcdefULL); return v; }
void verify(const Value& v) { assert(v.inverse==~v.id); for(auto x:v.payload) assert(x==(v.id^0xabcdefULL)); }
int main() {
    using S=oreslang::LeftRightSnapshotV1<Value,4>;
    S s(make(0)); assert(!s.try_read(4)); assert(s.try_read(0)->id==0);
    assert(s.try_step()==S::Step::idle);
    assert(s.try_publish(make(1))==S::Publish::published);
    assert(s.try_publish(make(2))==S::Publish::repair_pending);
    assert(s.try_read(0)->id==1);
    assert(s.try_step()==S::Step::repaired);
    constexpr unsigned count=10000, reads=50000;
    std::atomic<unsigned> ready{0}, published{0}; std::atomic<bool> go{false}, stop{false};
    std::vector<std::thread> readers;
    for(unsigned id=0;id<4;id++) readers.emplace_back([&,id]{ready.fetch_add(1);while(!go.load())std::this_thread::yield();for(unsigned j=0;j<reads;j++){auto v=s.try_read(id);assert(v);verify(*v);}});
    std::thread helper([&]{while(!stop.load()){s.try_step();std::this_thread::yield();}});
    auto writer=[&](unsigned prefix){ready.fetch_add(1);while(!go.load())std::this_thread::yield();for(unsigned i=1;i<=count;i++){auto v=make(static_cast<std::uint64_t>(prefix)*count+i);while(s.try_publish(v)!=S::Publish::published){s.try_step();std::this_thread::yield();}published.fetch_add(1);}};
    std::thread a(writer,1),b(writer,2);
    while(ready.load()!=6)std::this_thread::yield();
    go.store(true);
    a.join(); b.join(); for(auto& t:readers)t.join(); stop.store(true);helper.join();
    while(s.try_step()==S::Step::waiting)std::this_thread::yield();
    assert(published.load()==2*count); auto final=s.try_read(0);assert(final);verify(*final);assert(final->id>count&&final->id<=3*count);
    std::cout<<"PASS: 200000 reads, 20000 competing-writer publications, cooperative repair\n";
}
