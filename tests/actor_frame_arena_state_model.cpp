#include "oreslang/runtime/ActorFrameArena.hpp"
#include <array>
#include <cassert>
#include <iostream>
#include <optional>
using Arena = oreslang::runtime::ActorFrameArena<2, 3>;
struct Model {
    unsigned active=0, suspended=0, count=0, bytes=0;
    bool poisoned=false, retired=false;
    std::array<unsigned,2> sizes{};
    bool step(unsigned action) {
        switch(action) {
        case 0: case 1: {
            unsigned id=action+1;
            if(active || poisoned || retired || (suspended && suspended!=id)) return false;
            active=id; suspended=0; return true;
        }
        case 2: case 3: {
            if(!active || poisoned) return false;
            unsigned n=action-1;
            if(count==2 || bytes+n>3) { poisoned=true; return false; }
            sizes[count++]=n; bytes+=n; return true;
        }
        case 4:
            if(!active || !count) return false;
            if(poisoned) return false;
            bytes-=sizes[--count]; return true;
        case 5:
            if(!active || poisoned) return false;
            suspended=active; active=0; return true;
        case 6: {
            if(!active) return false;
            bool ok=count==0 && !poisoned;
            if(!ok) poisoned=true;
            active=0; return ok;
        }
        case 7:
            if(!active) return false;
            count=bytes=active=suspended=0; return true;
        case 8:
            if(active) return false;
            count=bytes=active=suspended=0; retired=true; return true;
        }
        return false;
    }
};
int main() {
    constexpr unsigned histories=59049; // 9^5, every action word of length five
    unsigned accepted=0, denied=0;
    for(unsigned word=0; word<histories; ++word) {
        Arena arena;
        Model model;
        std::array<Arena::FrameRef,2> refs{};
        unsigned digits=word;
        for(unsigned step=0;step<5;++step) {
            unsigned action=digits%9; digits/=9;
            unsigned before=model.count;
            bool got=false;
            switch(action) {
            case 0: case 1: got=arena.enter(action+1); break;
            case 2: case 3: {
                auto frame=arena.push(action-1);
                got=frame.has_value();
                if(got) { assert(before<refs.size()); refs[before]=*frame; }
                break;
            }
            case 4: got=arena.pop(before ? refs[before-1] : Arena::FrameRef{}); break;
            case 5: got=arena.suspend(); break;
            case 6: got=arena.finish(); break;
            case 7: got=arena.cancel_active(); break;
            case 8: got=arena.retire_quiesced(); break;
            }
            bool expected=model.step(action);
            assert(got==expected);
            assert(arena.poisoned()==model.poisoned);
            assert(arena.retired()==model.retired);
            assert(arena.active_frames()==(model.active?model.count:0));
            assert(arena.active_bytes()==(model.active?model.bytes:0));
            assert(model.count<=2 && model.bytes<=3);
            accepted+=got; denied+=!got;
        }
        // Do not destroy an admitted arena with a live carrier binding.
        if(model.active) assert(arena.cancel_active());
        assert(arena.retire_quiesced());
    }
    std::cout << "histories=" << histories << " transitions=" << histories*5
              << " accepted=" << accepted << " denied=" << denied << '\n';
}
