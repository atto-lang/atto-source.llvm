#include "oreslang/runtime/TrustedActorAdtMailboxV1.hpp"
#include <string>
using namespace oreslang::runtime;
struct Backend {
    using Box=TrustedActorAdtMailboxV1;
    std::shared_ptr<TrustedActorBufferPool> pool=std::make_shared<TrustedActorBufferPool>(1,4096,300);
    TrustedBufferActor sender{1,1},receiver{2,1};
    Box box{pool,receiver,2};
    int send(int v){try{box.send(sender,Box::Wire::SomeOk{v});return 100;}
        catch(const std::logic_error& e){std::string m=e.what();if(m=="buffer mailbox full")return 101;if(m=="buffer mailbox closed")return 102;throw;}}
    int poll(){auto r=box.poll(receiver);if(auto* s=std::get_if<Box::PollStatus>(&r))return *s==Box::PollStatus::Closed?104:103;
        return static_cast<int>(std::get<Box::Wire::SomeOk>(std::get<Box::Value>(r)).value);}
    void close(){box.close_graceful();}
    int abort(){return static_cast<int>(box.abort());}
    void check_reclaimed(){if(pool->used_bytes()!=0||box.pending()!=0)throw std::logic_error("unreclaimed buffer");}
};
// Focused host-only linearizability qualification. No guest or weak-memory proof.
#include <array>
#include <atomic>
#include <deque>
#include <iostream>
#include <stdexcept>
#include <thread>
#include <vector>
#include <exception>

enum class Op { Send, Poll, Close, Abort };
struct Call { Op op; int arg; unsigned start=0,end=0; int out=-1; };
struct State { bool closed=false; std::deque<int> q; };
constexpr int ok=100,full=101,closed=102,empty=103,drained=104,discard=200;
int step(State& s,const Call& c) {
    switch(c.op) {
        case Op::Send:
            if(s.closed)return closed;
            if(s.q.size()==2)return full;
            s.q.push_back(c.arg);return ok;
        case Op::Poll:
            if(s.q.empty())return s.closed?drained:empty;
            {int v=s.q.front();s.q.pop_front();return v;}
        case Op::Close:s.closed=true;return ok;
        case Op::Abort:{int n=static_cast<int>(s.q.size());s.q.clear();s.closed=true;return discard+n;}
    }
    throw std::logic_error("invalid operation");
}
bool legal(State s,const std::array<Call,3>& calls,unsigned mask,const std::vector<int>& tail) {
    if(mask==7) {
        std::vector<int> expected(s.q.begin(),s.q.end());
        expected.push_back(s.closed?drained:empty);
        return expected==tail;
    }
    for(unsigned i=0;i<3;++i) {
        if(mask&(1u<<i))continue;
        bool ready=true;
        for(unsigned j=0;j<3;++j)
            if(!(mask&(1u<<j))&&calls[j].end<calls[i].start)ready=false;
        if(!ready)continue;
        State n=s;
        if(step(n,calls[i])==calls[i].out&&legal(n,calls,mask|(1u<<i),tail))return true;
    }
    return false;
}
struct Scenario { std::vector<int> seed; std::array<Call,3> calls; };
int main() {
    const std::vector<Scenario> scenarios={
        {{1},{{{Op::Send,2},{Op::Close,0},{Op::Poll,0}}}},
        {{1,2},{{{Op::Poll,0},{Op::Abort,0},{Op::Poll,0}}}},
        {{1},{{{Op::Send,2},{Op::Send,3},{Op::Poll,0}}}},
        {{},{{{Op::Send,1},{Op::Abort,0},{Op::Send,2}}}},
        {{1,2},{{{Op::Close,0},{Op::Abort,0},{Op::Poll,0}}}},
        {{1},{{{Op::Poll,0},{Op::Poll,0},{Op::Close,0}}}},
        {{},{{{Op::Close,0},{Op::Close,0},{Op::Send,1}}}},
        {{1,2},{{{Op::Abort,0},{Op::Abort,0},{Op::Send,3}}}}
    };
    unsigned histories=0;
    for(const auto& sc:scenarios)for(unsigned run=0;run<96;++run) {
        Backend box;
        State initial;
        for(int v:sc.seed){if(box.send(v)!=ok)throw std::logic_error("seed rejected");initial.q.push_back(v);}
        auto calls=sc.calls;
        std::atomic<unsigned> clock{0},ready{0};
        std::atomic<bool> go{false};
        std::array<std::thread,3> threads;
        std::array<std::exception_ptr,3> errors{};
        for(unsigned i=0;i<3;++i)threads[i]=std::thread([&,i]{
            ++ready;while(!go.load())std::this_thread::yield();
            auto& c=calls[i];c.start=++clock;
            for(unsigned y=0;y<(run+i*3)%7;++y)std::this_thread::yield();
            try {
                switch(c.op){case Op::Send:c.out=box.send(c.arg);break;case Op::Poll:c.out=box.poll();break;
                    case Op::Close:box.close();c.out=ok;break;case Op::Abort:c.out=discard+box.abort();break;}
            }catch(...){errors[i]=std::current_exception();}
            c.end=++clock;
        });
        while(ready.load()!=3)std::this_thread::yield();go.store(true);
        for(auto& t:threads)t.join();
        for(auto& e:errors)if(e)std::rethrow_exception(e);
        std::vector<int> tail;
        for(unsigned i=0;i<3;++i){int v=box.poll();tail.push_back(v);if(v==empty||v==drained)break;}
        if(tail.back()!=empty&&tail.back()!=drained)throw std::logic_error("tail did not terminate");
        if(!legal(initial,calls,0,tail))throw std::logic_error("nonlinearizable observed history");
        box.check_reclaimed();++histories;
    }
    State one;one.q.push_back(1);
    std::array<Call,3> broken{{{Op::Poll,0,1,4,1},{Op::Poll,0,2,5,1},{Op::Close,0,3,6,ok}}};
    if(legal(one,broken,0,{drained}))throw std::logic_error("oracle accepted duplicate delivery");
    std::cout<<"HOST_HISTORY_PASS|histories="<<histories<<"|oracle_negative=1|guest=no\n";
}
