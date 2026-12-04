#include "atto/index_loan_ranges_v1.hpp"
#include <array>
#include <cstdlib>
#include <iostream>
#include <limits>
using U=std::uint64_t;
using Layout=atto::compiler::IndexLoanLayoutV1;
static void require(bool b){if(!b)std::abort();}
int main(){
    U layouts=0,cases=0,separated=0,byte_pairs=0;
    for(U n=1;n<=5;++n)for(U s=1;s<=5;++s)for(U o=0;o<s;++o)for(U w=1;w<=s-o;++w){
        auto a=Layout::create(3,n,s,o,w);require(a.has_value());++layouts;
        for(U lo=0;lo<n;++lo)for(U hi=lo+1;hi<=n;++hi)
        for(U l=0;l<n;++l)for(U h=l+1;h<=n;++h){
            bool overlap=false;
            for(U i=lo;i<hi;++i)for(U j=l;j<h;++j){
                U x=3+i*s+o,y=3+j*s+o;
                require(a->field_bytes(i)==std::make_pair(x,x+w));
                require(a->field_bytes(j)==std::make_pair(y,y+w));
                for(U p=x;p<x+w;++p)for(U q=y;q<y+w;++q){++byte_pairs;overlap|=p==q;}
            }
            auto d=a->ranges_disjoint(lo,hi,l,h);require(d.has_value()&&*d==!overlap);
            ++cases;separated+=*d;
        }
    }
    constexpr U cap=U{1}<<32,max=std::numeric_limits<U>::max();
    for(auto v:std::array<std::array<U,5>,10>{{{0,0,1,0,1},{0,1,0,0,1},{0,1,1,0,0},
        {0,1,1,1,1},{0,1,1,max,2},{0,max,2,0,1},{max,1,1,0,1},{cap-1,1,2,0,1},
        {cap,1,1,0,1},{0,1,2,0,3}}})require(!Layout::create(v[0],v[1],v[2],v[3],v[4]));
    auto a=Layout::create(cap-6,2,3,1,2);require(a.has_value());
    require(a->field_bytes(1)==std::make_pair(cap-2,cap));require(!a->field_bytes(2));
    for(auto r:std::array<std::pair<U,U>,4>{{{0,0},{2,1},{0,3},{max,max}}}){
        require(!a->ranges_disjoint(0,1,r.first,r.second));require(!a->ranges_disjoint(r.first,r.second,0,1));
    }
    require(a->ranges_disjoint(0,1,1,2)==true);require(a->ranges_disjoint(0,1,0,1)==false);
    auto full=Layout::create(0,cap,1,0,1);require(full.has_value());
    require(full->field_bytes(cap-1)==std::make_pair(cap-1,cap));require(!full->field_bytes(cap));
    require(layouts==175&&cases==12985&&separated==3920&&byte_pairs==317044);
    std::cout<<"layouts="<<layouts<<" cases="<<cases<<" separated="<<separated<<" bytePairs="<<byte_pairs<<'\n';
}
