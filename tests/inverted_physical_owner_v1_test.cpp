#include "oreslang/types/InvertedPhysicalOwnerV1.hpp"
#include <cstdint>
#include <cstring>
#include <memory>
#include <optional>
#include <stdexcept>
#include <utility>
#include <atomic>
#include <thread>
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
}

void concurrent_close(oreslang::dop::physical_v1::LayoutKind kind,std::uint32_t lanes,std::vector<std::vector<std::uint32_t>>groups={}){
 using namespace oreslang::dop;using O=mir::InvertedPhysicalOwnerV1;using K=mir::InvertedOwnerAccessKindV1;
 for(unsigned iteration=0;iteration<32;++iteration){
  O o(hir::Layout::from_decl(decl()),2,kind,lanes,groups);
  o.append_zeroed_row();
  {auto w=o.issue(0,"id",K::Write);std::int64_t v=iteration;std::memcpy(w.write_cell(),&v,8);}
  auto pin=o.issue(0,"id",K::Read);
  const auto backing=o.retained_backing_capacity_bytes();check(backing>=o.byte_extent()&&backing>0,"initial backing");
  std::atomic<unsigned> ready{0};std::atomic<bool> start{false},done{false},failed{false};
  auto gate=[&]{ready.fetch_add(1);while(!start.load())std::this_thread::yield();};
  auto reader=[&]{gate();try{
   while(!done.load()){
    try {auto r=o.issue(0,"id",K::Read);std::int64_t value=-1;std::memcpy(&value,r.read_cell(),8);
     if(value!=static_cast<std::int64_t>(iteration))failed.store(true);}
    catch(const std::logic_error&){break;}
   }
  }catch(...){failed.store(true);}};
  std::thread r1(reader),r2(reader),c1([&]{gate();o.close();done.store(true);}),c2([&]{gate();o.close();});
  while(ready.load()!=4)std::this_thread::yield();
  start.store(true);r1.join();r2.join();c1.join();c2.join();
  check(!failed.load(),"concurrent close and read failed");
  check(o.owner_id()==0,"closed owner identity remained visible");
  check(o.active_lease_count()==1&&!o.quiescent(),"closed owner lost active accounting");
  check(o.retained_backing_capacity_bytes()==backing,"close reclaimed pinned backing");
  check(!o.close_if_quiescent()&&!o.close_if_lease_count(0),"live pin allowed early retirement");
  rejects<std::logic_error>([&]{(void)o.issue(0,"id",K::Read);},"post-close admission");
  rejects<std::logic_error>([&]{(void)o.append_zeroed_row();},"post-close append");
  rejects<std::logic_error>([&]{(void)o.length();},"post-close length");
  std::int64_t got=-1;std::memcpy(&got,pin.read_cell(),8);check(got==static_cast<std::int64_t>(iteration),"closed owner lost live pin");
  pin.release();o.close();
  pin.release();check(o.quiescent()&&o.active_lease_count()==0,"last pin retirement");
  check(o.retained_backing_capacity_bytes()==0,"last pin leaked backing capacity");
  check(o.close_if_quiescent()&&o.close_if_lease_count(0),"quiescent retirement failed");o.close();
 }
}

