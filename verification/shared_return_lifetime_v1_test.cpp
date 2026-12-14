#include "atto/shared_return_lifetime_v1.hpp"
#include <cstdlib>
#include <iostream>
using namespace atto::compiler;
using Mask=std::vector<std::uint64_t>;
using Status=SharedReturnStatusV1;
static void require(bool x){if(!x)std::abort();}
static bool bit(int v,int i){return (v&(1<<i))!=0;}

static void full_width(){
    std::vector<int> slots;
    std::vector<LifetimeEdgeV1> chain,reverse,cut,dense;
    for(int i=0;i<64;i++)slots.push_back(i);
    for(int i=0;i<63;i++){chain.push_back({i,i+1});if(i!=31)cut.push_back({i,i+1});}
    reverse.assign(chain.rbegin(),chain.rend());
    const std::uint64_t full=~std::uint64_t{0};
    const Mask zero(64,0);
    Mask allowed(64,full);
    int cases=0;
    for(int p=0;p<64;p++){
        const auto uses=std::uint64_t{1}<<p;
        for(const auto* edges:{&chain,&reverse}){
            const auto a=instantiate_shared_return_v1(64,64,slots,63,slots,*edges,zero,allowed,uses);
            require(a.status==Status::accepted&&a.origin_slots==full&&a.regions==Mask(64,uses));++cases;
        }
        const auto b=instantiate_shared_return_v1(64,64,slots,63,slots,cut,zero,allowed,uses);
        require(b.status==Status::unproven_origin&&b.origin_slots==0&&b.regions.empty());++cases;
        allowed[0]=full^uses;
        const auto c=instantiate_shared_return_v1(64,64,slots,63,slots,chain,zero,allowed,uses);
        require(c.status==Status::infeasible&&c.origin_slots==0&&c.regions.empty());++cases;
        allowed[0]=full;
    }
    for(int i=0;i<64;i++)for(int j=0;j<64;j++)dense.push_back({i,j});
    require(dense.size()==4096);
    const auto a=instantiate_shared_return_v1(64,64,slots,63,slots,dense,zero,allowed,full);
    require(a.status==Status::accepted&&a.origin_slots==full&&a.regions==allowed);++cases;
    dense.push_back({0,0});auto duplicate=slots;duplicate[63]=0;
    try{(void)instantiate_shared_return_v1(64,64,slots,63,slots,dense,zero,allowed,full);std::abort();}catch(const std::invalid_argument&){++cases;}
    try{(void)instantiate_shared_return_v1(64,64,slots,63,duplicate,chain,zero,allowed,full);std::abort();}catch(const std::invalid_argument&){++cases;}
    require(cases==259);
    std::cout<<"SHARED_RETURN_FULL_WIDTH_PASS cases=259 accepted=129 unproven=64 infeasible=64 malformed=2\n";
}
int main(){
    full_width();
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
