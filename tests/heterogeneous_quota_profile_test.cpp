#include "oreslang/runtime/DopHeterogeneousLayout.hpp"
#include <algorithm>
#include <iostream>
using namespace oreslang::dop;
using K=HeterogeneousLayout;
using Q=QuotaProfile;
using Groups=std::vector<std::vector<std::uint32_t>>;
void require(bool ok){if(!ok)throw std::runtime_error("quota profile mismatch");}
int main(){
    std::size_t cases=0,decisions=0,addresses=0,gaps=0;
    const auto max=std::numeric_limits<std::uint64_t>::max();
    const auto check=[&](K kind,std::uint64_t rows,const std::vector<FieldSpec>& f,std::uint32_t lanes,const Groups& groups){
        HeterogeneousPlan base(kind,rows,f,lanes,groups);
        auto extent=base.physical_bytes(),reserved=extent;
        auto a=base.allocation_alignment();while(reserved%a)++reserved;
        require(base.quota_profile()==Q::Occupied&&base.charged_bytes()==extent);
        if(reserved!=extent)++gaps;
        for(auto quota:std::vector<std::uint64_t>{extent?extent-1:0,extent,reserved?reserved-1:0,reserved,max})for(auto profile:{Q::Occupied,Q::AlignedReservation}){
            auto charge=profile==Q::Occupied?extent:reserved;
            bool admitted=false;
            try{
                HeterogeneousPlan p(kind,rows,f,lanes,groups,max,quota,profile);
                admitted=true;require(p.charged_bytes()==charge&&p.physical_bytes()==extent&&p.quota_profile()==profile);
                for(std::uint64_t r=0;r<rows;++r)for(std::uint32_t j=0;j<f.size();++j){require(p.absolute_address(r,j)==base.absolute_address(r,j));++addresses;}
            }catch(const std::length_error&){}
            require(admitted==(quota>=charge));++decisions;
        }
        ++cases;
    };
    for(std::uint32_t a=1;a<=4096;a*=2)for(std::uint32_t b=1;b<=4096;b*=2)for(std::uint64_t n:{0,1,3,9,33}){
        const std::vector<FieldSpec> f{{std::min(a,2u),a},{std::min(b,4u),b},{1,1}};
        check(K::AoS,n,f,1,{});check(K::SoA,n,f,1,{});
        for(std::uint32_t w=1;w<=1024;w*=2)check(K::AoSoA,n,f,w,{});
        check(K::SoAoS,n,f,1,{{2,0},{1}});check(K::SoAoS,n,f,1,{{0},{1,2}});
    }
    HeterogeneousPlan limit(K::SoA,max/17,{{8,8},{4,4},{4,4},{1,1}});
    require(limit.charged_bytes()==max);
    bool denied=false;try{(void)HeterogeneousPlan(K::SoA,max/17,{{8,8},{4,4},{4,4},{1,1}},1,{},max,max,Q::AlignedReservation);}catch(const std::length_error&){denied=true;}require(denied);
    denied=false;try{(void)HeterogeneousPlan(K::AoS,0,{{1,1}},1,{},max,max,static_cast<Q>(99));}catch(const std::invalid_argument&){denied=true;}require(denied);
    denied=false;try{(void)HeterogeneousPlan(K::SoA,2,{{8,8},{1,1}},1,{},15,max,Q::AlignedReservation);}catch(const std::length_error&){denied=true;}require(denied);
    require(cases==12675&&decisions==126750);
    std::cout<<"LLVM_QUOTA_PROFILE_PASS cases="<<cases<<" decisions="<<decisions<<" addresses="<<addresses<<" gaps="<<gaps<<'\n';
}
