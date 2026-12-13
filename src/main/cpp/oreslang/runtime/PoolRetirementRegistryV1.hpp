#pragma once
#include "ActorPooledIoV1.hpp"
#include <memory>
#include <mutex>
#include <vector>
#include <utility>

namespace atto::host {
// HOST_ONLY exclusive registry. Admission and close share one gate.
// Work owns its ledger lifetime independently of the registry. No callbacks
// execute under the registry gate; trusted views cannot escape their calls.
class PoolRetirementRegistryV1 final {
    using Ledger=ActorRetirementLedgerV1;
    using Pool=ActorIoBufferPoolV1;
    struct Identity {};
public:
    class PoolToken {
        friend class PoolRetirementRegistryV1;
        std::shared_ptr<const Identity> owner_;
        std::size_t index_;
        PoolToken(std::shared_ptr<const Identity> owner,std::size_t index)
            : owner_(std::move(owner)),index_(index){}
    public:
        PoolToken(const PoolToken&)=default;
        PoolToken& operator=(const PoolToken&)=default;
    };
    class Work final {
        friend class PoolRetirementRegistryV1;
        // Declaration order ensures the underlying work dies before the ledger.
        std::shared_ptr<Ledger> ledger_;
        ActorPooledIoV1 work_;
        Work(Pool& pool,std::shared_ptr<Ledger> ledger,const Ledger::Ticket& handler)
            : ledger_(std::move(ledger)),work_(pool,*ledger_,handler){}
    public:
        Work(const Work&)=delete;
        Work& operator=(const Work&)=delete;
        bool request_cancel(){return work_.request_cancel();}
        template<class Operation> void run(Operation&& operation){work_.run(std::forward<Operation>(operation));}
        template<class Callback> std::exception_ptr settle(Callback&& callback){return work_.settle(std::forward<Callback>(callback));}
        void fail_submission(std::exception_ptr error){work_.fail_submission(error);}
    };
    PoolRetirementRegistryV1(std::size_t max_pools,std::size_t max_storage,
                             std::size_t obligations,std::size_t io_bytes)
        : max_pools_(checked_pools(max_pools)),max_storage_(checked_storage(max_storage)),
          ledger_(std::make_shared<Ledger>(obligations,io_bytes)){pools_.reserve(max_pools_);}
    PoolRetirementRegistryV1(const PoolRetirementRegistryV1&)=delete;
    PoolRetirementRegistryV1& operator=(const PoolRetirementRegistryV1&)=delete;
    PoolToken register_pool(std::size_t slots,std::size_t extent){
        std::lock_guard<std::mutex> lock(gate_);
        if(closed_)throw std::logic_error("registry closed");
        if(pools_.size()==max_pools_)throw std::logic_error("registry full");
        if(!slots||slots>4096||!extent||extent>(max_storage_-reserved_)/slots)
            throw std::invalid_argument("registry storage budget");
        auto pool=std::make_unique<Pool>(slots,extent);
        auto token=PoolToken(identity_,pools_.size());
        pools_.push_back(std::move(pool));reserved_+=slots*extent;
        return token;
    }
    Ledger::Ticket begin_handler(){
        std::lock_guard<std::mutex> lock(gate_);
        if(closed_)throw std::logic_error("registry closed");
        return ledger_->begin_handler();
    }
    void finish_handler(const Ledger::Ticket& handler){ledger_->finish_handler(handler);}
    std::unique_ptr<Work> launch(const PoolToken& pool,const Ledger::Ticket& handler){
        std::lock_guard<std::mutex> lock(gate_);
        if(closed_)throw std::logic_error("registry closed");
        if(pool.owner_!=identity_||pool.index_>=pools_.size())throw std::logic_error("foreign pool");
        return std::unique_ptr<Work>(new Work(*pools_[pool.index_],ledger_,handler));
    }
    bool close(){
        std::lock_guard<std::mutex> lock(gate_);
        if(closed_)return false;
        closed_=true;ledger_->close();
        for(auto& pool:pools_)pool->close();
        return true;
    }
    bool try_retire(){
        std::lock_guard<std::mutex> lock(gate_);
        if(!closed_)return false;
        if(retired_)return true;
        bool clean=true;
        for(auto& pool:pools_)if(!pool->release_storage())clean=false;
        if(!clean||!ledger_->try_retire())return false;
        retired_=true;return true;
    }
    // Diagnostic only; worker settlement may interleave individual snapshots.
    struct Snapshot {
        bool closed,retired;
        std::size_t reserved_bytes;
        std::vector<Pool::Snapshot> pools;
        Ledger::RetirementDebt debt;
    };
    Snapshot snapshot() const {
        std::lock_guard<std::mutex> lock(gate_);
        Snapshot result{closed_,retired_,reserved_,{},ledger_->retirement_debt()};
        result.pools.reserve(pools_.size());
        for(const auto& pool:pools_)result.pools.push_back(pool->snapshot());
        return result;
    }
private:
    static std::size_t checked_pools(std::size_t n){if(!n||n>4096)throw std::invalid_argument("registry bounds");return n;}
    static std::size_t checked_storage(std::size_t n){if(!n)throw std::invalid_argument("registry bounds");return n;}
    const std::size_t max_pools_,max_storage_;
    const std::shared_ptr<const Identity> identity_=std::make_shared<Identity>();
    const std::shared_ptr<Ledger> ledger_;
    std::vector<std::unique_ptr<Pool>> pools_;
    std::size_t reserved_=0;
    bool closed_=false,retired_=false;
    mutable std::mutex gate_;
};
} // namespace atto::host
