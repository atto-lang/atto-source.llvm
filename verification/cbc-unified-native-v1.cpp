// HOST_ONLY independent C++ reference for the Java unified exit MIR profile.
// No source lowering, physical destruction or backend certification.
#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <optional>
#include <string>
#include <string_view>
#include <vector>
namespace cbc {
enum class Channel { normal, thrown, raised, panic, cancel };
enum class Event { keep, emit_throw, emit_raise, handle_throw, handle_raise, panic, cancel };
enum class Exit { none, ret, panicked, cancelled };
enum class Op { acquire, use, consume };
struct Inst { Op op; unsigned slot; };
struct Edge { unsigned dest; Event event; unsigned tag; };
struct Node { Channel channel; unsigned tag; std::vector<Inst> ops; std::vector<Edge> edges; Exit exit; };
using Graph = std::vector<Node>;
using Stack = std::vector<unsigned>;
constexpr unsigned max_nodes=4097, max_edges=32768, max_ops=65536, max_slots=256;
static bool recoverable(Channel c){return c==Channel::thrown||c==Channel::raised;}
static bool known(unsigned tag){return tag==1||tag==2;}
static bool transition(const Node& n,const Edge& e,const Node& d){
    switch(e.event){
    case Event::keep: return e.tag==0&&n.channel==d.channel&&n.tag==d.tag;
    case Event::emit_throw: return n.channel==Channel::normal&&d.channel==Channel::thrown&&known(e.tag)&&e.tag==d.tag;
    case Event::emit_raise: return n.channel==Channel::normal&&d.channel==Channel::raised&&known(e.tag)&&e.tag==d.tag;
    case Event::handle_throw: return n.channel==Channel::thrown&&d.channel==Channel::normal&&e.tag==n.tag;
    case Event::handle_raise: return n.channel==Channel::raised&&d.channel==Channel::normal&&e.tag==n.tag;
    case Event::panic: return n.channel==Channel::normal&&d.channel==Channel::panic&&e.tag==0;
    case Event::cancel: return n.channel==Channel::normal&&d.channel==Channel::cancel&&e.tag==0;
    }
    return false;
}
static bool verify(const Graph& g){
    if(g.empty()||g.size()>max_nodes||g[0].channel!=Channel::normal)return false;
    std::size_t edges=0,ops=0,pending=0;std::vector<unsigned> indegree(g.size());
    for(unsigned i=0;i<g.size();++i){
        const auto& n=g[i];
        if(recoverable(n.channel)?!known(n.tag):n.tag!=0)return false;
        if(n.channel!=Channel::normal)++pending;
        if(n.edges.size()>max_edges-edges||n.ops.size()>max_ops-ops)return false;
        edges+=n.edges.size();ops+=n.ops.size();
        if(n.edges.empty()){
            if(!((n.channel==Channel::normal&&n.exit==Exit::ret)||(n.channel==Channel::panic&&n.exit==Exit::panicked)||(n.channel==Channel::cancel&&n.exit==Exit::cancelled)))return false;
        }else if(n.exit!=Exit::none)return false;
        std::vector<bool> seen(g.size());
        for(auto e:n.edges){
            if(e.dest>=g.size()||seen[e.dest]||!transition(n,e,g[e.dest]))return false;
            seen[e.dest]=true;
            if(n.channel!=Channel::normal&&g[e.dest].channel!=Channel::normal)++indegree[e.dest];
        }
    }
    std::deque<unsigned> queue;
    for(unsigned i=0;i<g.size();++i)if(g[i].channel!=Channel::normal&&!indegree[i])queue.push_back(i);
    std::size_t visited=0;
    while(!queue.empty()){
        unsigned i=queue.front();queue.pop_front();++visited;
        for(auto e:g[i].edges)if(g[e.dest].channel!=Channel::normal&&!--indegree[e.dest])queue.push_back(e.dest);
    }
    if(visited!=pending)return false;
    std::vector<std::optional<Stack>> incoming(g.size());incoming[0]=Stack{};queue.push_back(0);visited=0;
    while(!queue.empty()){
        unsigned i=queue.front();queue.pop_front();++visited;
        auto live=*incoming[i];const auto& n=g[i];
        for(auto op:n.ops){
            if(op.slot>=max_slots)return false;
            auto it=std::find(live.begin(),live.end(),op.slot);
            switch(op.op){
            case Op::acquire: if(it!=live.end())return false;live.push_back(op.slot);break;
            case Op::use: if(it==live.end())return false;break;
            case Op::consume: if(live.empty()||live.back()!=op.slot)return false;live.pop_back();break;
            default:return false;
            }
        }
        if(n.edges.empty()&&!live.empty())return false;
        for(auto e:n.edges){
            if(!incoming[e.dest]){incoming[e.dest]=live;queue.push_back(e.dest);}
            else if(*incoming[e.dest]!=live)return false;
        }
    }
    return visited==g.size();
}
}
using namespace cbc;
static void need(bool ok){if(!ok)std::abort();}
static std::vector<Inst> ops(const std::array<unsigned,3>& a,Op op,unsigned begin=0,unsigned end=3){std::vector<Inst> out;for(unsigned i=begin;i<end;++i)out.push_back({op,a[i]});return out;}
static bool reverse_of(const std::array<unsigned,3>& a,const std::array<unsigned,3>& b){return std::equal(a.begin(),a.end(),b.rbegin());}
static std::string key(const std::array<unsigned,3>& a){std::string s;for(auto v:a)s+=static_cast<char>('a'+v);return s;}
// Rank certificates for the same checked graph. Normal nodes have rank -1.
// The checker revalidates the graph before accepting a caller-supplied vector.
static bool check_ranks(const Graph& g,const std::vector<int>& ranks){
    if(!verify(g)||ranks.size()!=g.size())return false;
    const auto count=std::count_if(g.begin(),g.end(),[](const Node& n){return n.channel!=Channel::normal;});
    for(unsigned i=0;i<g.size();++i){
        if(g[i].channel==Channel::normal){if(ranks[i]!=-1)return false;continue;}
        if(ranks[i]<0||ranks[i]>=count)return false;
        for(auto e:g[i].edges)if(g[e.dest].channel!=Channel::normal&&ranks[i]<=ranks[e.dest])return false;
    }
    return true;
}
static std::optional<std::vector<int>> generate_ranks(const Graph& g){
    if(!verify(g))return std::nullopt;
    std::vector<unsigned> degree(g.size()),order;
    std::vector<int> ranks(g.size(),-1);
    for(unsigned i=0;i<g.size();++i)if(g[i].channel!=Channel::normal){
        ranks[i]=0;for(auto e:g[i].edges)if(g[e.dest].channel!=Channel::normal)++degree[e.dest];
    }
    for(unsigned i=0;i<g.size();++i)if(ranks[i]>=0&&!degree[i])order.push_back(i);
    for(unsigned at=0;at<order.size();++at)for(auto e:g[order[at]].edges)
        if(ranks[e.dest]>=0&&!--degree[e.dest])order.push_back(e.dest);
    for(auto it=order.rbegin();it!=order.rend();++it)for(auto e:g[*it].edges)
        if(ranks[e.dest]>=0)ranks[*it]=std::max(ranks[*it],ranks[e.dest]+1);
    if(!check_ranks(g,ranks))return std::nullopt;
    return ranks;
}
static int rank_trace(){
    unsigned dags=0,accepted=0;
    for(unsigned mask=0;mask<65536;++mask){
        Graph g(6);g[0]={Channel::normal,0,{},{},Exit::none};g[5]={Channel::normal,0,{},{},Exit::ret};
        for(unsigned i=0;i<4;++i){
            g[0].edges.push_back({i+1,Event::emit_throw,1});
            g[i+1]={Channel::thrown,1,{},{},Exit::none};
            for(unsigned j=0;j<4;++j)if(mask&(1u<<(4*i+j)))g[i+1].edges.push_back({j+1,Event::keep,0});
            g[i+1].edges.push_back({5,Event::handle_throw,1});
        }
        auto r=generate_ranks(g);
        if(!r){std::printf("%u\tREJECT\n",mask);continue;}
        ++dags;std::printf("%u\t",mask);for(unsigned i=1;i<=4;++i)std::printf("%d",(*r)[i]);std::printf("\t");
        for(unsigned code=0;code<256;++code){
            std::vector<int> p(6,-1);for(unsigned i=0;i<4;++i)p[i+1]=(code>>(2*i))&3u;
            bool ok=check_ranks(g,p);accepted+=ok;std::putchar(ok?'1':'0');
        }
        std::putchar('\n');
    }
    need(dags==543&&accepted==7108);
    const Graph g{{Channel::normal,0,{},{{1,Event::emit_throw,1}},Exit::none},{Channel::thrown,1,{},{{2,Event::handle_throw,1}},Exit::none},{Channel::normal,0,{},{},Exit::ret}};
    need(check_ranks(g,{-1,0,-1}));need(!check_ranks(g,{-1,1,-1}));need(!check_ranks(g,{0,0,-1}));need(!check_ranks(g,{-1,-1,-1}));need(!check_ranks(g,{-1,0}));
    return 0;
}
// Fixed numeric node identities; validate old certificate and new graph first.
// This is a host-reference predicate, not an incremental compiler cache.
static std::optional<unsigned> reuse_ranks(const Graph& old,const std::vector<int>& ranks,const Graph& current){
    if(old.size()!=current.size()||!check_ranks(old,ranks)||!verify(current))return std::nullopt;
    for(unsigned i=0;i<old.size();++i)if((old[i].channel==Channel::normal)!=(current[i].channel==Channel::normal))return std::nullopt;
    unsigned checked=0;
    for(unsigned i=0;i<current.size();++i)if(ranks[i]>=0){
        for(auto e:current[i].edges)if(ranks[e.dest]>=0){
            auto unchanged=std::any_of(old[i].edges.begin(),old[i].edges.end(),[&](Edge p){return p.dest==e.dest;});
            if(!unchanged){++checked;if(ranks[i]<=ranks[e.dest])return std::nullopt;}
        }
    }
    return checked;
}
static Graph rank_graph(unsigned mask){
    Graph g(6);g[0]={Channel::normal,0,{},{},Exit::none};g[5]={Channel::normal,0,{},{},Exit::ret};
    for(unsigned i=0;i<4;++i){
        g[0].edges.push_back({i+1,Event::emit_throw,1});
        g[i+1]={Channel::thrown,1,{},{},Exit::none};
        for(unsigned j=0;j<4;++j)if(mask&(1u<<(4*i+j)))g[i+1].edges.push_back({j+1,Event::keep,0});
        g[i+1].edges.push_back({5,Event::handle_throw,1});
    }
    return g;
}
static int reuse_trace(){
    struct Case {unsigned mask;Graph graph;std::vector<int> ranks;};
    std::vector<Case> dags;
    for(unsigned m=0;m<65536;++m){auto g=rank_graph(m);auto r=generate_ranks(g);if(r)dags.push_back({m,std::move(g),std::move(*r)});}
    unsigned pairs=0,reused=0,deletion=0,added=0;
    for(const auto& a:dags)for(const auto& b:dags){
        auto result=reuse_ranks(a.graph,a.ranks,b.graph);
        need(result.has_value()==check_ranks(b.graph,a.ranks));++pairs;
        if(!(b.mask&~a.mask)){need(result.has_value());++deletion;}
        if(result){++reused;need(*result==static_cast<unsigned>(std::popcount(b.mask&~a.mask)));added+=*result;}
        std::printf("%u\t%u\t%d\t%d\n",a.mask,b.mask,result?1:0,result?static_cast<int>(*result):-1);
    }
    need(pairs==294849&&reused==21857&&deletion==9449&&added==15888);
    auto g=rank_graph(0);auto ranks=generate_ranks(g);need(ranks.has_value());
    auto invalid=*ranks;invalid[1]=4;need(!reuse_ranks(g,invalid,g));
    auto normal=g;normal[0].edges[0].event=Event::keep;normal[0].edges[0].tag=0;normal[1]={Channel::normal,0,{},{},Exit::ret};
    need(verify(normal));need(!reuse_ranks(g,*ranks,normal));
    need(!reuse_ranks(g,*ranks,rank_graph(1)));
    return 0;
}
int main(int argc,char** argv){
    if(argc==2&&std::string_view(argv[1])=="--reuse-trace")return reuse_trace();
    if(argc==2&&std::string_view(argv[1])=="--rank-trace")return rank_trace();
    const bool trace=argc==2&&std::string_view(argv[1])=="--trace";
    if(argc!=1&&!trace)return 2;
    constexpr std::array<std::array<unsigned,3>,6> orders{{{0,1,2},{0,2,1},{1,0,2},{1,2,0},{2,0,1},{2,1,0}}};
    unsigned cases=0,positive=0;
    auto check=[&](const Graph& g,bool expected,const std::string& id){const bool actual=verify(g);need(actual==expected);++cases;positive+=actual;if(trace)std::printf("%s\t%d\n",id.c_str(),actual);};
    for(auto ch:{Channel::thrown,Channel::raised})for(auto a:orders)for(auto d:orders)for(unsigned split=0;split<=3;++split)for(unsigned emit:{1u,2u,3u,0u})for(unsigned handle:{1u,2u,3u,0u}){
        check({{Channel::normal,0,ops(a,Op::acquire),{{1,ch==Channel::thrown?Event::emit_throw:Event::emit_raise,emit}},Exit::none},
            {ch,emit,ops(d,Op::consume,0,split),{{2,Event::keep,0}},Exit::none},
            {ch,emit,ops(d,Op::consume,split),{{3,ch==Channel::thrown?Event::handle_throw:Event::handle_raise,handle}},Exit::none},
            {Channel::normal,0,{},{},Exit::ret}},emit<=2&&emit>0&&emit==handle&&reverse_of(a,d),
            std::string("E\t")+(ch==Channel::thrown?"THROW":"RAISE")+"\t"+key(a)+"\t"+key(d)+"\t"+std::to_string(split)+"\t"+std::to_string(emit)+"\t"+std::to_string(handle));
    }
    for(auto a:orders)for(auto b:orders)for(auto d:orders)for(unsigned tag:{1u,2u}){
        check({{Channel::normal,0,{},{{1,Event::keep,0},{2,Event::keep,0}},Exit::none},
            {Channel::normal,0,ops(a,Op::acquire),{{3,Event::emit_throw,tag}},Exit::none},
            {Channel::normal,0,ops(b,Op::acquire),{{3,Event::emit_throw,tag}},Exit::none},
            {Channel::thrown,tag,ops(d,Op::consume),{{4,Event::handle_throw,tag}},Exit::none},
            {Channel::normal,0,{},{},Exit::ret}},a==b&&reverse_of(a,d),"J\t"+key(a)+"\t"+key(b)+"\t"+key(d)+"\t"+std::to_string(tag));
    }
    for(auto ch:{Channel::panic,Channel::cancel})for(auto a:orders)for(auto d:orders){
        check({{Channel::normal,0,ops(a,Op::acquire),{{1,ch==Channel::panic?Event::panic:Event::cancel,0}},Exit::none},
            {ch,0,ops(d,Op::consume),{},ch==Channel::panic?Exit::panicked:Exit::cancelled}},reverse_of(a,d),std::string("T\t")+(ch==Channel::panic?"PANIC":"CANCEL")+"\t"+key(a)+"\t"+key(d));
    }
    need(cases==5112&&positive==120);
    const Node terminal{Channel::normal,0,{},{},Exit::ret};
    // Normal loop is admissible, while a pending error loop is not.
    need(verify({{Channel::normal,0,{},{{0,Event::keep,0},{1,Event::keep,0}},Exit::none},terminal}));
    need(!verify({{Channel::normal,0,{},{{1,Event::emit_throw,1}},Exit::none},{Channel::thrown,1,{},{{1,Event::keep,0},{2,Event::handle_throw,1}},Exit::none},terminal}));
    need(!verify({{Channel::normal,0,{},{{1,Event::emit_raise,1}},Exit::none},{Channel::raised,1,{},{},Exit::ret}}));
    need(!verify({{Channel::normal,0,{},{{1,Event::keep,0},{1,Event::keep,0}},Exit::none},terminal}));
    need(!verify({{Channel::normal,0,{},{{1,Event::keep,0}},Exit::none}}));
    need(!verify({terminal,terminal}));
    need(!verify({{Channel::normal,0,{{Op::acquire,0}},{},Exit::ret}}));
    need(!verify({{Channel::normal,0,{{Op::use,0}},{},Exit::ret}}));
    need(!verify({{Channel::normal,0,{{Op::acquire,256}},{},Exit::ret}}));
    need(!verify({{Channel::normal,0,{},{{1,Event::emit_throw,1}},Exit::none},{Channel::thrown,1,{},{{2,Event::keep,0}},Exit::none},{Channel::thrown,2,{},{{3,Event::handle_throw,2}},Exit::none},terminal}));
    if(!trace)std::printf("CBC_NATIVE_UNIFIED_PASS cases=%u positive=%u negative=%u controls=10\n",cases,positive,cases-positive);
}
