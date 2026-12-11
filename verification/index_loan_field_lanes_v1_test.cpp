#include "atto/index_loan_ranges_v1.hpp"
#include <cstdlib>
#include <iostream>
#include <limits>
#include <set>
using U=std::uint64_t;
using Layout=atto::compiler::IndexLoanLayoutV1;
static void require(bool b){if(!b)std::abort();}
int main(){
    U cases=0,separated=0;
    for(U n=1;n<=4;++n)for(U s=1;s<=5;++s)for(U o=0;o<s;++o)for(U w=1;w<=s-o;++w){
        auto a=Layout::create(3,n,s,o,w).value();
        for(U p=0;p<s;++p)for(U q=1;q<=s-p;++q)
        for(U lo=0;lo<n;++lo)for(U hi=lo+1;hi<=n;++hi)
        for(U l=0;l<n;++l)for(U h=l+1;h<=n;++h){
            std::set<U> bytes;
            for(U i=lo;i<hi;++i)for(U x=0;x<w;++x)bytes.insert(3+i*s+o+x);
            bool overlap=false;
            for(U j=l;j<h;++j)for(U x=0;x<q;++x)overlap|=bytes.count(3+j*s+p+x)!=0;
            auto actual=a.field_ranges_disjoint(lo,hi,p,q,l,h);
            require(actual.has_value()&&*actual==!overlap);++cases;separated+=*actual;
        }
    }
    auto a=Layout::create(0,2,4,0,2).value();
    require(!a.field_ranges_disjoint(0,1,0,0,1,2));
    require(!a.field_ranges_disjoint(0,1,4,1,1,2));
    require(!a.field_ranges_disjoint(0,1,std::numeric_limits<U>::max(),2,1,2));
    require(!a.field_ranges_disjoint(0,1,2,2,1,1));
    require(!a.field_ranges_disjoint(0,3,2,2,1,2));
    require(a.field_ranges_disjoint(0,2,2,2,0,2)==true);
    require(a.field_ranges_disjoint(0,2,1,2,0,2)==false);
    auto end=Layout::create((U{1}<<32)-4,1,4,0,2).value();
    require(end.field_ranges_disjoint(0,1,2,2,0,1)==true);
    require(cases==54166&&separated==27230);
    std::cout<<"cases="<<cases<<" separated="<<separated<<'\n';
}
