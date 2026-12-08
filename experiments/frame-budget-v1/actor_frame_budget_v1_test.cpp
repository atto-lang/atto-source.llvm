#include "ActorFrameBudgetV1.hpp"
#include <cassert>
#include <iostream>
#include <thread>
using Table=atto::runtime::ActorFrameBudgetV1<2,4>;
static std::atomic<unsigned> calls{0};
static std::atomic<bool> fail{false};
static Table::Buffer alloc(std::size_t n) noexcept {
    ++calls;if(fail)return {};return Table::Buffer(new(std::nothrow) std::byte[n]{});
}
int main(){
    Table a(24,32,alloc),b(24,32,alloc);
    for(unsigned i=0;i<10000;i++){
        auto f=a.push(0,8);assert(f&&a.write(*f,0,0,std::byte{42}));
        auto before=calls.load();assert(!a.push(0,17)&&calls==before);
        fail=true;assert(!a.push(0,8)&&calls==before+1);fail=false;
        assert(a.snapshot(0).total==8&&a.snapshot(0).actor==8);
        assert(a.read(*f,0,0)==std::byte{42});
        auto g=b.push(0,8);assert(g&&!b.pop(*f,0)&&!a.pop(*f,1));
        assert(b.pop(*g,0)&&a.pop(*f,0)&&!a.pop(*f,0));
        auto h=a.push(0,8);assert(h&&!a.read(*f,0,0)&&a.read(*h,0,0)==std::byte{0});
        assert(a.pop(*h,0)&&a.snapshot(0).total==0);
    }
    for(unsigned i=0;i<1000;i++){
        std::array<std::optional<Table::Token>,4> tokens;
        std::array<std::thread,4> workers;
        for(unsigned j=0;j<4;j++)workers[j]=std::thread([&,j]{tokens[j]=a.push(j/2,16);});
        for(auto& w:workers)w.join();
        unsigned count=0;for(auto& t:tokens)if(t)++count;
        assert(count==2&&a.snapshot(0).total==32);
        for(unsigned j=0;j<4;j++)if(tokens[j])assert(a.pop(*tokens[j],j/2));
        assert(a.snapshot(0).total==0);
    }
    auto f=a.push(1,8);assert(f);a.retire_quiesced();a.retire_quiesced();
    assert(a.snapshot(1).retired&&a.snapshot(1).total==0&&!a.read(*f,1,0)&&!a.push(1,8));
    b.retire_quiesced();
    std::cout<<"cycles=10000 injected_alloc_failures=10000 denied_before_alloc=10000 stale_foreign_checks=40000 races=1000 race_admissions=2000 zero_settlements=11000 PASS\n";
}
