#pragma once
#include "oreslang/types/InvertedPhysicalLayoutV1.hpp"
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string_view>
#include <utility>
#include <vector>
namespace oreslang::dop::mir {
enum class InvertedOwnerAccessKindV1 { Read, Write };
class InvertedPhysicalOwnerV1 final {
 struct State final {
  hir::LinearPlan admission; InvertedPhysicalLayoutPlanV1 physical; std::vector<std::byte> bytes;
  const std::uint64_t id; std::uint64_t generation{1}; std::size_t readers{0};
  bool writer{false},closed{false}; std::mutex mutex;
  static std::size_t checked_extent(const InvertedPhysicalLayoutPlanV1& layout){
   const auto extent=layout.physical_bytes();
   if(!extent||extent>16u*1024u*1024u||extent>std::numeric_limits<std::size_t>::max())
    throw std::invalid_argument("inverted owner exceeds ABI v1 allocation budget");
   return static_cast<std::size_t>(extent);
  }
  State(hir::Layout schema,std::size_t cap,physical_v1::LayoutKind kind,std::uint32_t lanes,
        std::vector<std::vector<std::uint32_t>> groups,std::uint64_t owner_id)
   :admission(schema,cap),physical(std::move(schema),kind,cap,lanes,std::move(groups)),
    bytes(checked_extent(physical)),id(owner_id) {}
 };
 inline static std::atomic<std::uint64_t> next_id_{1}; const std::shared_ptr<State> state_;
 static std::uint64_t allocate_id(){auto id=next_id_.load(std::memory_order_relaxed);
  for(;;){if(!id||id==std::numeric_limits<std::uint64_t>::max())throw std::overflow_error("owner identity exhausted");
   if(next_id_.compare_exchange_weak(id,id+1,std::memory_order_relaxed))return id;}}
 static void ensure_open(const State&s){if(s.closed)throw std::logic_error("inverted owner is closed");}
public:
 class AccessLease final {
  std::shared_ptr<State> state_;std::uint64_t id_{0},gen_{0};
  std::size_t row_{0},col_{0},offset_{0},width_{0};
  InvertedOwnerAccessKindV1 kind_{InvertedOwnerAccessKindV1::Read};bool active_{false};
  AccessLease(std::shared_ptr<State>s,std::size_t row,std::size_t col,std::size_t off,std::size_t width,InvertedOwnerAccessKindV1 kind)
   :state_(std::move(s)),id_(state_->id),gen_(state_->generation),row_(row),col_(col),offset_(off),width_(width),kind_(kind),active_(true){}
  friend class InvertedPhysicalOwnerV1;
  void validate()const{if(!active_||!state_)throw std::logic_error("inactive inverted physical lease");
   std::lock_guard<std::mutex>l(state_->mutex);
   if(state_->id!=id_||state_->generation!=gen_||offset_>state_->bytes.size()||width_>state_->bytes.size()-offset_)
    throw std::logic_error("stale or corrupt physical lease");}
 public:
  AccessLease(const AccessLease&)=delete;AccessLease&operator=(const AccessLease&)=delete;
  AccessLease(AccessLease&&o)noexcept:state_(std::move(o.state_)),id_(std::exchange(o.id_,0)),gen_(std::exchange(o.gen_,0)),
   row_(std::exchange(o.row_,0)),col_(std::exchange(o.col_,0)),offset_(std::exchange(o.offset_,0)),width_(std::exchange(o.width_,0)),
   kind_(o.kind_),active_(std::exchange(o.active_,false)){}
  AccessLease&operator=(AccessLease&&o)noexcept{if(this!=&o){release();state_=std::move(o.state_);
   id_=std::exchange(o.id_,0);gen_=std::exchange(o.gen_,0);row_=std::exchange(o.row_,0);col_=std::exchange(o.col_,0);
   offset_=std::exchange(o.offset_,0);width_=std::exchange(o.width_,0);kind_=o.kind_;active_=std::exchange(o.active_,false);}return *this;}
  ~AccessLease(){release();}
  const std::byte*read_cell()const{validate();return state_->bytes.data()+offset_;}
  std::byte*write_cell()const{validate();if(kind_!=InvertedOwnerAccessKindV1::Write)throw std::logic_error("read lease cannot expose mutable cell");return state_->bytes.data()+offset_;}
  std::size_t extent()const{validate();return state_->bytes.size();}
  InvertedScalarKind scalar_kind()const{validate();return state_->admission.layout().column(col_).type;}
  std::uint64_t owner_id()const noexcept{return id_;}std::uint64_t generation()const noexcept{return gen_;}
  std::size_t row()const noexcept{return row_;}std::size_t column()const noexcept{return col_;}
  std::size_t offset()const noexcept{return offset_;}std::size_t width()const noexcept{return width_;}
  InvertedOwnerAccessKindV1 kind()const noexcept{return kind_;}bool active()const noexcept{return active_;}
  void release()noexcept{if(!active_||!state_)return;auto s=std::move(state_);
   std::vector<std::byte> retired;
   {std::lock_guard<std::mutex>l(s->mutex);if(kind_==InvertedOwnerAccessKindV1::Write)s->writer=false;else if(s->readers)--s->readers;
    if(s->closed&&!s->writer&&!s->readers)retired.swap(s->bytes);}
   // Dispose outside the owner mutex; no admitted lease can still use bytes.
   active_=false;id_=gen_=0;row_=col_=offset_=width_=0;}
 };
 InvertedPhysicalOwnerV1(hir::Layout schema,std::size_t cap,physical_v1::LayoutKind kind,std::uint32_t lanes=1,
   std::vector<std::vector<std::uint32_t>>groups={})
  :state_(std::make_shared<State>(std::move(schema),cap,kind,lanes,std::move(groups),allocate_id())){}
 InvertedPhysicalOwnerV1(const InvertedPhysicalOwnerV1&)=delete;InvertedPhysicalOwnerV1&operator=(const InvertedPhysicalOwnerV1&)=delete;
 InvertedPhysicalOwnerV1(InvertedPhysicalOwnerV1&&)=delete;InvertedPhysicalOwnerV1&operator=(InvertedPhysicalOwnerV1&&)=delete;
 ~InvertedPhysicalOwnerV1(){close();}
 std::size_t cell_offset(std::size_t row,std::string_view field)const{if(!state_)throw std::logic_error("closed owner");
  std::lock_guard<std::mutex>l(state_->mutex);ensure_open(*state_);if(row>=state_->admission.length())throw std::out_of_range("uninitialized row");
  auto col=state_->admission.layout().field_index(field);return static_cast<std::size_t>(state_->physical.cell(row,static_cast<std::uint32_t>(col)).absolute_offset);}
 std::size_t capacity()const{if(!state_)throw std::logic_error("closed owner");std::lock_guard<std::mutex>l(state_->mutex);ensure_open(*state_);return state_->physical.rows();}
 std::size_t length()const{if(!state_)throw std::logic_error("closed owner");std::lock_guard<std::mutex>l(state_->mutex);ensure_open(*state_);return state_->admission.length();}
 std::size_t byte_extent()const{if(!state_)throw std::logic_error("closed owner");std::lock_guard<std::mutex>l(state_->mutex);ensure_open(*state_);return state_->bytes.size();}
 std::uint64_t owner_id()const noexcept{std::lock_guard<std::mutex>l(state_->mutex);return state_->closed?0:state_->id;}
 std::uint64_t generation()const{if(!state_)throw std::logic_error("closed owner");std::lock_guard<std::mutex>l(state_->mutex);ensure_open(*state_);return state_->generation;}
 std::size_t append_zeroed_row(){if(!state_)throw std::logic_error("closed owner");std::lock_guard<std::mutex>l(state_->mutex);ensure_open(*state_);
  if(state_->writer||state_->readers)throw std::logic_error("leases block structural append");
  if(state_->generation==std::numeric_limits<std::uint64_t>::max())throw std::overflow_error("generation exhausted");
  auto row=state_->admission.length();state_->admission.push(state_->admission.layout().columns());++state_->generation;return row;}
 AccessLease issue(std::size_t row,std::string_view field,InvertedOwnerAccessKindV1 kind){if(!state_)throw std::logic_error("closed owner");
  std::lock_guard<std::mutex>l(state_->mutex);ensure_open(*state_);
  if(kind!=InvertedOwnerAccessKindV1::Read&&kind!=InvertedOwnerAccessKindV1::Write)throw std::invalid_argument("invalid physical access kind");
  if(row>=state_->admission.length())throw std::out_of_range("row not initialized");
  if(kind==InvertedOwnerAccessKindV1::Write){if(state_->writer||state_->readers)throw std::logic_error("write lease conflict");}
  else {if(state_->writer)throw std::logic_error("read lease conflict");
   if(state_->readers==std::numeric_limits<std::size_t>::max())throw std::overflow_error("reader count exhausted");}
  auto col=state_->admission.layout().field_index(field);
  if(kind==InvertedOwnerAccessKindV1::Write)(void)state_->admission.write_runtime_checked(row,field);
  else (void)state_->admission.read_runtime_checked(row,field);
  auto cell=state_->physical.cell(row,static_cast<std::uint32_t>(col));auto width=state_->admission.layout().column(col).element_bytes;
  if(cell.absolute_offset>state_->bytes.size()||width>state_->bytes.size()-cell.absolute_offset)throw std::out_of_range("cell escapes owner allocation");
  if(kind==InvertedOwnerAccessKindV1::Write)state_->writer=true;else ++state_->readers;
  return AccessLease(state_,row,col,static_cast<std::size_t>(cell.absolute_offset),width,kind);}
 // Explicit close may race with admission/query/release while the Owner object
 // itself remains alive. Destruction and same-lease concurrent use require
 // external lifetime coordination. Raw cell pointers expire with their lease.
 void close()noexcept{
  std::vector<std::byte> retired;
  {std::lock_guard<std::mutex>l(state_->mutex);state_->closed=true;
   if(!state_->writer&&!state_->readers)retired.swap(state_->bytes);}
 }
 std::size_t cell_offset(std::size_t row,std::string_view field)const{auto state=std::atomic_load(&state_);if(!state)throw std::logic_error("closed owner");
  std::lock_guard<std::mutex>l(state->mutex);ensure_open(*state);if(row>=state->admission.length())throw std::out_of_range("uninitialized row");
  auto col=state->admission.layout().field_index(field);return static_cast<std::size_t>(state->physical.cell(row,static_cast<std::uint32_t>(col)).absolute_offset);}
 std::size_t capacity()const{auto state=std::atomic_load(&state_);if(!state)throw std::logic_error("closed owner");std::lock_guard<std::mutex>l(state->mutex);ensure_open(*state);return state->physical.rows();}
 std::size_t length()const{auto state=std::atomic_load(&state_);if(!state)throw std::logic_error("closed owner");std::lock_guard<std::mutex>l(state->mutex);ensure_open(*state);return state->admission.length();}
 std::size_t byte_extent()const{auto state=std::atomic_load(&state_);if(!state)throw std::logic_error("closed owner");std::lock_guard<std::mutex>l(state->mutex);ensure_open(*state);return state->bytes.size();}
 std::uint64_t owner_id()const noexcept{auto state=std::atomic_load(&state_);return state?state->id:0;}
 std::uint64_t generation()const{auto state=std::atomic_load(&state_);if(!state)throw std::logic_error("closed owner");std::lock_guard<std::mutex>l(state->mutex);ensure_open(*state);return state->generation;}
 std::size_t append_zeroed_row(){auto state=std::atomic_load(&state_);if(!state)throw std::logic_error("closed owner");std::lock_guard<std::mutex>l(state->mutex);ensure_open(*state);
  if(state->writer||state->readers)throw std::logic_error("leases block structural append");
  if(state->generation==std::numeric_limits<std::uint64_t>::max())throw std::overflow_error("generation exhausted");
  auto row=state->admission.length();state->admission.push(state->admission.layout().columns());++state->generation;return row;}
 AccessLease issue(std::size_t row,std::string_view field,InvertedOwnerAccessKindV1 kind){auto state=std::atomic_load(&state_);if(!state)throw std::logic_error("closed owner");
  std::lock_guard<std::mutex>l(state->mutex);ensure_open(*state);
  if(kind!=InvertedOwnerAccessKindV1::Read&&kind!=InvertedOwnerAccessKindV1::Write)throw std::invalid_argument("invalid physical access kind");
  if(row>=state->admission.length())throw std::out_of_range("row not initialized");
  if(kind==InvertedOwnerAccessKindV1::Write){if(state->writer||state->readers)throw std::logic_error("write lease conflict");}
  else {if(state->writer)throw std::logic_error("read lease conflict");
   if(state->readers==std::numeric_limits<std::size_t>::max())throw std::overflow_error("reader count exhausted");}
  auto col=state->admission.layout().field_index(field);
  if(kind==InvertedOwnerAccessKindV1::Write)(void)state->admission.write_runtime_checked(row,field);
  else (void)state->admission.read_runtime_checked(row,field);
  auto cell=state->physical.cell(row,static_cast<std::uint32_t>(col));auto width=state->admission.layout().column(col).element_bytes;
  if(cell.absolute_offset>state->bytes.size()||width>state->bytes.size()-cell.absolute_offset)throw std::out_of_range("cell escapes owner allocation");
  if(kind==InvertedOwnerAccessKindV1::Write)state->writer=true;else ++state->readers;
  return AccessLease(state,row,col,static_cast<std::size_t>(cell.absolute_offset),width,kind);}
 void close()noexcept{auto state=std::atomic_load(&state_);if(!state)return;
  // Seal admission before detaching. Concurrent close callers also observe the seal.
  {std::lock_guard<std::mutex>l(state->mutex);state->closed=true;}
  std::atomic_store(&state_,std::shared_ptr<State>{});}
};
}
