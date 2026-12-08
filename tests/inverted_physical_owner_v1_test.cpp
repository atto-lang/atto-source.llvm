#include "oreslang/types/InvertedPhysicalOwnerV1.hpp"
#include <cstdint>
#include <cstring>
#include <memory>
#include <optional>
#include <stdexcept>
#include <utility>
namespace {
void check(bool b,const char*m){if(!b)throw std::runtime_error(m);}
template<class E,class F>void rejects(F&&f,const char*m){try{f();}catch(const E&){return;}throw std::runtime_error(m);}
oreslang::InvertedStructDecl decl(){oreslang::InvertedStructDecl d;d.name="Particle";
 d.fields={{"id",oreslang::InvertedScalarKind::I64,true,0},{"enabled",oreslang::InvertedScalarKind::Bool,true,0},{"weight",oreslang::InvertedScalarKind::F64,true,0}};return d;}
void exercise(oreslang::dop::physical_v1::LayoutKind kind,std::uint32_t lanes,std::vector<std::vector<std::uint32_t>>groups={}){
 using namespace oreslang::dop;using O=mir::InvertedPhysicalOwnerV1;O o(hir::Layout::from_decl(decl()),5,kind,lanes,std::move(groups));
 check(o.capacity()==5&&o.length()==0,"initial geometry");
 rejects<std::out_of_range>([&]{(void)o.issue(0,"id",mir::InvertedOwnerAccessKindV1::Read);},"uninitialized row admitted");
 for(std::size_t i=0;i<5;++i)check(o.append_zeroed_row()==i,"append index");
 const std::int64_t id=-9223372036854770000LL;
 {auto w=o.issue(3,"id",mir::InvertedOwnerAccessKindV1::Write);check(w.owner_id()==o.owner_id()&&w.generation()==o.generation(),"lease identity");
  check(w.offset()==o.cell_offset(3,"id"),"offset mismatch");std::memcpy(w.write_cell(),&id,8);
  rejects<std::logic_error>([&]{(void)o.issue(0,"weight",mir::InvertedOwnerAccessKindV1::Read);},"read during writer");
  rejects<std::logic_error>([&]{(void)o.append_zeroed_row();},"append during lease");
  auto moved=std::move(w);check(!w.active()&&moved.active(),"move invalidation");
  rejects<std::logic_error>([&]{(void)w.write_cell();},"moved-from lease exposed storage");}
 {auto r=o.issue(3,"id",mir::InvertedOwnerAccessKindV1::Read);std::int64_t got=0;std::memcpy(&got,r.read_cell(),8);check(got==id,"owner write/read mismatch");
  rejects<std::logic_error>([&]{(void)r.write_cell();},"read lease exposed mutable cell");}
 const std::uint64_t negzero=0x8000000000000000ULL;
 {auto w=o.issue(2,"weight",mir::InvertedOwnerAccessKindV1::Write);std::memcpy(w.write_cell(),&negzero,8);}
 {auto r=o.issue(2,"weight",mir::InvertedOwnerAccessKindV1::Read);std::uint64_t got=0;std::memcpy(&got,r.read_cell(),8);check(got==negzero,"f64 bits lost");}
 rejects<std::out_of_range>([&]{(void)o.issue(5,"id",mir::InvertedOwnerAccessKindV1::Read);},"capacity row admitted");
 rejects<std::invalid_argument>([&]{(void)o.issue(0,"missing",mir::InvertedOwnerAccessKindV1::Read);},"unknown field admitted");
}}
void runtime_volume(){
 using namespace oreslang::dop;
 using O=mir::InvertedPhysicalOwnerV1;
 using K=mir::InvertedOwnerAccessKindV1;
 O o(hir::Layout::from_decl(decl()),8192,physical_v1::LayoutKind::aosoa,4);
 for(std::size_t i=0;i<8192;++i)check(o.append_zeroed_row()==i,"runtime append beyond compiler budget");
 const auto generation=o.generation();
 for(std::size_t i=0;i<16384;++i){
  {auto w=o.issue(i%8192,"id",K::Write);std::uint64_t v=i;std::memcpy(w.write_cell(),&v,8);}
  {auto r=o.issue(i%8192,"id",K::Read);std::uint64_t v=0;std::memcpy(&v,r.read_cell(),8);check(v==i,"runtime volume payload");}
 }
 rejects<std::out_of_range>([&]{(void)o.append_zeroed_row();},"full owner append");
 check(o.length()==8192&&o.generation()==generation,"failed append mutated runtime rows");
}
int main(){runtime_volume();using L=oreslang::dop::physical_v1::LayoutKind;exercise(L::aos,1);exercise(L::soa,1);exercise(L::aosoa,4);exercise(L::soaos,1,{{0,2},{1}});
 using O=oreslang::dop::mir::InvertedPhysicalOwnerV1;std::optional<O::AccessLease>pinned;std::uint64_t id=0;
 {auto o=std::make_unique<O>(oreslang::dop::hir::Layout::from_decl(decl()),1,L::aos);o->append_zeroed_row();
  auto lease=o->issue(0,"id",oreslang::dop::mir::InvertedOwnerAccessKindV1::Write);id=lease.owner_id();std::int64_t v=314159;std::memcpy(lease.write_cell(),&v,8);
  pinned.emplace(std::move(lease));o.reset();}
 check(pinned->active()&&pinned->owner_id()==id,"owner destroyed before lease");
 std::int64_t got=0;std::memcpy(&got,pinned->write_cell(),8);check(got==314159,"lease failed to pin backing bytes");pinned.reset();return 0;}
