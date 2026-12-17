#include "temporal_identity_plan_v2.hpp"
#include <array>
#include <iostream>
#include <cstdlib>
using namespace atto::temporal;
using enum Op;
static void check(bool ok){if(!ok){std::cerr<<"assertion failed\n";std::abort();}}
template<class F> static void deny(F f){try{f();}catch(const std::invalid_argument&){return;}std::abort();}
static void controls(){
    auto a=plan(2,{{AcquireW,0,{{1,false}}},{AcquireR,1,{{2,false}}},{Release,0,{{3,false}}},{Read,1,{{4,false}}},{Write,0,{}}});
    check(a[3].omit&&!a[4].omit);
    auto b=plan(2,{{AcquireW,0,{{1,false},{2,true}}},{Read,0,{{3,false}}},{Pure,-1,{{3,false}}},{Write,0,{}}});
    check(b[1].omit&&!b[3].omit);
    auto c=plan(2,{{AcquireW,0,{{1,false}}},{Read,0,{{2,false},{2,true}}},{Read,0,{{1,false}}}});
    check(c[1].omit&&!c[2].omit);
    auto d=plan(2,{{AcquireW,0,{{1,false}}},{Read,0,{{2,false},{2,true}}},{Pure,-1,{{1,false}}}});
    check(!d[1].omit&&d[2].facts==0);
    auto w=plan(2,{{AcquireW,0,{{1,false}}},{Write,0,{{2,false},{2,true}}},{Read,0,{{1,false}}}});
    check(!w[1].omit&&!w[2].omit);
    auto h=plan(8,{{AcquireW,7,{{1,false}}},{Read,7,{}},{Write,7,{}}});
    check(h[1].facts==49152&&h[1].omit&&h[2].facts==-1&&!h[2].omit);
    deny([](){plan(0,{{Pure,-1,{}}});});deny([](){plan(9,{{Pure,-1,{}}});});
    deny([](){plan(2,{});});deny([](){plan(2,{{Read,2,{}}});});deny([](){plan(2,{{Unknown,0,{}}});});
    deny([](){plan(2,{{static_cast<Op>(99),-1,{}}});});deny([](){plan(2,{{Pure,-1,{{1,false}}}});});
    deny([](){plan(2,{{Pure,-1,{{0,false},{0,false}}}});});
}
int main(){
    controls();
    std::vector<Node> labels;
    for(auto op:{Read,Write,AcquireR,AcquireW,Release,Pure,Unknown,Suspend,Stop}){
        if(local(op)){labels.push_back({op,0,{}});labels.push_back({op,1,{}});}
        else labels.push_back({op,-1,{}});
    }
    long graphs=0,states=0,checks=0,omitted=0,retained=0,exceptionEdges=0;
    for(unsigned bits=0;bits<256;bits++){
        std::array<std::vector<Edge>,2> edges;
        for(std::size_t i=0;i<2;i++)for(std::size_t j=0;j<2;j++)for(unsigned k=0;k<2;k++)
            if(bits&(1u<<(4*i+2*j+k)))edges[i].push_back({j,k==1});
        for(const auto& a:labels)for(const auto& b:labels){
            std::vector<Node> nodes{{a.op,a.id,edges[0]},{b.op,b.id,edges[1]}};auto decisions=plan(2,nodes);graphs++;
            std::array<unsigned,18> q{};for(unsigned i=0;i<9;i++)q[i]=i;
            std::size_t tail=9;unsigned seen=511;
            for(std::size_t k=0;k<tail;k++){
                const auto v=q[k]/9,s=q[k]%9;const auto& x=nodes[v];
                const unsigned power=x.id==1?3u:1u,loan=(s/power)%3;states++;
                if(x.op==Read||x.op==Write){checks++;if(decisions[v].omit){omitted++;check(x.op==Read?loan>0:loan==2);}else retained++;}
                unsigned normal=1u<<s;
                switch(x.op){
                    case Read:if(loan==0)normal=0;break;
                    case Write:if(loan!=2)normal=0;break;
                    case AcquireR:normal=loan?0:1u<<(s+power);break;
                    case AcquireW:normal=loan?0:1u<<(s+2*power);break;
                    case Release:normal=1u<<(s-loan*power);break;
                    case Unknown:case Suspend:normal=511;break;
                    default:break;
                }
                for(const auto& e:edges[v]){
                    const unsigned values=e.exceptional?511u:normal;if(e.exceptional)exceptionEdges++;
                    for(unsigned z=0;z<9;z++)if(values&(1u<<z)){
                        const auto dest=static_cast<unsigned>(e.to)*9+z;
                        if(!(seen&(1u<<dest))){seen|=1u<<dest;q[tail++]=dest;}
                    }
                }
            }
        }
    }
    check(graphs==50176&&states==768384&&checks==218880&&omitted==1344&&retained==217536&&exceptionEdges==779328);
    std::cout<<"TEMPORAL_IDENTITY_V2_PASS graphs="<<graphs<<" states="<<states<<" checks="<<checks<<" omitted="<<omitted<<" retained="<<retained<<" exceptionEdges="<<exceptionEdges<<"\n";
}
