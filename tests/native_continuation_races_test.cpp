// Bounded host race oracle for the shared mutex-linearized fence.
// This checks two-operation histories, not scheduler fairness or all interleavings.
#include "oreslang/runtime/NativeSelectContinuationFence.hpp"
#include <array>
#include <barrier>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <optional>
#include <thread>

namespace {
using Fence = oreslang::runtime::NativeSelectContinuationFence<2>;
using Advance = Fence::AdvanceStatus;
void require(bool ok) { if (!ok) std::abort(); }
constexpr unsigned rounds = 10000;
enum class Race { claim_cancel, claim_close, claim_advance, claim_claim, retire_advance };
struct Harness {
    std::optional<Fence> fence;
    Fence::Ticket ticket;
    Fence::Execution first, second;
    bool answer = false;
    Advance advancement = Advance::closed;
    Race race = Race::claim_cancel;
    std::barrier<> start{3}, done{3};
    void worker(bool left) {
        for (unsigned i=0; i<5*rounds; ++i) {
            start.arrive_and_wait();
            if (left) {
                if (race==Race::retire_advance) answer=first.close();
                else first=fence->try_claim(ticket);
            } else {
                switch (race) {
                case Race::claim_cancel: answer=ticket.close(); break;
                case Race::claim_close: answer=fence->close(); break;
                case Race::claim_advance: case Race::retire_advance:
                    advancement=fence->try_advance(1); break;
                case Race::claim_claim: second=fence->try_claim(ticket); break;
                }
            }
            done.arrive_and_wait();
        }
    }
    void run() {
        std::thread a([&]{worker(true);}), b([&]{worker(false);});
        std::array<unsigned,5> first_order{}, second_order{};
        for (unsigned k=0;k<5;++k) {
            race=static_cast<Race>(k);
            for (unsigned i=0;i<rounds;++i) {
                fence.emplace(1);
                auto admission=fence->try_register_continuation(1);
                require(admission.status==Fence::AdmissionStatus::accepted);
                ticket=std::move(admission.ticket);
                answer=false; advancement=Advance::closed;
                if (race==Race::retire_advance) {
                    first=fence->try_claim(ticket); require(first.valid());
                }
                start.arrive_and_wait(); done.arrive_and_wait();
                const bool won=first.valid();
                switch (race) {
                case Race::claim_cancel:
                    require(won!=answer && !ticket.active()); break;
                case Race::claim_close:
                    require(answer && fence->closed() && !ticket.active());
                    require(fence->retirement_ready()!=won); break;
                case Race::claim_advance:
                    require(advancement==(won?Advance::execution_retained:Advance::advanced));
                    require(fence->generation()==(won?1u:2u)); break;
                case Race::claim_claim:
                    require(won!=second.valid() && !ticket.active()); break;
                case Race::retire_advance:
                    require(answer && !won);
                    require(advancement==Advance::advanced || advancement==Advance::execution_retained);
                    require(fence->generation()==(advancement==Advance::advanced?2u:1u)); break;
                }
                require(fence->pending_tickets()==0);
                require(fence->executing()==unsigned(first.valid())+unsigned(second.valid()));
                const bool order = race==Race::retire_advance ? advancement==Advance::advanced : won;
                ++(order?first_order[k]:second_order[k]);
                if(first.valid()) require(first.close());
                if(second.valid()) require(second.close());
                if(!fence->closed()) require(fence->close());
                require(fence->retirement_ready() && !ticket.active());
                ticket={}; fence.reset();
            }
        }
        a.join(); b.join();
        for(unsigned k=0;k<5;++k) {
            require(first_order[k]+second_order[k]==rounds);
            std::cout << "RACE case=" << k << " first=" << first_order[k] << " second=" << second_order[k] << '\n';
        }
        std::cout << "NATIVE_CONTINUATION_RACES_PASS histories=" << 5*rounds << '\n';
    }
};
}
int main() { Harness h; h.run(); }
