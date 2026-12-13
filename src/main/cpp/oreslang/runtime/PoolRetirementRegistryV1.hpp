#pragma once
#include "ActorPooledIoV1.hpp"

namespace atto::host {
// HOST_ONLY. Registry exclusively owns pools and ledger. Callers must keep
// the registry alive until every returned worker has been destroyed.
// No callback executes under the registry mutex. No guest authority or
// physical alias/reclamation guarantee is implied.
class PoolRetirementRegistryV1 final {
    struct Identity {};
    using Ledger=ActorRetirementLedgerV1;
public:
    class PoolToken {
        friend class PoolRetirementRegistryV1;
        std::shared_ptr<const Identity> owner_;
        std::size_t index_;
        PoolToken(std::shared_ptr<const Identity> owner,std::size_t index) noexcept
            :owner_(std::move(owner)),index_(index){}
    public:
        PoolToken(const PoolToken&)=default;
        PoolToken& operator=(const PoolToken&)=default;
    };
    struct Snapshot {
        bool closed,retired;
        std::size_t reserved_bytes;
        std::vector<ActorIoBufferPoolV1::Snapshot> pools;
        Ledger::RetirementDebt debt;
    };
    PoolRetirementRegistryV1(std::size_t max_pools,std::size_t max_storage,
                             std::size_t obligations,std::size_t io_bytes)
        :ledger_(obligations,io_bytes),max_pools_(max_pools),max_storage_(max_storage){
        if(!max_pools||max_pools>4096||!max_storage)throw std::invalid_argument("registry bounds");
        pools_.reserve(max_pools);
    }
    PoolToken register_pool(std::size_t slots,std::size_t extent){
        std::lock_guard<std::mutex> lock(mutex_);
        require_open();
        if(pools_.size()==max_pools_)throw std::logic_error("registry full");
        if(!slots||slots>4096||!extent||extent>(max_storage_-reserved_)/slots)
            throw std::invalid_argument("registry storage budget");
        auto pool=std::make_unique<ActorIoBufferPoolV1>(slots,extent);
        auto index=pools_.size();
        pools_.push_back(std::move(pool));reserved_+=slots*extent;
        return PoolToken(owner_,index);
    }
    Ledger::Ticket begin_handler(){
        std::lock_guard<std::mutex> lock(mutex_);require_open();return ledger_.begin_handler();
    }
    void finish_handler(const Ledger::Ticket& ticket){ledger_.finish_handler(ticket);}
    std::unique_ptr<ActorPooledIoV1> launch(const PoolToken& token,const Ledger::Ticket& handler){
        std::lock_guard<std::mutex> lock(mutex_);require_open();
        if(token.owner_!=owner_||token.index_>=pools_.size())throw std::logic_error("foreign pool");
        return std::make_unique<ActorPooledIoV1>(*pools_[token.index_],ledger_,handler);
    }
    bool close(){
        std::lock_guard<std::mutex> lock(mutex_);
        if(closed_)return false;
        closed_=true;ledger_.close();for(auto& pool:pools_)pool->close();return true;
    }
    bool try_retire(){
        std::lock_guard<std::mutex> lock(mutex_);
        if(!closed_)return false;
        if(retired_)return true;
        bool clean=true;
        for(auto& pool:pools_)if(!pool->release_storage())clean=false;
        if(!clean||!ledger_.try_retire())return false;
        retired_=true;return true;
    }
    // Diagnostics are not atomic across independent worker settlement.
    Snapshot snapshot() const {
        std::lock_guard<std::mutex> lock(mutex_);
        Snapshot s{closed_,retired_,reserved_,{},ledger_.retirement_debt()};
        s.pools.reserve(pools_.size());for(auto& pool:pools_)s.pools.push_back(pool->snapshot());
        return s;
    }
private:
    void require_open() const {if(closed_)throw std::logic_error("registry closed");}
    mutable std::mutex mutex_;
    Ledger ledger_;
    const std::shared_ptr<const Identity> owner_=std::make_shared<Identity>();
    const std::size_t max_pools_,max_storage_;
    std::vector<std::unique_ptr<ActorIoBufferPoolV1>> pools_;
    std::size_t reserved_=0;
    bool closed_=false,retired_=false;
};
} // namespace atto::host
