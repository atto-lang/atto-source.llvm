#include <array>
#include <atomic>
#include <cassert>
#include <cstdint>
#include <iostream>
#include <limits>
#include <memory>
#include <optional>
#include <thread>

// HOST_ONLY bounded compiler-metadata candidate. Trusted fixed slots and joined store lifetime.
// Tokens retain an identity, not the store or a reader lease.
class Store final {
    struct Identity {};
    public:
    using Entry=std::array<std::uint64_t,2>;
    using Table=std::array<Entry,4>;
private:
    static bool valid(const Table& table) {
        std::uint64_t prev=0;bool ended=false;
        for(const auto& e:table){
            if(e[0]==0){if(e[1]!=0)return false;ended=true;}
            else if(ended||e[0]<=prev)return false;
            else prev=e[0];
        }
        return true;
    }
    struct Cell { std::uint64_t revision; Table table; };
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
        const Table& table() const noexcept {return cell_.table;}
    };
    enum class Publish { published, foreign, stale, exhausted, repair_pending, busy, invalid };
    enum class Step { idle, waiting, repaired, busy };
    explicit Store(U revision=0,Table table={}):cells_{{{revision,table},{revision,table}}} {
        assert(valid(table));
        for(auto& t:tickets_)t.store(0);
    }
    std::optional<Snapshot> read(unsigned id) {
        if(id>=tickets_.size())return std::nullopt;
        auto& slot=tickets_[id]; U t=slot.load();
        if((t&1)||t>=max-1||!slot.compare_exchange_strong(t,t+1))return std::nullopt;
        Cell c=cells_[active_.load()]; slot.store(t+2);
        return Snapshot(identity_,c);
    }
    Publish publish(const Snapshot& expected,const Table& table) {
        if(expected.owner_!=identity_)return Publish::foreign;
        if(!valid(table))return Publish::invalid;
        if(gate_.test_and_set())return Publish::busy;
        Unlock unlock{gate_};
        unsigned a=active_.load(); U r=cells_[a].revision;
        if(expected.revision()!=r)return Publish::stale;
        if(r==max)return Publish::exhausted;
        if(pending_)return Publish::repair_pending;
        old_=a;cursor_=0;watching_=false;
        cells_[1-a]={r+1,table};pending_=true;active_.store(1-a);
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
    using P=Store::Publish;using S=Store::Step;using Table=Store::Table;
    const Table empty{},initial{{{1,0},{2,~std::uint64_t{0}},{3,0},{4,~std::uint64_t{0}}}};
    Store a,b;auto t=a.read(0);assert(t);
    assert(b.publish(*t,initial)==P::foreign);
    for(const Table bad:std::array<Table,4>{Table{{{1,2},{1,3},{0,0},{0,0}}},Table{{{2,1},{1,1},{0,0},{0,0}}},Table{{{0,2},{0,0},{0,0},{0,0}}},Table{{{0,0},{1,1},{0,0},{0,0}}}}){
        assert(a.publish(*t,bad)==P::invalid);assert(a.read(0)->table()==empty);
    }
    assert(a.publish(*t,initial)==P::published);
    auto f=a.read(0);assert(f&&a.publish(*f,empty)==P::repair_pending);
    assert(a.step()==S::repaired);assert(a.publish(*f,empty)==P::published);
    assert(a.step()==S::repaired);assert(a.publish(*t,initial)==P::stale);assert(a.read(0)->table()==empty);
    Store edge(std::numeric_limits<std::uint64_t>::max());assert(edge.publish(*edge.read(0),initial)==P::exhausted);
    Store c(0,initial);
    auto work=[&](unsigned id){
        for(unsigned i=0;i<5000;++i){
            for(;;){
                auto v=c.read(id);assert(v);auto next=v->table();
                assert(next[0][0]==1&&next[1][0]==2&&next[2][0]==3&&next[3][0]==4);
                assert(next[1][1]==~next[0][1]&&next[3][1]==~next[2][1]);
                ++next[id*2][1];next[id*2+1][1]=~next[id*2][1];
                auto p=c.publish(*v,next);if(p==P::published)break;
                assert(p==P::stale||p==P::repair_pending||p==P::busy);c.step();std::this_thread::yield();
            }c.step();
        }
    };
    std::thread x(work,0),y(work,1);x.join();y.join();c.step();
    auto end=c.read(0);assert(end&&end->revision()==10000);
    const Table expected{{{1,5000},{2,~std::uint64_t{5000}},{3,5000},{4,~std::uint64_t{5000}}}};
    assert(end->table()==expected);
    std::cout<<"PASS: C++ metadata batch atomicity, malformed tables, rollback and 10000 updates\n";
}
