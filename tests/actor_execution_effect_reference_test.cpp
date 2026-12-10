// Standalone native reference, not LLVM lowering or scheduler enforcement.
// Mirrors Java ActorExecutionEffectsMirV1 and ActorEffectBoundEntryV1.
#include <array>
#include <cstddef>
#include <cstdint>
#include <iostream>
#include <stdexcept>
#include <vector>

enum class Lane { data, control, cleanup };
enum class Op { pure, ret, call, indirect, unknown, send, pull, spawn, write_state,
                new_io, fence_child, restart_child, publish_cohort,
                release_loan, release_pin, settle_io, drop_local };
struct Ins { Op op; int target = -1; };
using Routine = std::vector<Ins>;
using Program = std::vector<Routine>;
constexpr std::array lanes{Lane::data, Lane::control, Lane::cleanup};
constexpr std::array ops{Op::pure, Op::ret, Op::call, Op::indirect, Op::unknown,
    Op::send, Op::pull, Op::spawn, Op::write_state, Op::new_io, Op::fence_child,
    Op::restart_child, Op::publish_cohort, Op::release_loan, Op::release_pin,
    Op::settle_io, Op::drop_local};
void check(bool ok) { if (!ok) throw std::runtime_error("effect reference mismatch"); }
bool permits(Lane lane, Op op) {
    if (lane != Lane::data && lane != Lane::control && lane != Lane::cleanup) return false;
    switch (op) {
    case Op::pure: case Op::ret: return true;
    case Op::send: case Op::pull: case Op::spawn: case Op::write_state: case Op::new_io:
        return lane == Lane::data;
    case Op::fence_child: case Op::restart_child: case Op::publish_cohort:
        return lane == Lane::control;
    case Op::release_loan: case Op::release_pin: case Op::settle_io: case Op::drop_local:
        return lane != Lane::control;
    default: return false;
    }
}
bool verify(const Program& p, int entry, Lane lane) {
    if (lane != Lane::data && lane != Lane::control && lane != Lane::cleanup) return false;
    if (p.size() > 4096 || entry < 0 || static_cast<std::size_t>(entry) >= p.size()) return false;
    std::vector<bool> seen(p.size());
    std::vector<std::size_t> work{static_cast<std::size_t>(entry)};
    seen[work.front()] = true;
    std::size_t remaining = 65536;
    for (std::size_t i = 0; i < work.size(); ++i) {
        for (const Ins& ins : p[work[i]]) {
            if (remaining == 0) return false;
            --remaining;
            if (ins.op == Op::call) {
                if (ins.target < 0 || static_cast<std::size_t>(ins.target) >= p.size()) return false;
                const auto target = static_cast<std::size_t>(ins.target);
                if (!seen[target]) { seen[target] = true; work.push_back(target); }
            } else if (ins.target != -1 || !permits(lane, ins.op)) return false;
        }
    }
    return true;
}
// Independent table uses the declared opcode ordering; CALL is handled structurally.
bool expected(Lane l, Op o) {
    constexpr bool table[3][17] = {
        {1,1,0,0,0,1,1,1,1,1,0,0,0,1,1,1,1},
        {1,1,0,0,0,0,0,0,0,0,1,1,1,0,0,0,0},
        {1,1,0,0,0,0,0,0,0,0,0,0,0,1,1,1,1}
    };
    return table[static_cast<unsigned>(l)][static_cast<unsigned>(o)];
}
enum class Domain { shared, isolated, untrusted };
enum class Phase { running, fenced, retired };
struct Scope { const void* runtime; const void* actor; std::int64_t generation; Domain domain; };
bool admits(const Scope& bound, Lane entry, const Scope& actual, Domain carrier,
            Lane grant, Phase phase, bool debt) {
    if (bound.domain != Domain::shared && bound.domain != Domain::isolated &&
        bound.domain != Domain::untrusted) return false;
    if (!bound.runtime || !bound.actor || bound.generation <= 0 ||
        bound.runtime != actual.runtime || bound.actor != actual.actor ||
        bound.generation != actual.generation || bound.domain != actual.domain ||
        actual.domain != carrier || entry != grant || phase == Phase::retired) return false;
    switch (grant) {
    case Lane::data: case Lane::control: return phase == Phase::running;
    case Lane::cleanup: return (phase == Phase::running || phase == Phase::fenced) && debt;
    default: return false;
    }
}
int main() {
    unsigned graph = 0;
    for (auto l : lanes) for (auto a : ops) for (auto b : ops) {
        if (a == Op::call || b == Op::call) continue;
        for (unsigned shape = 0; shape < 8; ++shape) {
            Routine root{{a}}, child{{b}};
            if (shape & 1) root.push_back({Op::call,1});
            if (shape & 2) child.push_back({Op::call,0});
            if (shape & 4) child.push_back({Op::call,2});
            check(verify({root,child,{{Op::call,1}}},0,l) ==
                  (expected(l,a) && (!(shape & 1) || expected(l,b))));
            ++graph;
        }
    }
    for (auto l : lanes) {
        check(!verify({{{Op::call,1}}},0,l));
        check(!verify({{{Op::call,-1}}},0,l));
        check(!verify({},0,l));
        check(!verify(Program(4097),0,l));
        check(!verify({Routine(65537,{Op::pure})},0,l));
        check(verify({Routine(65536,{Op::pure})},0,l));
        Routine original{{Op::pure}}; const Program snapshot{original};
        original.push_back({Op::unknown}); check(verify(snapshot,0,l)); graph += 7;
    }
    constexpr std::array domains{Domain::shared,Domain::isolated,Domain::untrusted};
    constexpr std::array phases{Phase::running,Phase::fenced,Phase::retired};
    int runtime=0, actor=0, foreign_runtime=0, foreign_actor=0;
    unsigned bindings=0, accepted=0;
    for (auto l : lanes) for (auto d : domains) {
        const Scope bound{&runtime,&actor,1,d};
        for (const void* r : std::array<const void*,2>{&runtime,&foreign_runtime})
        for (const void* a : std::array<const void*,2>{&actor,&foreign_actor})
        for (auto g : {1,2}) for (auto actual : domains) for (auto carrier : domains)
        for (auto grant : lanes) for (auto phase : phases) for (bool debt : {false,true}) {
            const bool want=r==&runtime && a==&actor && g==1 && actual==d && carrier==d &&
                grant==l && phase!=Phase::retired && (l==Lane::cleanup ? debt : phase==Phase::running);
            const bool got=admits(bound,l,{r,a,g,actual},carrier,grant,phase,debt);
            check(got==want); ++bindings; if(got) ++accepted;
        }
    }
    check(!verify({{{Op::send}}},0,Lane::cleanup));
    check(!verify({{{Op::pure,0}}},0,Lane::data));
    check(!verify({{{static_cast<Op>(99)}}},0,Lane::data));
    check(!verify({{{Op::pure}}},0,static_cast<Lane>(99)));
    check(!admits({&runtime,&actor,0,Domain::shared},Lane::data,
        {&runtime,&actor,0,Domain::shared},Domain::shared,Lane::data,Phase::running,false));
    const auto invalid_domain=static_cast<Domain>(99);
    check(!admits({&runtime,&actor,1,invalid_domain},Lane::data,
        {&runtime,&actor,1,invalid_domain},invalid_domain,Lane::data,Phase::running,false));
    check(!admits({&runtime,&actor,1,Domain::shared},Lane::cleanup,
        {&runtime,&actor,1,Domain::shared},Domain::shared,Lane::cleanup,static_cast<Phase>(99),true));
    check(graph==6165 && bindings==11664 && accepted==18);
    std::cout << "graph=" << graph << " bindings=" << bindings << " accepted=" << accepted
              << " denied=" << bindings-accepted << " extra=7\n";
}
