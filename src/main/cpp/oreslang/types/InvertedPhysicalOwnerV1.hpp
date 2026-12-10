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
 // Caller holds State::mutex. Keep the immutable State handle for retirement
 // accounting, but reclaim payload backing only once admission is sealed and
 // every read/write lease has retired. No live lease can observe this swap.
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
  InvertedScalarKind scalar_kind()const{validate();return state_->physical.schema().column(col_).type;}
  std::uint64_t owner_id()const noexcept{return id_;}std::uint64_t generation()const noexcept{return gen_;}
  std::size_t row()const noexcept{return row_;}std::size_t column()const noexcept{return col_;}
  std::size_t offset()const noexcept{return offset_;}std::size_t width()const noexcept{return width_;}
  InvertedOwnerAccessKindV1 kind()const noexcept{return kind_;}bool active()const noexcept{return active_;}
  void release()noexcept{if(!active_||!state_)return;auto s=std::move(state_);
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
  auto row=state_->row_count;if(row>=state_->physical.rows())throw std::out_of_range("inverted collection capacity exceeded");++state_->row_count;++state_->generation;return row;}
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
 // Trusted host/runtime primitive only. Guest code must enter through
 // InvertedPhysicalOwnerRuntimeV1 so execution-domain and token checks apply.
 AccessLease issue(std::size_t row,std::string_view field,InvertedOwnerAccessKindV1 kind){if(!state_)throw std::logic_error("closed owner");
  std::lock_guard<std::mutex>l(state_->mutex);ensure_open(*state_);
  if(kind!=InvertedOwnerAccessKindV1::Read&&kind!=InvertedOwnerAccessKindV1::Write)throw std::invalid_argument("invalid physical access kind");
  if(row>=state_->row_count)throw std::out_of_range("row not initialized");
  if(kind==InvertedOwnerAccessKindV1::Write){if(state_->writer||state_->readers)throw std::logic_error("write lease conflict");}
  else {if(state_->writer)throw std::logic_error("read lease conflict");
   if(state_->readers==std::numeric_limits<std::size_t>::max())throw std::overflow_error("reader count exhausted");}
  auto col=state_->physical.schema().field_index(field);
  if(kind==InvertedOwnerAccessKindV1::Write&&!state_->physical.schema().column(col).mutable_field)
   throw std::logic_error("immutable inverted field cannot be written after initialization");
  auto cell=state_->physical.cell(row,static_cast<std::uint32_t>(col));auto width=state_->physical.schema().column(col).element_bytes;
  if(cell.absolute_offset>state_->bytes.size()||width>state_->bytes.size()-cell.absolute_offset)throw std::out_of_range("cell escapes owner allocation");
  if(kind==InvertedOwnerAccessKindV1::Write)state_->writer=true;else ++state_->readers;
  return AccessLease(state_,row,col,static_cast<std::size_t>(cell.absolute_offset),width,kind);}
 bool quiescent()const noexcept{if(!state_)return true;std::lock_guard<std::mutex>l(state_->mutex);return state_->readers==0&&!state_->writer;}
 std::size_t active_lease_count()const noexcept{if(!state_)return 0;std::lock_guard<std::mutex>l(state_->mutex);return state_->readers+(state_->writer?1u:0u);}
 bool close_if_quiescent()noexcept{if(!state_)return true;std::lock_guard<std::mutex>l(state_->mutex);if(state_->readers!=0||state_->writer)return false;state_->closed=true;reclaim_closed_backing_locked(*state_);return true;}
 bool close_if_lease_count(std::size_t expected)noexcept{if(!state_)return expected==0;std::lock_guard<std::mutex>l(state_->mutex);if(state_->readers+(state_->writer?1u:0u)!=expected)return false;state_->closed=true;reclaim_closed_backing_locked(*state_);return true;}
 void close()noexcept{if(!state_)return;std::lock_guard<std::mutex>l(state_->mutex);state_->closed=true;reclaim_closed_backing_locked(*state_);}
};
}
