#include "oreslang/runtime/NativeSelectContinuationFence.hpp"
#include <array>
#include <compare>
#include <cstdlib>
#include <deque>
#include <iostream>
#include <map>
#include <memory_resource>
#include <optional>
#include <vector>

namespace {
using Fence = oreslang::runtime::NativeSelectContinuationFence<2>;
constexpr unsigned N=3;
void require(bool ok) { if (!ok) std::abort(); }
struct Resource final : std::pmr::memory_resource {
    alignas(std::max_align_t) std::array<std::byte,4096> storage{};
    std::pmr::monotonic_buffer_resource pool{storage.data(),storage.size(),std::pmr::null_memory_resource()};
    unsigned alloc=0, freed=0;
    void* do_allocate(std::size_t n,std::size_t a) override { auto* p=pool.allocate(n,a); ++alloc; return p; }
    void do_deallocate(void* p,std::size_t n,std::size_t a) override { ++freed; pool.deallocate(p,n,a); }
    bool do_is_equal(const std::pmr::memory_resource& rhs) const noexcept override { return this==&rhs; }
};
struct Model {
    bool owner=true,closed=false;
    unsigned gen=1,next=0;
    std::array<bool,N> pending{},running{};
    std::array<unsigned,N> aliases{};
    auto operator<=>(const Model&) const = default;
    unsigned count(const std::array<bool,N>& a) const { unsigned n=0; for(bool b:a)n+=b; return n; }
    bool reclaimed() const { if(owner||count(running))return false; for(auto n:aliases)if(n)return false; return true; }
};
enum class Op { reg, stale_reg, advance, stale_advance, close, destroy, claim, cancel, retire, copy, drop };
struct Action { Op op; unsigned i=0; };
// Restrict successful identities and generations to a finite prefix; denials are still replayed.
std::vector<Action> actions(const Model& m) {
    std::vector<Action> a;
    if(m.owner) {
        if(m.next<N||m.closed||m.count(m.pending)+m.count(m.running)==2) a.push_back({Op::reg});
        a.push_back({Op::stale_reg});
        if(m.gen<3||m.closed||m.count(m.running)) a.push_back({Op::advance});
        a.push_back({Op::stale_advance}); a.push_back({Op::close}); a.push_back({Op::destroy});
    }
    for(unsigned i=0;i<N;++i) {
        if(m.owner) a.push_back({Op::claim,i});
        a.push_back({Op::cancel,i}); a.push_back({Op::retire,i});
        if(m.aliases[i]&&m.aliases[i]<2) a.push_back({Op::copy,i});
        if(m.aliases[i]) a.push_back({Op::drop,i});
    }
    return a;
}
struct Replay {
    Resource resource;
    std::optional<Fence> fence;
    std::array<std::array<Fence::Ticket,2>,N> tickets{};
    std::array<Fence::Execution,N> executions{};
    Model m;
    Replay(): fence(std::in_place,std::allocator_arg,std::pmr::polymorphic_allocator<std::byte>(&resource),1) {verify();}
    void verify() {
        require(bool(fence)==m.owner);
        if(fence) {
            require(fence->closed()==m.closed&&fence->generation()==m.gen);
            require(fence->pending_tickets()==m.count(m.pending)&&fence->executing()==m.count(m.running));
            require(fence->retirement_ready()==(m.closed&&!m.count(m.running)&&!m.count(m.pending)));
        }
        for(unsigned i=0;i<N;++i) {
            require(executions[i].valid()==m.running[i]);
            for(unsigned j=0;j<2;++j) require(tickets[i][j].active()==(j<m.aliases[i]&&m.pending[i]));
        }
        require(resource.alloc==1&&resource.freed==unsigned(m.reclaimed()));
    }
    void step(Action a) {
        auto i=a.i;
        using A=Fence::AdmissionStatus; using G=Fence::AdvanceStatus;
        switch(a.op) {
        case Op::reg: case Op::stale_reg: {
            const bool stale=a.op==Op::stale_reg;
            const auto want=m.closed?A::closed:stale?A::stale_generation:
                m.count(m.pending)+m.count(m.running)==2?A::capacity_exhausted:A::accepted;
            auto x=fence->try_register_continuation(stale?m.gen-1:m.gen);
            require(x.status==want&&x.ticket.active()==(want==A::accepted));
            if(want==A::accepted){require(m.next<N);i=m.next++;m.pending[i]=true;m.aliases[i]=1;tickets[i][0]=std::move(x.ticket);}
            break;
        }
        case Op::advance: case Op::stale_advance: {
            const bool stale=a.op==Op::stale_advance;
            const auto want=m.closed?G::closed:stale?G::stale_generation:m.count(m.running)?G::execution_retained:G::advanced;
            require(fence->try_advance(stale?m.gen-1:m.gen)==want);
            if(want==G::advanced){++m.gen;m.pending={};} break;
        }
        case Op::close: require(fence->close()==!m.closed);m.closed=true;m.pending={};break;
        case Op::destroy: fence.reset();m.owner=false;m.closed=true;m.pending={};break;
        case Op::claim: {
            const bool ok=m.pending[i]&&m.aliases[i]&&!m.closed;
            auto lease=fence->try_claim(tickets[i][0]);require(lease.valid()==ok);
            if(ok){require(!m.running[i]);executions[i]=std::move(lease);m.pending[i]=false;m.running[i]=true;}break;
        }
        case Op::cancel: {const bool ok=m.pending[i]&&m.aliases[i];require(tickets[i][0].close()==ok);if(ok)m.pending[i]=false;break;}
        case Op::retire: require(executions[i].close()==m.running[i]);m.running[i]=false;break;
        case Op::copy: tickets[i][1]=tickets[i][0];++m.aliases[i];break;
        case Op::drop: tickets[i][--m.aliases[i]]={};break;
        }
        verify();
    }
};
}
int main() {
    std::map<Model,std::vector<Action>> paths;
    std::deque<Model> queue;
    paths.emplace(Model{},std::vector<Action>{});queue.push_back(Model{});
    std::size_t edges=0,replayed=0,terminal=0;
    while(!queue.empty()) {
        auto s=queue.front();queue.pop_front();const auto path=paths.at(s);terminal+=s.reclaimed();
        for(auto a:actions(s)) {
            Replay run;for(auto prior:path){run.step(prior);++replayed;}require(run.m==s);
            run.step(a);++replayed;++edges;
            auto extended=path;extended.push_back(a);
            if(paths.emplace(run.m,std::move(extended)).second)queue.push_back(run.m);
        }
    }
    require(terminal>0&&paths.size()>1000&&edges>10000);
    std::cout<<"NATIVE_CONTINUATION_REPLAY_PASS states="<<paths.size()<<" edges="<<edges<<" replayed="<<replayed<<" reclaimed="<<terminal<<'\n';
}
