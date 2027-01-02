// Independent fixed-slot reference for the closed affine ownership ledger.
#include <array>
#include <bitset>
#include <cstdio>
#include <cstdlib>
#include <optional>
#include <string>
#include <string_view>
constexpr unsigned slots=256;
struct State {
    std::array<unsigned,slots+1> roots{};
    std::bitset<slots+1> dropped{};
    unsigned returned=0;
    int location(unsigned r)const{
        for(unsigned i=1;i<=slots;++i)if(roots[i]==r)return static_cast<int>(i);
        return returned==r?-2:dropped[r]?-1:0;
    }
    std::optional<State> apply(unsigned op,unsigned a,unsigned b)const{
        if(a<1||a>slots||b<1||b>slots||op>2||!roots[a])return std::nullopt;
        if(op==0&&(roots[b]||returned))return std::nullopt;
        if(op==2&&returned)return std::nullopt;
        State next=*this;unsigned root=roots[a];next.roots[a]=0;
        if(op==0)next.roots[b]=root;
        else if(op==1)next.dropped.set(root);
        else next.returned=root;
        return next;
    }
    bool finish(bool ret)const{
        for(auto r:roots)if(r)return false;
        return (returned!=0)==ret;
    }
};
static void need(bool b){if(!b)std::abort();}
static unsigned cases=0,accepted=0,terminals=0;
static bool trace=false;
static void walk(const State& s,unsigned depth,const std::string& path){
    for(unsigned ret=0;ret<2;++ret){bool ok=s.finish(ret!=0);++terminals;if(trace)std::printf("%s,F%u\t%d\n",path.c_str(),ret,ok);}
    if(!depth)return;
    for(unsigned op=0;op<3;++op)for(unsigned a=1;a<=3;++a)for(unsigned b=1;b<=(op==0?3u:1u);++b){
        auto next=s.apply(op,a,b);++cases;
        auto key=path+","+std::to_string(op)+std::to_string(a)+std::to_string(b);
        if(trace){if(next)std::printf("%s\t1\t%d,%d,%d\n",key.c_str(),next->location(1),next->location(2),next->location(3));else std::printf("%s\t0\n",key.c_str());}
        if(next){++accepted;walk(*next,depth-1,key);}
    }
}
int main(int argc,char**argv){
    trace=argc==2&&std::string_view(argv[1])=="--trace";need(argc==1||trace);
    for(unsigned mask=0;mask<8;++mask){State s;for(unsigned r=1;r<=3;++r)if(mask&(1u<<(r-1)))s.roots[r]=r;walk(s,5,std::to_string(mask));}
    need(cases==17850&&accepted==2934&&terminals==5884);
    State s;s.roots[256]=256;auto move=s.apply(0,256,1);need(move.has_value());auto ret=move->apply(2,1,1);need(ret&&ret->location(256)==-2&&s.location(256)==256);
    need(!s.apply(0,256,256));need(!s.apply(0,256,0));need(!s.apply(1,0,1));
    if(!trace)std::printf("CBC_NATIVE_TRANSFER_PASS transitions=%u accepted=%u terminals=%u controls=4\n",cases,accepted,terminals);
}
