#include "atto/shared_return_lifetime_v1.hpp"
#include <cstdlib>
#include <iostream>
using namespace atto::compiler;
using Mask=std::vector<std::uint64_t>;
using Status=SharedReturnStatusV1;
static void require(bool x){if(!x)std::abort();}
static bool bit(int v,int i){return (v&(1<<i))!=0;}
int main(){
    const std::vector<LifetimeEdgeV1> pairs{{0,1},{0,2},{1,0},{1,2},{2,0},{2,1}};
    const std::vector<std::vector<int>> origin_sets{{0},{1},{0,1}};
    std::uint64_t cases=0,accepted=0,infeasible=0,unproven=0,coincident=0;
    for(int graph=0;graph<64;graph++){
        std::vector<LifetimeEdgeV1> edges;
        for(int i=0;i<6;i++)if(graph&(1<<i))edges.push_back(pairs[i]);
        std::vector<int> candidates;
        for(int v=0;v<8;v++){
            bool ok=true;for(auto e:edges)ok &= !bit(v,e[1])||bit(v,e[0]);
            if(ok)candidates.push_back(v);
        }
        for(int a=0;a<3;a++)for(int b=0;b<3;b++)for(int result=0;result<3;result++){
            const std::vector<int> inputs{a,b};
            for(const auto& origins:origin_sets){
                bool universal=true;
                for(int i:origins)for(int v:candidates)universal &= !bit(v,result)||bit(v,inputs[i]);
                for(int points=1;points<=2;points++){
                    const std::uint64_t range=1ULL<<points,lowers=points==1?range:1;
                    for(std::uint64_t u=0;u<range;u++)for(std::uint64_t w=0;w<range;w++)for(std::uint64_t uses=0;uses<range;uses++)
                    for(std::uint64_t r=0;r<lowers;r++)for(std::uint64_t s=0;s<lowers;s++){
                        const Mask lo{r,s},up{u,w};
                        auto actual=instantiate_shared_return_v1(points,3,inputs,result,origins,edges,lo,up,uses);
                        ++cases;
                        if(!universal){
                            ++unproven;if(u==w&&r==s)++coincident;
                            require(actual.status==Status::unproven_origin&&actual.regions.empty()&&actual.origin_slots==0);
                            continue;
                        }
                        Mask expected(3);bool possible=true;
                        for(int p=0;p<points;p++){
                            const auto m=1ULL<<p;int intersection=7;bool any=false;
                            for(int v:candidates){
                                bool ok=!(uses&m)||bit(v,result);
                                for(int i=0;i<2;i++){bool live=bit(v,inputs[i]);ok &= (!(lo[i]&m)||live)&&(!live||(up[i]&m));}
                                if(ok){any=true;intersection&=v;}
                            }
                            if(!any){possible=false;break;}
                            for(int i=0;i<3;i++)if(bit(intersection,i))expected[i]|=m;
                        }
                        if(possible){
                            ++accepted;std::uint64_t slots=0;for(int i:origins)slots|=1ULL<<i;
                            require(actual.status==Status::accepted&&actual.regions==expected&&actual.origin_slots==slots);
                        }else{
                            ++infeasible;require(actual.status==Status::infeasible&&actual.regions.empty()&&actual.origin_slots==0);
                        }
                    }
                }
            }
        }
    }
    require(cases==497664&&accepted==139320&&infeasible==215496&&unproven==142848&&coincident==35712);
    const auto high=1ULL<<63;
    const auto full=instantiate_shared_return_v1(64,2,{0},1,{0},{{0,1}},{high},{high},high);
    require(full.status==Status::accepted&&full.regions==Mask{high,high}&&full.origin_slots==1);
    int malformed=0;
    try{(void)instantiate_shared_return_v1(1,2,{1,1},0,{0,0},{},{0,0},{1,1},0);}catch(const std::invalid_argument&){++malformed;}
    try{(void)instantiate_shared_return_v1(1,2,{1,1},0,{1,1},{},{0,0},{1,1},0);}catch(const std::invalid_argument&){++malformed;}
    try{(void)instantiate_shared_return_v1(65,2,{0},1,{0},{},{0},{1},0);}catch(const std::invalid_argument&){++malformed;}
    require(malformed==3);
    std::cout<<"shared-return cases="<<cases<<" accepted="<<accepted<<" infeasible="<<infeasible<<" unproven="<<unproven<<" coincident-mask-denials="<<coincident<<'\n';
}
