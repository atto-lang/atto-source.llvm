#pragma once
#include "MultiPoolScopedAllocationV1.hpp"
#include <memory>
#include <mutex>
#include <cstring>
namespace atto_multi_pool_v1 {
// Trusted host component. Ledger and allocator outlive owner AND all leases.
// No raw backing pointer escapes. STOP is terminal; final lease reclaims.
// Shared state metadata uses ordinary host allocation, not a zero-GC claim.
template<std::size_t P,std::size_t S,class Backing=MallocBacking>
class ContinuationBacking final {
 using L=Ledger<P,S>;
 struct State{
  std::mutex gate;
  typename L::Request sizes;
  std::optional<ScopedAllocation<P,S,Backing>> scope;
  bool stopped=false,writer=false;
  std::size_t readers=0;
  State(L& l,Backing& b,const typename L::Request& r):sizes(r){
   scope.emplace(l,b,sizes);
   if(!scope->valid()){scope.reset();stopped=true;return;}
   for(std::size_t p=0;p<P;++p)if(auto ptr=scope->data(p))std::memset(ptr,0,static_cast<std::size_t>(sizes[p].value_or(0)));
  }
  void drain() noexcept{
   if(!stopped||writer||readers||!scope)return;
   for(std::size_t p=0;p<P;++p)if(auto ptr=scope->data(p))std::memset(ptr,0,static_cast<std::size_t>(sizes[p].value_or(0)));
   scope.reset(); // physical release before ledger acknowledgement
  }
  unsigned char* cell(std::size_t p,std::size_t i) noexcept{
   if(!scope||p>=P||i>=sizes[p].value_or(0))return nullptr;
   auto ptr=static_cast<unsigned char*>(scope->data(p));
   return ptr?ptr+i:nullptr;
  }
 };
 std::shared_ptr<State> state_;
public:
 template<bool Write> class Lease{
  friend class ContinuationBacking;
  std::shared_ptr<State> s_;
  explicit Lease(std::shared_ptr<State> s):s_(std::move(s)){}
 public:
  Lease(Lease&&)=default;
  Lease& operator=(Lease&&)=delete;
  Lease(const Lease&)=delete;
  Lease& operator=(const Lease&)=delete;
  ~Lease(){close();}
  // The lease object itself must not be moved or closed concurrently with use.
  bool close() noexcept{
   if(!s_)return false;
   auto s=std::move(s_);std::lock_guard lock(s->gate);
   if constexpr(Write)s->writer=false;else --s->readers;
   s->drain();return true;
  }
  std::optional<unsigned char> read(std::size_t p,std::size_t i) const{
   if(!s_)return std::nullopt;
   std::lock_guard lock(s_->gate);auto ptr=s_->cell(p,i);
   if(!ptr)return std::nullopt;
   return *ptr;
  }
  bool write(std::size_t p,std::size_t i,unsigned char v) requires Write {
   if(!s_)return false;
   std::lock_guard lock(s_->gate);auto ptr=s_->cell(p,i);
   if(!ptr)return false;
   *ptr=v;return true;
  }
 };
 using ReadLease=Lease<false>;
 using ExecutionLease=Lease<true>;
 ContinuationBacking(L& l,Backing& b,const typename L::Request& r):state_(std::make_shared<State>(l,b,r)){}
 ~ContinuationBacking(){stop();}
 ContinuationBacking(const ContinuationBacking&)=delete;
 ContinuationBacking& operator=(const ContinuationBacking&)=delete;
 bool stop() noexcept{
  std::lock_guard lock(state_->gate);
  if(state_->stopped)return false;
  state_->stopped=true;state_->drain();return true;
 }
 bool retired() const{std::lock_guard lock(state_->gate);return !state_->scope;}
 std::optional<ReadLease> try_read(){
  std::lock_guard lock(state_->gate);
  if(state_->stopped||state_->writer||state_->readers>=4096)return std::nullopt;
  ++state_->readers;return ReadLease(state_);
 }
 std::optional<ExecutionLease> try_execute(){
  std::lock_guard lock(state_->gate);
  if(state_->stopped||state_->writer||state_->readers)return std::nullopt;
  state_->writer=true;return ExecutionLease(state_);
 }
};
}
