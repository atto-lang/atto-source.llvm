#include "oreslang/types/InvertedOwnerScalarLlvmV1.hpp"
#include <array>
#include <cstring>
#include <stdexcept>
#include <utility>
namespace {
using namespace oreslang::dop;
using O=mir::InvertedPhysicalOwnerV1;
using K=mir::InvertedOwnerAccessKindV1;
void check(bool x){if(!x)throw std::runtime_error("owner scalar check failed");}
template<class E,class F>void reject(F f){try{f();}catch(const E&){return;}throw std::runtime_error("missing rejection");}
void run(physical_v1::LayoutKind kind,std::uint32_t lanes,std::vector<std::vector<std::uint32_t>> groups={}){
    oreslang::InvertedStructDecl d;d.name="Particle";
    d.fields={{"id",oreslang::InvertedScalarKind::I64,true,0},{"enabled",oreslang::InvertedScalarKind::Bool,true,0},{"weight",oreslang::InvertedScalarKind::F64,true,0}};
    O o(mir::hir::Layout::from_decl(d),5,kind,lanes,std::move(groups));
    for(std::size_t r=0;r<5;++r)check(o.append_zeroed_row()==r);
    reject<std::invalid_argument>([&]{(void)o.issue(0,"id",static_cast<K>(99));});
    const std::array<std::uint64_t,5> fp{{0,0x8000000000000000ULL,0x7ff8000000001234ULL,0x7ff0000000000000ULL,1}};
    for(std::size_t r=0;r<5;++r){
        {auto w=o.issue(r,"id",K::Write);mir::store_owner_scalar_llvm_v1(w,0x8000000000000000ULL+r);}
        {auto w=o.issue(r,"weight",K::Write);mir::store_owner_scalar_llvm_v1(w,fp[r]);}
        {auto w=o.issue(r,"enabled",K::Write);mir::store_owner_scalar_llvm_v1(w,r%2);
         reject<std::invalid_argument>([&]{mir::store_owner_scalar_llvm_v1(w,2);});
         check(mir::load_owner_scalar_llvm_v1(w)==r%2);}
    }
    for(std::size_t r=0;r<5;++r){
        auto id=o.issue(r,"id",K::Read);auto weight=o.issue(r,"weight",K::Read);auto enabled=o.issue(r,"enabled",K::Read);
        check(mir::load_owner_scalar_llvm_v1(id)==0x8000000000000000ULL+r);
        check(mir::load_owner_scalar_llvm_v1(weight)==fp[r]);
        check(mir::load_owner_scalar_llvm_v1(enabled)==r%2);
        std::uint64_t raw=0;std::memcpy(&raw,weight.read_cell(),8);check(raw==fp[r]);
        reject<std::logic_error>([&]{mir::store_owner_scalar_llvm_v1(id,0);});
        auto moved=std::move(id);
        reject<std::logic_error>([&]{(void)mir::load_owner_scalar_llvm_v1(id);});
        check(mir::load_owner_scalar_llvm_v1(moved)==0x8000000000000000ULL+r);
    }
}
}
int main(){
    using L=oreslang::dop::physical_v1::LayoutKind;
    run(L::aos,1);run(L::soa,1);run(L::aosoa,4);run(L::soaos,1,{{0,2},{1}});
}
