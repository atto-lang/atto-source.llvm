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
        auto f=a.push({0,1},8);assert(f&&a.write(*f,{0,1},0,std::byte{42}));
        auto before=calls.load();assert(!a.push({0,1},17)&&calls==before);
        fail=true;assert(!a.push({0,1},8)&&calls==before+1);fail=false;
        assert(a.snapshot(0).total==8&&a.snapshot(0).actor==8);
        assert(a.read(*f,{0,1},0)==std::byte{42});
        auto g=b.push({0,1},8);assert(g&&!b.pop(*f,{0,1})&&!a.pop(*f,{1,1}));
        assert(b.pop(*g,{0,1})&&a.pop(*f,{0,1})&&!a.pop(*f,{0,1}));
        auto h=a.push({0,1},8);assert(h&&!a.read(*f,{0,1},0)&&a.read(*h,{0,1},0)==std::byte{0});
        assert(a.pop(*h,{0,1})&&a.snapshot(0).total==0);
    }
    for(unsigned i=0;i<1000;i++){
        std::array<std::optional<Table::Token>,4> tokens;
        std::array<std::thread,4> workers;
        for(unsigned j=0;j<4;j++)workers[j]=std::thread([&,j]{tokens[j]=a.push({j/2,1},16);});
        for(auto& w:workers)w.join();
        unsigned count=0;for(auto& t:tokens)if(t)++count;
        assert(count==2&&a.snapshot(0).total==32);
        for(unsigned j=0;j<4;j++)if(tokens[j])assert(a.pop(*tokens[j],{j/2,1}));
        assert(a.snapshot(0).total==0);
    }
    auto f=a.push({1,1},8);assert(f);a.retire_quiesced();a.retire_quiesced();
    assert(a.snapshot(1).retired&&a.snapshot(1).total==0&&!a.read(*f,{1,1},0)&&!a.push({1,1},8));
    b.retire_quiesced();
    using Small=atto::runtime::ActorFrameBudgetV1<2,4,3>;
    for(unsigned i=0;i<10000;i++){
        Small t(24,32);
        Small::ActorKey k{0,1}, peer{1,1};
        auto sibling=t.push(peer,8);assert(sibling);
        for(unsigned gen=1;gen<=3;gen++){
            auto f0=t.push(k,8);assert(f0&&t.write(*f0,k,0,std::byte{42}));
            assert(!t.restart_actor(k));
            assert(t.retire_actor_quiesced(k)&&t.retire_actor_quiesced(k));
            assert(t.snapshot(0).total==8&&t.snapshot(0).actor==0);
            assert(!t.push(k,8)&&!t.read(*f0,k,0)&&!t.pop(*f0,k));
            auto next=t.restart_actor(k);
            if(gen==3){assert(!next);break;}
            assert(next&&next->generation==gen+1);
            assert(!t.retire_actor_quiesced(k)&&!t.restart_actor(k)&&!t.push(k,8));
            auto fresh=t.push(*next,8);assert(fresh&&t.read(*fresh,*next,0)==std::byte{0});
            assert(!t.pop(*f0,*next)&&t.pop(*fresh,*next));
            k=*next;
        }
        assert(t.read(*sibling,peer,0)==std::byte{0}&&t.pop(*sibling,peer));
        assert(t.snapshot(0).total==0);t.retire_quiesced();
    }
    Table huge(std::numeric_limits<std::size_t>::max(),std::numeric_limits<std::size_t>::max(),alloc);
    auto before=calls.load();assert(!huge.push({0,1},std::numeric_limits<std::size_t>::max())&&calls==before);
    std::cout<<"incarnation_cycles=10000 retired_generations=30000 restarts=20000 terminal_seals=10000 oversized_denial=PASS\n";
    std::cout<<"cycles=10000 injected_alloc_failures=10000 denied_before_alloc=10000 stale_foreign_checks=40000 races=1000 race_admissions=2000 zero_settlements=11000 PASS\n";
}
