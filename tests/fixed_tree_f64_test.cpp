#include "oreslang/runtime/FixedTreeF64Reduction.hpp"
#include <cmath>
#include <cstring>
#include <iostream>
#include <cstdint>
using atto::compute::fixed_tree_sum;
void require(bool ok){if(!ok)throw std::runtime_error("fixed-tree mismatch");}
std::uint64_t bits(double v){std::uint64_t b;std::memcpy(&b,&v,8);return b;}
bool same(double a,double b){return (std::isnan(a)&&std::isnan(b))||bits(a)==bits(b);}
double reference(const std::vector<double>& v,std::size_t lo,std::size_t hi){
    const auto n=hi-lo;
    if(n==0)return 0.0;
    if(n==1)return v[lo];
    std::size_t cut=1;while(cut*2<n)cut*=2;
    return reference(v,lo,lo+cut)+reference(v,lo+cut,hi);
}
int main(){
    const auto max=std::numeric_limits<double>::max(), tiny=std::numeric_limits<double>::denorm_min(), inf=std::numeric_limits<double>::infinity();
    const std::vector<double> pool{0,-0.0,1,-1,1e16,-1e16,tiny,-tiny,max,-max,inf,-inf,std::numeric_limits<double>::quiet_NaN(),0.1,-0.1};
    std::size_t checks=0;
    for(unsigned n:{0u,1u,2u,3u,5u,7u,8u,9u,17u,33u,65u,129u})for(unsigned seed=0;seed<12;++seed){
        std::vector<double> input(n);for(unsigned i=0;i<n;++i)input[i]=pool[(i*i+3*i+seed*7)%pool.size()];
        const auto before=input;const auto expected=reference(input,0,n);
        for(unsigned w:{1u,2u,3u,4u,7u,8u,16u,32u}){require(same(fixed_tree_sum(input,w),expected));++checks;}
        for(unsigned i=0;i<n;++i)require(bits(input[i])==bits(before[i]));
    }
    require(same(fixed_tree_sum({-0.0,-0.0},7),-0.0));
    require(same(fixed_tree_sum({1e16,1,-1e16,1},4),0.0));
    require(same(fixed_tree_sum({tiny,tiny},2),2*tiny));
    for(auto w:{0u,257u}){bool denied=false;try{(void)fixed_tree_sum({1},w);}catch(const std::invalid_argument&){denied=true;}require(denied);}
    require(std::fesetround(FE_DOWNWARD)==0);
    bool denied=false;try{(void)fixed_tree_sum({1,2},2);}catch(const std::invalid_argument&){denied=true;}
    require(std::fesetround(FE_TONEAREST)==0&&denied);
    require(checks==1152);std::cout<<"FIXED_TREE_NATIVE_PASS checks="<<checks<<'\n';
}
