#include <array>
#include <atomic>
#include <cassert>
#include <cstdint>
#include <iostream>
#include <limits>
#include <memory>
#include <optional>
#include <thread>

// HOST_ONLY scalar candidate. Trusted fixed slots and joined store lifetime.
// Tokens retain an identity, not the store or a reader lease.
class Store final {
    struct Identity {};
    struct Cell { std::uint64_t revision, value; };
    using U = std::uint64_t;
    static constexpr U max = std::numeric_limits<U>::max();
    const std::shared_ptr<const Identity> identity_ = std::make_shared<Identity>();
    std::array<Cell,2> cells_;
    std::array<std::atomic<U>,2> tickets_{};
    std::atomic<unsigned> active_{0};
    std::atomic_flag gate_ = ATOMIC_FLAG_INIT;
    bool pending_=false, watching_=false;
    unsigned old_=0, cursor_=0;
    U observed_=0;
    struct Unlock { std::atomic_flag& f; ~Unlock(){f.clear();} };
public:
    class Snapshot {
        friend class Store;
        std::shared_ptr<const Identity> owner_;
        Cell cell_;
        Snapshot(std::shared_ptr<const Identity> owner, Cell cell):owner_(owner),cell_(cell){}
    public:
        U revision() const noexcept {return cell_.revision;}
        U value() const noexcept {return cell_.value;}
    };
    enum class Publish { published, foreign, stale, exhausted, repair_pending, busy };
    enum class Step { idle, waiting, repaired, busy };
    explicit Store(U revision=0,U value=0):cells_{{{revision,value},{revision,value}}} {
        for(auto& t:tickets_)t.store(0);
    }
    std::optional<Snapshot> read(unsigned id) {
        if(id>=tickets_.size())return std::nullopt;
        auto& slot=tickets_[id]; U t=slot.load();
        if((t&1)||t>=max-1||!slot.compare_exchange_strong(t,t+1))return std::nullopt;
        Cell c=cells_[active_.load()]; slot.store(t+2);
        return Snapshot(identity_,c);
    }
    Publish publish(const Snapshot& expected,U value) {
        if(expected.owner_!=identity_)return Publish::foreign;
        if(gate_.test_and_set())return Publish::busy;
        Unlock unlock{gate_};
        unsigned a=active_.load(); U r=cells_[a].revision;
        if(expected.revision()!=r)return Publish::stale;
        if(r==max)return Publish::exhausted;
        if(pending_)return Publish::repair_pending;
        old_=a;cursor_=0;watching_=false;
        cells_[1-a]={r+1,value};pending_=true;active_.store(1-a);
        return Publish::published;
    }
    Step step() {
        if(gate_.test_and_set())return Step::busy;
        Unlock unlock{gate_};
        if(!pending_)return Step::idle;
        while(cursor_<tickets_.size()){
            if(!watching_){observed_=tickets_[cursor_].load();watching_=true;}
            if((observed_&1)&&tickets_[cursor_].load()==observed_)return Step::waiting;
            ++cursor_;watching_=false;
        }
        cells_[old_]=cells_[1-old_];pending_=false;return Step::repaired;
    }
};
int main(){
    using P=Store::Publish;using S=Store::Step;
    Store a,b;auto token=a.read(0);assert(token);
    assert(b.publish(*token,99)==P::foreign);
    assert(a.publish(*token,1)==P::published);
    assert(a.publish(*token,2)==P::stale);
    auto fresh=a.read(0);assert(fresh&&fresh->value()==1);
    assert(a.publish(*fresh,0)==P::repair_pending);
    assert(a.step()==S::repaired);assert(a.publish(*fresh,0)==P::published);
    assert(a.step()==S::repaired);assert(a.publish(*token,5)==P::stale);
    std::optional<Store::Snapshot> retired;
    {Store old;retired=old.read(0);}
    Store replacement;assert(replacement.publish(*retired,8)==P::foreign);
    Store edge(std::numeric_limits<std::uint64_t>::max()-1,7);
    assert(edge.publish(*edge.read(0),8)==P::published);assert(edge.step()==S::repaired);
    assert(edge.publish(*edge.read(0),9)==P::exhausted);assert(edge.read(0)->value()==8);
    Store counter;constexpr unsigned rounds=10000;
    auto work=[&](unsigned id){for(unsigned i=0;i<rounds;++i){for(;;){
        auto v=counter.read(id);assert(v&&v->revision()==v->value());
        auto r=counter.publish(*v,v->value()+1);if(r==P::published)break;
        assert(r==P::stale||r==P::repair_pending||r==P::busy);counter.step();std::this_thread::yield();
    }counter.step();}};
    std::thread x(work,0),y(work,1);x.join();y.join();counter.step();
    auto v=counter.read(0);assert(v&&v->revision()==2*rounds&&v->value()==2*rounds);
    assert(!counter.read(2));
    std::cout<<"PASS: foreign and retired store, ABA, exhaustion, 20000 increments\n";
}
