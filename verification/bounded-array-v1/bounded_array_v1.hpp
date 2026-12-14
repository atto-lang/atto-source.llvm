#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>

namespace atto::bounded_array_v1 {
// Host-only fixed backing. Logical bump charge is never refunded on growth.
// No pointer/loan escape or implicit dynamic allocation. Caller serializes use.
class Array {
public:
  enum class Status { ok=0, index=10, budget=12 };
  explicit Array(int budget) noexcept : budget_(budget) {
    if(budget >= 8 && budget <= 248) { capacity_=1; used_=1; }
  }
  Array(const Array&)=delete;
  Array& operator=(const Array&)=delete;
  Array(Array&&)=delete;
  Array& operator=(Array&&)=delete;
  ~Array() { reset_storage(); }
  bool valid() const noexcept { return capacity_!=0; }
  std::size_t size() const noexcept { return length_; }
  std::size_t capacity() const noexcept { return capacity_; }
  std::size_t charged_bytes() const noexcept { return used_*8; }
  Status add(std::int64_t value) noexcept {
    if(!valid()) return Status::budget;
    if(length_==capacity_) {
      if(capacity_==16) return Status::budget;
      const auto next=capacity_*2;
      if(used_+next>cells_.size() || (used_+next)*8>static_cast<std::size_t>(budget_))
        return Status::budget;
      for(std::size_t i=0;i<length_;++i) cells_[used_+i]=cells_[base_+i];
      for(std::size_t i=0;i<capacity_;++i) cells_[base_+i]=0;
      base_=used_; used_+=next; capacity_=next;
    }
    cells_[base_+length_]=value;
    ++length_;
    return Status::ok;
  }
  std::optional<std::int64_t> get(std::int64_t index) const noexcept {
    if(index<0 || static_cast<std::uint64_t>(index)>=length_) return std::nullopt;
    return cells_[base_+static_cast<std::size_t>(index)];
  }
  Status set(std::int64_t index,std::int64_t value) noexcept {
    if(index<0 || static_cast<std::uint64_t>(index)>=length_) return Status::index;
    cells_[base_+static_cast<std::size_t>(index)]=value;
    return Status::ok;
  }
  void reset() noexcept {
    reset_storage();
    if(budget_>=8 && budget_<=248){ capacity_=1; used_=1; }
  }
private:
  void reset_storage() noexcept {
    cells_.fill(0); length_=capacity_=base_=used_=0;
  }
  std::array<std::int64_t,31> cells_{};
  int budget_;
  std::size_t length_=0,capacity_=0,base_=0,used_=0;
};
}
