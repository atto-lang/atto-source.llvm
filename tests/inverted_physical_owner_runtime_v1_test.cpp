#include "oreslang/types/InvertedPhysicalOwnerV1.hpp"
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <new>
#include <stdexcept>
#include <type_traits>
namespace {
constexpr std::size_t budget=16u*1024u*1024u;
thread_local bool observe=false, fail_payload=false, forbid_alloc=false;
thread_local std::size_t payloads=0;
}
[[gnu::noinline]] void* operator new(std::size_t n){
 if(observe&&n>=budget){++payloads;if(fail_payload)throw std::bad_alloc();}
 if(forbid_alloc)throw std::bad_alloc();
 if(auto p=std::malloc(n?n:1))return p;
 throw std::bad_alloc();
}
[[gnu::noinline]] void operator delete(void* p)noexcept{std::free(p);}
[[gnu::noinline]] void operator delete(void* p,std::size_t)noexcept{std::free(p);}
namespace {
using O=oreslang::dop::mir::InvertedPhysicalOwnerV1;
using K=oreslang::dop::mir::InvertedOwnerAccessKindV1;
using L=oreslang::dop::physical_v1::LayoutKind;
using H=oreslang::dop::hir::Layout;
void check(bool b,const char*m){if(!b)throw std::runtime_error(m);}
template<class E,class F>void rejects(F f){try{f();}catch(const E&){return;}throw std::runtime_error("expected rejection");}
H schema(bool padded=false,bool writable=true){
 oreslang::InvertedStructDecl d;d.name="Row";
 d.fields={{"id",oreslang::InvertedScalarKind::I64,writable,0}};
 if(padded)d.fields.push_back({"flag",oreslang::InvertedScalarKind::Bool,true,0});
 return H::from_decl(d);
}
void long_lived(){
 O owner(schema(),8192,L::aos);
 forbid_alloc=true;
 for(std::size_t i=0;i<8192;++i)check(owner.append_zeroed_row()==i,"append order");
 for(std::uint64_t i=0;i<100000;++i){
  auto row=i%8192;
  {auto w=owner.issue(row,"id",K::Write);std::memcpy(w.write_cell(),&i,8);}
  {auto r=owner.issue(row,"id",K::Read);std::uint64_t got=0;std::memcpy(&got,r.read_cell(),8);check(got==i,"payload mismatch");}
 }
 forbid_alloc=false;
 auto g=owner.generation();rejects<std::out_of_range>([&]{(void)owner.append_zeroed_row();});
 check(owner.generation()==g&&owner.length()==8192,"failed append mutated state");
 O immutable(schema(false,false),1,L::aos);immutable.append_zeroed_row();
 rejects<std::logic_error>([&]{(void)immutable.issue(0,"id",K::Write);});
 auto r=immutable.issue(0,"id",K::Read);std::uint64_t zero=1;std::memcpy(&zero,r.read_cell(),8);check(zero==0,"immutable initial value");
 // Preserve the compiler-only trace ceiling.
 oreslang::dop::hir::LinearPlan plan(schema(),8192);
 for(unsigned i=0;i<4095;++i)plan.push(1);
 rejects<std::overflow_error>([&]{plan.push(1);});
 check(plan.length()==4095,"compiler budget failure mutated length");
}
void budget_edges(){
 for(auto kind:{L::aos,L::soa,L::aosoa,L::soaos}){
  const unsigned lanes=kind==L::aosoa?4:1;
  const std::vector<std::vector<std::uint32_t>> groups=kind==L::soaos?std::vector<std::vector<std::uint32_t>>{{0}}:std::vector<std::vector<std::uint32_t>>{};
  observe=true;payloads=0;
  {O exact(schema(),budget/8,kind,lanes,groups);check(exact.byte_extent()==budget,"exact budget denied");check(payloads==1,"unexpected payload allocations");}
  payloads=0;
  rejects<std::overflow_error>([&]{O too_big(schema(),budget/8+1,kind,lanes,groups);});
  check(payloads==0,"over-budget payload allocated");
  observe=false;
 }
 // Packed size fits, but aligned AoS stride exceeds physical budget.
 observe=true;payloads=0;
 rejects<std::length_error>([&]{O padded(schema(true),budget/9,L::aos);});
 check(payloads==0,"physical quota exceeded before rejection");
 // Fail the actual payload allocation, then construct a fresh valid owner.
 fail_payload=true;payloads=0;
 rejects<std::bad_alloc>([&]{O fail(schema(),budget/8,L::aos);});
 check(payloads==1,"allocation failure not injected");
 fail_payload=false;payloads=0;
 {O retry(schema(),budget/8,L::aos);check(retry.byte_extent()==budget&&payloads==1,"allocation recovery failed");}
 observe=false;
}
}
int main(){long_lived();budget_edges();std::cout<<"INVERTED_OWNER_RUNTIME_PASS appends=8192 admissions=200000 layouts=4 allocation_failure=1\n";}
