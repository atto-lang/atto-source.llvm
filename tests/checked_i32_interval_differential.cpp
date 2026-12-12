#include "oreslang/backend/CheckedI32Interval.hpp"
#include <array>
#include <iostream>
#include <stdexcept>
using namespace oreslang::checked_i32_interval;
constexpr std::array ops={Compare::Lt,Compare::Le,Compare::Gt,Compare::Ge,Compare::Eq,Compare::Ne};
static bool holds(std::int64_t x,std::int64_t k,Compare op) {
    switch(op) {
        case Compare::Lt:return x<k;
        case Compare::Le:return x<=k;
        case Compare::Gt:return x>k;
        case Compare::Ge:return x>=k;
        case Compare::Eq:return x==k;
        case Compare::Ne:return x!=k;
    }
    throw std::runtime_error("unknown oracle predicate");
}
static void require(bool v) {if(!v)throw std::runtime_error("interval differential mismatch");}
int main() {
    std::int64_t configs=0,points=0,selected=0,bottom=0,conservative=0;
    for(std::int64_t lo=-4;lo<=4;++lo)for(auto hi=lo;hi<=4;++hi)
        for(std::int64_t k=-5;k<=5;++k)for(std::int64_t j=-5;j<=5;++j)
            for(auto p:ops)for(auto q:ops) {
                auto r=restrict({lo,hi},p,k);
                if(r)r=restrict(*r,q,j);
                std::int64_t concrete=0;
                for(auto x=lo;x<=hi;++x) {
                    ++points;
                    const bool inside=r&&r->lo<=x&&x<=r->hi;
                    if(holds(x,k,p)&&holds(x,j,q)) {++selected;++concrete;require(inside);}
                    else if(inside)++conservative;
                }
                if(r)require(lo<=r->lo&&r->lo<=r->hi&&r->hi<=hi);
                else {require(concrete==0);++bottom;}
                ++configs;
            }
    require(configs==196020&&points==718740&&selected==179685&&bottom==121735&&conservative==5152);
    std::cout<<"LLVM_I32_INTERVAL_COMPOSITION_PASS configurations="<<configs<<" points="<<points
        <<" selected="<<selected<<" bottom="<<bottom<<" conservative="<<conservative<<'\n';
    const std::array<std::array<std::int64_t,9>,2> domains={{{-4,-3,-2,-1,0,1,2,3,4},
        {min,min+1,-46341,-1,0,1,46341,max-1,max}}};
    std::int64_t count=0;
    for(const auto& values:domains)for(std::size_t i=0;i<values.size();++i)
        for(auto j=i;j<values.size();++j)for(std::size_t k=0;k<values.size();++k)
            for(auto l=k;l<values.size();++l)for(auto op:ops) {
                bool expected=false;
                for(auto x=i;x<=j;++x)for(auto y=k;y<=l;++y)
                    if(holds(values[x],values[y],op))expected=true;
                require(possible(op,{values[i],values[j]},{values[k],values[l]})==expected);
                ++count;
            }
    require(count==24300);
    std::cout<<"LLVM_I32_CARTESIAN_FEASIBILITY_PASS configurations="<<count<<'\n';
}
