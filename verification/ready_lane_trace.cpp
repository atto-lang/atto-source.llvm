// Replay independent sequential oracle against actual native host queue.
#define ATTO_LANE_QUEUE_LIBRARY_ONLY
#include "lane_lock.cpp"
#include <string_view>
int main(int argc,char** argv){
    const unsigned expected_rows=argc==2 && std::string_view(argv[1])=="58000" ? 58000 : 50000;
    assert(argc==1 || (argc==2 && expected_rows==58000));
    Queues q;
    unsigned op,id,from,to; uint64_t g,expected;
    unsigned rows=0;
    while(std::cin>>op){
        assert(bool(std::cin>>id>>g>>from>>to>>expected));
        const Queues::Ticket t{id,g}; uint64_t actual=0;
        switch(op){
        case 0: actual=q.enqueue(id,from); break;
        case 1: actual=q.transfer(t,from,to); break;
        case 2: actual=q.claim(t,from); break;
        case 3: actual=q.cancel(t); break;
        case 4: actual=q.finish(t,from); break;
        case 5: {auto v=q.peek_tail(from); if(v)actual=v->gen*16+v->actor+1; break;}
        default: return 2;
        }
        assert(actual==expected && q.invariant()); ++rows;
    }
    assert(std::cin.eof() && rows==expected_rows);
    std::cout<<"READY_LANE_TRACE_PASS rows="<<rows<<'\n';
}
