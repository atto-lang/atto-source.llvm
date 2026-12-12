#include <array>
#include <atomic>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <iostream>
#include <limits>
#include <mutex>
#include <optional>
#include <thread>

// Trusted host reference: one table gate, fixed payload/metadata, no raw views.
// Physical carrier admission and object lifetime are external obligations.
class Table {
    static constexpr unsigned N=8, E=4, B=16, NONE=N;
    static constexpr unsigned ACTOR_LIMIT=24, TOTAL_LIMIT=32;
    struct Exec { bool live=false, waiting=false; unsigned actor=0, top=NONE; std::uint64_t id=0; };
    struct Frame { std::array<std::byte,B> data{}; unsigned size=0, owner=0, prev=NONE; std::uint64_t serial=0; };
    std::array<Exec,E> execs{};
    std::array<Frame,N> frames{};
    std::array<unsigned,2> charge{};
    unsigned total=0;
    inline static std::atomic<std::uint64_t> identities{1};
    static std::uint64_t identity(){auto n=identities.load();while(n!=std::numeric_limits<std::uint64_t>::max())if(identities.compare_exchange_weak(n,n+1))return n;return 0;}
    const std::uint64_t table_id=identity();
    std::uint64_t next=1;
    std::mutex gate;
public:
    class Key { friend class Table; std::uint64_t table; unsigned slot; std::uint64_t id; Key(std::uint64_t t,unsigned s,std::uint64_t i):table(t),slot(s),id(i){} };
    class Token { friend class Table; Key key; unsigned slot; std::uint64_t serial; Token(Key k,unsigned s,std::uint64_t n):key(k),slot(s),serial(n){} };
private:
    Exec* find(Key k) {
        if(k.table!=table_id||k.slot>=E)return nullptr;
        auto& e=execs[k.slot]; return e.live&&e.id==k.id?&e:nullptr;
    }
    Frame* top(Key k,Token t) {
        auto* e=find(k);
        if(!e||e->waiting||t.key.table!=table_id||t.key.slot!=k.slot||t.key.id!=k.id||t.slot>=N||e->top!=t.slot)return nullptr;
        auto& f=frames[t.slot];return f.size&&f.owner==k.slot&&f.serial==t.serial?&f:nullptr;
    }
    void release(Exec& e) {
        auto& f=frames[e.top]; e.top=f.prev;
        charge[e.actor]-=f.size;total-=f.size;
        volatile std::byte* p=f.data.data();for(unsigned i=0;i<B;i++)p[i]=std::byte{0};
        f.size=0;f.serial=0;f.prev=NONE;
    }
    bool fresh() const {return table_id&&next!=std::numeric_limits<std::uint64_t>::max();}
public:
    std::optional<Key> begin(unsigned actor) {
        std::lock_guard<std::mutex> lock(gate);if(actor>=2||!fresh())return {};
        for(unsigned i=0;i<E;i++)if(!execs[i].live){execs[i]=Exec{true,false,actor,NONE,next++};return Key{table_id,i,execs[i].id};}
        return {};
    }
    std::optional<Token> push(Key k,unsigned size) {
        std::lock_guard<std::mutex> lock(gate);auto* e=find(k);
        if(!e||e->waiting||!size||size>B||!fresh()||size>ACTOR_LIMIT-charge[e->actor]||size>TOTAL_LIMIT-total)return {};
        for(unsigned i=0;i<N;i++)if(!frames[i].size){auto& f=frames[i];f.size=size;f.owner=k.slot;f.prev=e->top;f.serial=next++;e->top=i;charge[e->actor]+=size;total+=size;return Token{k,i,f.serial};}
        return {};
    }
    bool write(Key k,Token t,unsigned offset,std::byte v){std::lock_guard<std::mutex> lock(gate);auto* f=top(k,t);if(!f||offset>=f->size)return false;f->data[offset]=v;return true;}
    std::optional<std::byte> read(Key k,Token t,unsigned offset){std::lock_guard<std::mutex> lock(gate);auto* f=top(k,t);if(!f||offset>=f->size)return {};return f->data[offset];}
    bool pop(Key k,Token t){std::lock_guard<std::mutex> lock(gate);if(!top(k,t))return false;release(*find(k));return true;}
    bool suspend(Key k){std::lock_guard<std::mutex> lock(gate);auto* e=find(k);if(!e||e->waiting)return false;e->waiting=true;return true;}
    bool resume(Key k){std::lock_guard<std::mutex> lock(gate);auto* e=find(k);if(!e||!e->waiting)return false;e->waiting=false;return true;}
    bool finish(Key k){std::lock_guard<std::mutex> lock(gate);auto* e=find(k);if(!e||e->waiting||e->top!=NONE)return false;e->live=false;return true;}
    bool cancel_quiesced(Key k){std::lock_guard<std::mutex> lock(gate);auto* e=find(k);if(!e)return false;while(e->top!=NONE)release(*e);e->live=false;return true;}
    unsigned used(){std::lock_guard<std::mutex> lock(gate);return total;}
};
int main(){
    Table a,b;
    for(unsigned i=0;i<10000;i++){
        auto x=a.begin(0),y=a.begin(0),z=b.begin(0);assert(x&&y&&z);
        auto root=a.push(*x,8),child=a.push(*x,8),peer=a.push(*y,8);assert(root&&child&&peer&&a.used()==24);
        assert(a.write(*x,*child,0,std::byte{42}));
        assert(!a.pop(*x,*root)&&!a.read(*x,*root,0)&&!a.pop(*y,*child)&&!b.pop(*z,*child));
        assert(!a.push(*x,1)&&!a.finish(*x));
        assert(a.suspend(*x)&&!a.pop(*x,*child)&&!a.read(*x,*child,0)&&!a.finish(*x));
        assert(a.pop(*y,*peer)&&a.finish(*y)&&a.used()==16);
        assert(a.resume(*x)&&a.read(*x,*child,0)==std::byte{42});
        assert(a.pop(*x,*child)&&a.read(*x,*root,0)==std::byte{0});
        assert(a.cancel_quiesced(*x)&&!a.cancel_quiesced(*x)&&a.used()==0);
        auto next=a.begin(0);assert(next&&!a.push(*x,1));auto fresh=a.push(*next,8);
        assert(fresh&&!a.pop(*next,*root)&&a.read(*next,*fresh,0)==std::byte{0});
        assert(a.pop(*next,*fresh)&&a.finish(*next)&&b.finish(*z)&&a.used()==0);
    }
    for(unsigned i=0;i<1000;i++){
        auto x=a.begin(0),y=a.begin(1);assert(x&&y);
        std::thread p([&]{auto f=a.push(*x,16);assert(f);assert(a.suspend(*x));});
        std::thread q([&]{auto f=a.push(*y,16);assert(f);assert(a.suspend(*y));});
        p.join();q.join();assert(a.used()==32);
        assert(a.cancel_quiesced(*x)&&a.cancel_quiesced(*y)&&a.used()==0);
    }
    std::cout<<"cycles=10000 cross_thread_rounds=1000 zero_settlements=11000 PASS\n";
}
