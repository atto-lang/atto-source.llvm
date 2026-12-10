// Bounded serial lifecycle refinement against a standalone native arena.
#include "oreslang/runtime/ActorFrameArena.hpp"
#include <array>
#include <cstdlib>
#include <iostream>
#include <thread>
#include <vector>

using Arena = oreslang::runtime::ActorFrameArena<2, 3>;
enum Action { Enter1, Enter2, Push1, Push2, Pop, Suspend, Finish, Cancel, Retire, Actions };
struct Model {
    unsigned active = 0, parked = 0, bytes = 0;
    bool poisoned = false, retired = false;
    std::vector<unsigned> stack;
    bool step(Action a) {
        switch (a) {
        case Enter1: case Enter2: {
            unsigned id = a == Enter1 ? 1 : 2;
            if (active || retired || poisoned || (parked && parked != id)) return false;
            active = id; parked = 0; return true;
        }
        case Push1: case Push2: {
            if (!active || poisoned) return false;
            unsigned n = a == Push1 ? 1 : 2;
            if (stack.size() == 2 || bytes + n > 3) { poisoned = true; return false; }
            stack.push_back(n); bytes += n; return true;
        }
        case Pop:
            if (!active || stack.empty()) return false;
            if (poisoned) return false;
            bytes -= stack.back(); stack.pop_back(); return true;
        case Suspend:
            if (!active || poisoned) return false;
            parked = active; active = 0; return true;
        case Finish:
            if (!active) return false;
            active = 0;
            if (!stack.empty() || poisoned) { poisoned = true; return false; }
            return true;
        case Cancel:
            if (!active) return false;
            active = parked = bytes = 0; stack.clear(); return true;
        case Retire:
            if (active) return false;
            active = parked = bytes = 0; stack.clear(); retired = true; return true;
        default: std::abort();
        }
    }
};
static void check(bool value) { if (!value) std::abort(); }
static unsigned long long histories = 0, steps = 0, reads = 0;
static void run(const std::vector<Action>& history) {
    Arena arena;
    Model model;
    std::vector<Arena::FrameRef> refs;
    for (Action a : history) {
        bool actual = false;
        switch (a) {
        case Enter1: case Enter2: actual = arena.enter(a == Enter1 ? 1 : 2); break;
        case Push1: case Push2: {
            auto r = arena.push(a == Push1 ? 1 : 2);
            actual = r.has_value();
            if (r) {
                std::array<unsigned char, 2> buf{255,255};
                check(arena.read(*r,0,buf.data(),a == Push1 ? 1 : 2));
                check(buf[0] == 0 && (a == Push1 || buf[1] == 0)); ++reads;
                refs.push_back(*r);
            }
            break;
        }
        case Pop:
            // No fabricated capability when the model has no top frame.
            if (!refs.empty()) { actual = arena.pop(refs.back()); if (actual) refs.pop_back(); }
            break;
        case Suspend: actual = arena.suspend(); break;
        case Finish: actual = arena.finish(); break;
        case Cancel: actual = arena.cancel_active(); if (actual) refs.clear(); break;
        case Retire: actual = arena.retire_quiesced(); if (actual) refs.clear(); break;
        default: std::abort();
        }
        check(actual == model.step(a));
        check(arena.poisoned() == model.poisoned && arena.retired() == model.retired);
        check(arena.active_frames() == (model.active ? model.stack.size() : 0));
        check(arena.active_bytes() == (model.active ? model.bytes : 0));
        ++steps;
    }
    if (model.active) check(arena.cancel_active());
    check(arena.retire_quiesced());
    ++histories;
}
static void enumerate(std::vector<Action>& history, unsigned remaining) {
    run(history);
    if (!remaining) return;
    for (unsigned a = 0; a < Actions; ++a) {
        history.push_back(static_cast<Action>(a)); enumerate(history, remaining - 1); history.pop_back();
    }
}
int main() {
    std::vector<Action> history;
    enumerate(history, 5);
    // Trusted caller explicitly keeps the arena alive until both carriers join.
    for (unsigned i=0;i<64;++i) {
        Arena arena;
        check(arena.enter(1)); auto r=arena.push(2); check(r.has_value());
        unsigned char v=42; check(arena.write(*r,0,&v,1)); check(arena.suspend());
        std::thread other([&] { unsigned char out=0; check(arena.enter(1)); check(arena.read(*r,0,&out,1) && out==42); check(arena.pop(*r)); check(arena.finish()); });
        other.join(); check(arena.retire_quiesced());
    }
    check(histories==66430);
    std::cout << "histories=" << histories << " steps=" << steps << " zero_reads=" << reads << " migrations=64\n";
}
