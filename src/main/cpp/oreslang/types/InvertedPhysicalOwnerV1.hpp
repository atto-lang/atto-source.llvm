#pragma once
#include "oreslang/types/InvertedPhysicalLayoutV1.hpp"
#include <atomic>
#include <array>
#include <atomic>
#include <cstring>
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
 friend class InvertedPhysicalOwnerRuntimeV1;
 struct State final {
  InvertedPhysicalLayoutPlanV1 physical; std::vector<std::byte> bytes;
  std::size_t row_count{0};
  const std::uint64_t id; std::uint64_t generation{1}; std::size_t readers{0};
  bool writer{false},closed{false}; std::mutex mutex;
  State(hir::Layout schema,std::size_t cap,physical_v1::LayoutKind kind,std::uint32_t lanes,
        std::vector<std::vector<std::uint32_t>> groups,std::uint64_t owner_id)
   :physical(checked_schema(std::move(schema),cap),kind,cap,lanes,std::move(groups)),
    bytes(checked_backing(physical)),id(owner_id) {}
  static hir::Layout checked_schema(hir::Layout schema,std::size_t cap){
   (void)schema.capacity_bytes(cap);return schema;
  }
  static std::size_t checked_backing(const InvertedPhysicalLayoutPlanV1& plan){
   const auto bytes=plan.physical_bytes();
   if(!bytes||bytes>16u*1024u*1024u||bytes>std::numeric_limits<std::size_t>::max())
    throw std::invalid_argument("inverted owner exceeds ABI v1 allocation budget");
   return static_cast<std::size_t>(bytes);
  }
 };
 inline static std::atomic<std::uint64_t> next_id_{1}; const std::shared_ptr<State> state_;
 static std::uint64_t allocate_id(){auto id=next_id_.load(std::memory_order_relaxed);
  for(;;){if(id==std::numeric_limits<std::uint64_t>::max())throw std::overflow_error("owner identity exhausted");
   if(next_id_.compare_exchange_weak(id,id+1,std::memory_order_relaxed))return id;}}
 static void ensure_open(const State&s){if(s.closed)throw std::logic_error("inverted owner is closed");}
 // Caller holds State::mutex. Preserve the immutable State handle for
 // retirement accounting; release backing only after every lease retires.
 static void reclaim_closed_backing_locked(State& s) noexcept {
  if(s.closed&&!s.writer&&!s.readers)std::vector<std::byte>{}.swap(s.bytes);
 }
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
   {std::lock_guard<std::mutex>l(s->mutex);if(kind_==InvertedOwnerAccessKindV1::Write)s->writer=false;else if(s->readers)--s->readers;reclaim_closed_backing_locked(*s);}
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
  std::lock_guard<std::mutex>l(state_->mutex);ensure_open(*state_);if(row>=state_->row_count)throw std::out_of_range("uninitialized row");
  auto col=state_->physical.schema().field_index(field);return static_cast<std::size_t>(state_->physical.cell(row,static_cast<std::uint32_t>(col)).absolute_offset);}
 std::size_t capacity()const{if(!state_)throw std::logic_error("closed owner");std::lock_guard<std::mutex>l(state_->mutex);ensure_open(*state_);return state_->physical.rows();}
 std::size_t length()const{if(!state_)throw std::logic_error("closed owner");std::lock_guard<std::mutex>l(state_->mutex);ensure_open(*state_);return state_->row_count;}
 std::size_t byte_extent()const{if(!state_)throw std::logic_error("closed owner");std::lock_guard<std::mutex>l(state_->mutex);ensure_open(*state_);return state_->bytes.size();}
 std::uint64_t owner_id()const noexcept{if(!state_)return 0;std::lock_guard<std::mutex>l(state_->mutex);return state_->closed?0:state_->id;}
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
  auto row=state_->row_count;if(row>=state_->physical.rows())throw std::out_of_range("inverted collection capacity exceeded");
  ++state_->row_count;++state_->generation;return row;}
 // Runtime ABI variant: compare the caller's generation and append while
 // holding the same owner mutex. A stale caller cannot mutate the owner.
 bool append_zeroed_row_if_generation(std::uint64_t expected_generation,
        std::size_t& row_out, std::uint64_t& generation_out) {
  row_out = 0;
  generation_out = 0;
  if(!state_)throw std::logic_error("closed owner");
  std::lock_guard<std::mutex>l(state_->mutex);
  ensure_open(*state_);
  if(state_->generation != expected_generation) return false;
  if(state_->writer||state_->readers)throw std::logic_error("leases block structural append");
  if(state_->generation==std::numeric_limits<std::uint64_t>::max())
   throw std::overflow_error("generation exhausted");
  const auto row=state_->row_count;
  if(row>=state_->physical.rows())throw std::out_of_range("inverted collection capacity exceeded");
  ++state_->row_count;
  ++state_->generation;
  row_out=row;
  generation_out=state_->generation;
  return true;
 }
 // Exact restricted guest schema: order, nominal name, scalar type, width,
 // mutability, export bit, capacity, generation and initial empty state.
 bool validate_empty_i64_pair(std::uint64_t expected_generation,
      std::string_view nominal, std::string_view first, std::string_view second,
      std::uint32_t flags, std::uint64_t capacity) const {
  std::lock_guard<std::mutex> l(state_->mutex);
  ensure_open(*state_);
  const auto& schema=state_->physical.schema();
  if (schema.columns()!=2 || schema.name()!=nominal ||
      state_->physical.rows()!=capacity || state_->row_count!=0 ||
      state_->generation!=expected_generation || state_->writer || state_->readers) return false;
  const auto& x=schema.column(0); const auto& y=schema.column(1);
  const std::uint32_t actual=(x.mutable_field?1u:0u)|(y.mutable_field?2u:0u)|(schema.exported()?4u:0u);
  return flags==actual && x.name==first && y.name==second &&
      x.type==InvertedScalarKind::I64 && y.type==InvertedScalarKind::I64 &&
      x.element_bytes==8 && y.element_bytes==8;
 }
 // Atomic initial row publication. All potentially throwing validation and
 // geometry calculation precede publication; only noexcept byte copies
 // and scalar assignments remain under the same owner mutex.
 bool append_i64_pair_if_generation(std::uint64_t expected_generation,
      std::uint64_t expected_row, std::int64_t first, std::int64_t second,
      std::size_t& row_out, std::uint64_t& generation_out) {
  row_out=0; generation_out=0;
  std::lock_guard<std::mutex> l(state_->mutex); ensure_open(*state_);
  if(state_->generation!=expected_generation) return false;
  if(state_->writer || state_->readers) throw std::logic_error("leases block structural append");
  if(state_->generation==std::numeric_limits<std::uint64_t>::max())
   throw std::overflow_error("generation exhausted");
  const auto& schema=state_->physical.schema();
  const auto row=state_->row_count;
  if(row!=expected_row || row>=state_->physical.rows() || schema.columns()!=2)
   throw std::logic_error("owner pair append row or schema mismatch");
  std::array<std::size_t,2> offsets{};
  for(std::size_t i=0;i<2;++i) {
   const auto& col=schema.column(i);
   if(col.type!=InvertedScalarKind::I64 || col.element_bytes!=8)
    throw std::logic_error("owner pair append requires i64 fields");
   const auto cell=state_->physical.cell(row,static_cast<std::uint32_t>(i));
   if(cell.absolute_offset>state_->bytes.size() || 8>state_->bytes.size()-cell.absolute_offset)
    throw std::out_of_range("owner pair cell escapes allocation");
   offsets[i]=static_cast<std::size_t>(cell.absolute_offset);
  }
  std::memcpy(state_->bytes.data()+offsets[0],&first,sizeof(first));
  std::memcpy(state_->bytes.data()+offsets[1],&second,sizeof(second));
  ++state_->row_count;
  ++state_->generation;
  row_out=row; generation_out=state_->generation;
  return true;
 }
 // Trusted host/runtime primitive only. Guest code must enter through
 // InvertedPhysicalOwnerRuntimeV1 so execution-domain and token checks apply.
 AccessLease issue(std::size_t row,std::string_view field,InvertedOwnerAccessKindV1 kind){if(!state_)throw std::logic_error("closed owner");
  std::lock_guard<std::mutex>l(state_->mutex);ensure_open(*state_);if(row>=state_->row_count)throw std::out_of_range("row not initialized");
  if(kind==InvertedOwnerAccessKindV1::Write){if(state_->writer||state_->readers)throw std::logic_error("write lease conflict");}
  else if(kind!=InvertedOwnerAccessKindV1::Read)throw std::invalid_argument("invalid owner access kind");
  else if(state_->writer)throw std::logic_error("read lease conflict");
  else if(state_->readers==std::numeric_limits<std::size_t>::max())throw std::overflow_error("reader count exhausted");
  auto col=state_->physical.schema().field_index(field);
  if(kind==InvertedOwnerAccessKindV1::Write&&!state_->physical.schema().column(col).mutable_field)
   throw std::logic_error("immutable inverted field cannot be written after initialization");
  auto cell=state_->physical.cell(row,static_cast<std::uint32_t>(col));auto width=state_->physical.schema().column(col).element_bytes;
  if(cell.absolute_offset>state_->bytes.size()||width>state_->bytes.size()-cell.absolute_offset)throw std::out_of_range("cell escapes owner allocation");
  if(kind==InvertedOwnerAccessKindV1::Write)state_->writer=true;else ++state_->readers;
  return AccessLease(state_,row,col,static_cast<std::size_t>(cell.absolute_offset),width,kind);}
 // Trusted host diagnostic: retained vector capacity, not RSS or total
 // allocation footprint. Available after close; exposes no payload address.
 std::size_t retained_backing_capacity_bytes()const noexcept{
  std::lock_guard<std::mutex>l(state_->mutex);return state_->bytes.capacity();
 }
 bool quiescent()const noexcept{if(!state_)return true;std::lock_guard<std::mutex>l(state_->mutex);return state_->readers==0&&!state_->writer;}
 std::size_t active_lease_count()const noexcept{if(!state_)return 0;std::lock_guard<std::mutex>l(state_->mutex);return state_->readers+(state_->writer?1u:0u);}
 bool close_if_quiescent()noexcept{if(!state_)return true;std::lock_guard<std::mutex>l(state_->mutex);if(state_->readers!=0||state_->writer)return false;state_->closed=true;reclaim_closed_backing_locked(*state_);return true;}
 bool close_if_lease_count(std::size_t expected)noexcept{if(!state_)return expected==0;std::lock_guard<std::mutex>l(state_->mutex);if(state_->readers+(state_->writer?1u:0u)!=expected)return false;state_->closed=true;reclaim_closed_backing_locked(*state_);return true;}
 void close()noexcept{if(!state_)return;std::lock_guard<std::mutex>l(state_->mutex);state_->closed=true;reclaim_closed_backing_locked(*state_);}
};
}