void backing_retirement(oreslang::dop::physical_v1::LayoutKind kind,std::uint32_t lanes,std::vector<std::vector<std::uint32_t>>groups={}){
 using namespace oreslang::dop;using O=mir::InvertedPhysicalOwnerV1;using K=mir::InvertedOwnerAccessKindV1;
 for(unsigned mode=0;mode<4;++mode){
  O o(hir::Layout::from_decl(decl()),2,kind,lanes,groups);
  o.append_zeroed_row();
  const auto backing=o.retained_backing_capacity_bytes();
  check(backing>=o.byte_extent()&&backing>0,"initial retained capacity");
  if(mode==0){
   check(o.close_if_quiescent(),"unleased close failed");
  }else if(mode==1){
   auto a=o.issue(0,"id",K::Read);auto b=o.issue(0,"weight",K::Read);
   check(!o.close_if_quiescent()&&!o.close_if_lease_count(1),"wrong count closed owner");
   check(o.owner_id()!=0&&o.retained_backing_capacity_bytes()==backing,"denied close mutated backing");
   check(o.close_if_lease_count(2),"exact count close failed");
   a.release();a.release();
   check(o.active_lease_count()==1&&o.retained_backing_capacity_bytes()==backing,"nonfinal release reclaimed backing");
   auto moved=std::move(b);b.release();
   check(moved.read_cell()!=nullptr&&o.retained_backing_capacity_bytes()==backing,"move lost live backing");
   moved.release();
  }else if(mode==2){
   auto w=o.issue(0,"id",K::Write);
   std::int64_t value=42;std::memcpy(w.write_cell(),&value,8);
   o.close();o.close();
   check(o.retained_backing_capacity_bytes()==backing,"close reclaimed writer backing");
   std::int64_t got=0;std::memcpy(&got,w.read_cell(),8);check(got==value,"writer data lost");
   w.release();
  }else{
   auto r=o.issue(0,"id",K::Read);r.release();
   check(o.owner_id()!=0&&o.retained_backing_capacity_bytes()==backing,"open owner reclaimed backing");
   o.close();
  }
  check(o.owner_id()==0&&o.quiescent()&&o.retained_backing_capacity_bytes()==0,"closed quiescent backing retained");
  o.close();check(o.retained_backing_capacity_bytes()==0,"repeated close changed backing");
 }
}
// Runtime lifetime is not bounded by the compiler's HIR operation log.
void long_runtime(oreslang::dop::physical_v1::LayoutKind kind,std::uint32_t lanes,std::vector<std::vector<std::uint32_t>>groups={}){
 using namespace oreslang::dop;using O=mir::InvertedPhysicalOwnerV1;using K=mir::InvertedOwnerAccessKindV1;
 constexpr std::size_t count=8192;
 auto schema=decl();schema.fields[1].mutable_field=false;
 O o(hir::Layout::from_decl(schema),count,kind,lanes,groups);
 const auto initial=o.generation();
 for(std::size_t i=0;i<count;++i){
  check(o.append_zeroed_row()==i,"long runtime append");
  std::int64_t value=static_cast<std::int64_t>(i);
  {auto w=o.issue(i,"id",K::Write);std::memcpy(w.write_cell(),&value,8);}
  {auto r=o.issue(i,"id",K::Read);std::int64_t got=-1;std::memcpy(&got,r.read_cell(),8);check(got==value,"long runtime value");}
 }
 check(o.length()==count&&o.generation()==initial+count,"long runtime generation");
 rejects<std::out_of_range>([&]{(void)o.append_zeroed_row();},"full runtime append admitted");
 check(o.length()==count&&o.generation()==initial+count,"failed append mutated runtime");
 rejects<std::logic_error>([&]{(void)o.issue(0,"enabled",K::Write);},"immutable field admitted");
 check(o.quiescent(),"denied runtime write leaked lease");
 for(std::size_t i=0;i<count;++i){
  auto r=o.issue(i,"id",K::Read);std::int64_t got=-1;std::memcpy(&got,r.read_cell(),8);check(got==static_cast<std::int64_t>(i),"long runtime reread");
 }
}
}
int main(){using L=oreslang::dop::physical_v1::LayoutKind;exercise(L::aos,1);exercise(L::soa,1);exercise(L::aosoa,4);exercise(L::soaos,1,{{0,2},{1}});
 concurrent_close(L::aos,1);concurrent_close(L::soa,1);concurrent_close(L::aosoa,4);concurrent_close(L::soaos,1,{{0,2},{1}});
 long_runtime(L::aos,1);long_runtime(L::soa,1);long_runtime(L::aosoa,4);long_runtime(L::soaos,1,{{0,2},{1}});
 concurrent_close(L::aos,1);concurrent_close(L::soa,1);concurrent_close(L::aosoa,4);concurrent_close(L::soaos,1,{{0,2},{1}});
 backing_retirement(L::aos,1);backing_retirement(L::soa,1);backing_retirement(L::aosoa,4);backing_retirement(L::soaos,1,{{0,2},{1}});
 using O=oreslang::dop::mir::InvertedPhysicalOwnerV1;std::optional<O::AccessLease>pinned;std::uint64_t id=0;
 {auto o=std::make_unique<O>(oreslang::dop::hir::Layout::from_decl(decl()),1,L::aos);o->append_zeroed_row();
  auto lease=o->issue(0,"id",oreslang::dop::mir::InvertedOwnerAccessKindV1::Write);id=lease.owner_id();std::int64_t v=314159;std::memcpy(lease.write_cell(),&v,8);
  pinned.emplace(std::move(lease));o.reset();}
 check(pinned->active()&&pinned->owner_id()==id,"owner destroyed before lease");
 std::int64_t got=0;std::memcpy(&got,pinned->write_cell(),8);check(got==314159,"lease failed to pin backing bytes");pinned.reset();return 0;}
