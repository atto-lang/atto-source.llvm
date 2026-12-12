// Actual native fence: fixed backing allocator, delayed weak-owner lifetime.
// No heap fallback in this supplied allocator; not a general scheduler or guest proof.
#include "oreslang/runtime/NativeSelectContinuationFence.hpp"
#include <array>
#include <cstddef>
#include <cstdlib>
#include <iostream>
#include <memory_resource>
#include <new>
#include <optional>

namespace {
using Fence=oreslang::runtime::NativeSelectContinuationFence<4>;
void check(bool x){if(!x)std::abort();}
class SingleBlock final:public std::pmr::memory_resource{
    alignas(std::max_align_t) std::array<std::byte,8192> storage{};
    bool occupied=false;
    std::size_t size_=0,align_=0;
public:
    unsigned attempts=0,allocations=0,releases=0,denials=0;
    bool live()const noexcept{return occupied;}
private:
    void* do_allocate(std::size_t bytes,std::size_t alignment) override{
        ++attempts;
        if(occupied||bytes>storage.size()||alignment>alignof(std::max_align_t)){
            ++denials;throw std::bad_alloc();
        }
        occupied=true;size_=bytes;align_=alignment;++allocations;return storage.data();
    }
    void do_deallocate(void* ptr,std::size_t bytes,std::size_t alignment) override{
        check(occupied&&ptr==storage.data()&&bytes==size_&&alignment==align_);
        occupied=false;++releases;
    }
    bool do_is_equal(const std::pmr::memory_resource& other)const noexcept override{return this==&other;}
};
void denied(std::optional<Fence>& fence,SingleBlock& block,std::uint64_t generation){
    try{fence.emplace(std::allocator_arg,std::pmr::polymorphic_allocator<std::byte>(&block),generation);}
    catch(const std::bad_alloc&){check(!fence.has_value());return;}
    std::abort();
}
void run(){
    SingleBlock block,peer_block;
    for(unsigned cycle=0;cycle<1024;++cycle){
        const auto generation=std::uint64_t(cycle)+1;
        std::optional<Fence> f,peer,replacement;
        f.emplace(std::allocator_arg,std::pmr::polymorphic_allocator<std::byte>(&block),generation);
        peer.emplace(std::allocator_arg,std::pmr::polymorphic_allocator<std::byte>(&peer_block),generation);
        auto ticket=f->register_continuation(generation);
        auto delayed=ticket;
        auto peer_ticket=peer->register_continuation(generation);
        check(!f->try_claim(peer_ticket).valid());check(!peer->try_claim(ticket).valid());
        auto execution=f->try_claim(ticket);
        check(execution.valid());check(!ticket.active());
        auto queued=f->register_continuation(generation);
        const auto before=block.attempts;
        // Closing owner revokes pending authority but retained physical
        // execution and weak copies must preserve the allocator control block.
        f.reset();
        check(!queued.active()&&!queued.close()&&!delayed.active());
        check(block.live()&&block.attempts==before);
        denied(replacement,block,generation+1);
        check(execution.close());check(!execution.close());
        check(block.live()); // weak receipts still retain control block
        denied(replacement,block,generation+1);
        queued={};ticket={};check(block.live());
        delayed={};check(!block.live());
        // The same fixed backing block is usable only after last weak receipt.
        replacement.emplace(std::allocator_arg,std::pmr::polymorphic_allocator<std::byte>(&block),generation+1);
        check(!replacement->try_claim(peer_ticket).valid());
        auto current=replacement->register_continuation(generation+1);
        check(replacement->try_claim(current).valid());
        check(replacement->close()&&replacement->retirement_ready());
        replacement.reset();check(block.live());current={};check(!block.live());
        check(peer_ticket.active());
        check(peer->try_claim(peer_ticket).valid());
        check(peer->close()&&peer->retirement_ready());
        peer.reset();peer_ticket={};check(!peer_block.live());
    }
    check(block.allocations==2048&&block.releases==2048&&block.denials==2048&&block.attempts==4096);
    check(peer_block.allocations==1024&&peer_block.releases==1024&&peer_block.denials==0);
    std::cout<<"FIXED_FENCE_BACKING_PASS cycles=1024 allocations=3072 releases=3072 denied=2048\n";
}
}
int main(){run();}
