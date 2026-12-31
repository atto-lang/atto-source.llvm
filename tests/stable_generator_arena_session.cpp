// Serialized host session reference. No production actor/runtime integration.
#define ATTO_STABLE_ARENA_TEST
#include "stable_generator_arena_replay.cpp"
#include <atomic>
#include <mutex>
#include <thread>

class IncarnationSource {
    std::atomic<V> last;
public:
    explicit IncarnationSource(V initial=0):last(initial){}
    std::optional<V> issue(){
        V old=last.load(std::memory_order_relaxed);
        while(old!=std::numeric_limits<V>::max()){
            if(last.compare_exchange_weak(old,old+1,std::memory_order_relaxed))return old+1;
        }
        return std::nullopt;
    }
};
class Session {
    static inline IncarnationSource source{0};
    std::mutex mu;
    Arena arena;
    bool accepting=true;
public:
    Session():arena(72,1,source.issue().value()){}
    Receipt alloc(){std::lock_guard lock(mu);return accepting?arena.alloc(1):Receipt{};}
    void stop(){std::lock_guard lock(mu);accepting=false;}
    bool settle(Receipt r){std::lock_guard lock(mu);return arena.close(r);}
    bool write(Receipt r,V v){std::lock_guard lock(mu);return arena.write(r,0,v);}
    bool read(Receipt r,V &v){std::lock_guard lock(mu);return arena.read(r,0,v);}
    U trim(){std::lock_guard lock(mu);return arena.trim();}
    std::array<U,4> usage(){std::lock_guard lock(mu);arena.audit();return arena.usage();}
};
int main(){
    IncarnationSource issuer;
    std::array<V,4096> ids{};
    std::array<std::thread,4> workers;
    for(unsigned i=0;i<4;++i)workers[i]=std::thread([&,i]{for(unsigned j=0;j<1024;++j)ids[1024*i+j]=issuer.issue().value();});
    for(auto &w:workers)w.join();
    std::sort(ids.begin(),ids.end());
    for(unsigned i=0;i<ids.size();++i)check(ids[i]==i+1);
    IncarnationSource end(std::numeric_limits<V>::max()-2);
    check(end.issue()==std::numeric_limits<V>::max()-1);
    check(end.issue()==std::numeric_limits<V>::max());
    check(!end.issue()&&!end.issue());
    std::optional<Session> holder;
    holder.emplace();auto old=holder->alloc();check(old.gen&&holder->settle(old)&&holder->trim()==64);holder.reset();
    holder.emplace();auto now=holder->alloc();check(now.id==old.id&&now.gen==old.gen&&now.arena!=old.arena);
    V value=1;check(!holder->settle(old)&&!holder->write(old,7)&&!holder->read(old,value));
    check(holder->read(now,value)&&value==0&&holder->settle(now)&&holder->trim()==64);holder.reset();
    unsigned admitted=0,denied=0,written=0,write_denied=0;
    for(unsigned i=0;i<512;++i){
        Session a;Receipt r;
        std::thread allocate([&]{r=a.alloc();});std::thread stop([&]{a.stop();});
        allocate.join();stop.join();check(!a.alloc().gen);
        if(r.gen){++admitted;check(a.usage()==std::array<U,4>{64,64,0,64});check(a.trim()==0);check(a.settle(r));check(a.trim()==64);}else ++denied;
        check(a.usage()==std::array<U,4>{});
        Session b;auto t=b.alloc();check(t.gen);b.stop();bool w=false,settled=false;
        std::thread write([&]{w=b.write(t,99);});std::thread settle([&]{settled=b.settle(t);});
        write.join();settle.join();check(settled);if(w)++written;else ++write_denied;
        check(!b.write(t,7)&&!b.read(t,value)&&!b.settle(t));check(b.trim()==64);check(b.usage()==std::array<U,4>{});
    }
    check(admitted+denied==512&&written+write_denied==512);
    std::cout<<"SESSION_RACES admit="<<admitted<<" deny="<<denied<<" write="<<written<<" write_denied="<<write_denied<<'\n';
    std::cout<<"STABLE_SESSION_PASS identities=4096 admission_races=512 settlement_races=512 exhaustion=pass same_address=pass\n";
}
