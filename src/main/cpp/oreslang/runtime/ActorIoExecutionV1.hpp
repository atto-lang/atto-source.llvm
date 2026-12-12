#pragma once
#include "ActorRetirementLedgerV1.hpp"
#include <atomic>
#include <exception>
#include <utility>
#include <vector>

namespace atto::host {
// Trusted worker bridge, not an OS cancellation mechanism. The operation must
// return or throw only once all accesses to its buffer have physically stopped.
// A failed worker submission can publish an explicit error before execution.
// An abandoned execution leaves the ledger fail-closed.
class ActorIoExecutionV1 final {
    using Ledger=ActorRetirementLedgerV1;
public:
    struct Completion {
        Ledger::Ticket ticket;
        std::vector<std::uint8_t> buffer;
        std::exception_ptr error;
    };
    ActorIoExecutionV1(Ledger& ledger,const Ledger::Ticket& handler,std::vector<std::uint8_t> buffer)
        : ledger_(ledger), buffer_(std::move(buffer)), ticket_(ledger_.launch_io(handler)) {}
    ActorIoExecutionV1(const ActorIoExecutionV1&)=delete;
    ActorIoExecutionV1& operator=(const ActorIoExecutionV1&)=delete;
    // Only intent; does not interrupt the worker or discharge its credit.
    bool request_cancel(){return ledger_.request_cancel(ticket_);}
    // Only a definitively rejected submission may use this path. It claims
    // the same once-only gate as run, so a late worker cannot touch the buffer.
    Completion fail_submission(std::exception_ptr error){
        if(!error)throw std::invalid_argument("submission error required");
        return run([&](auto&){std::rethrow_exception(error);});
    }
    template<class Operation> Completion run(Operation&& operation){
        if(started_.exchange(true))throw std::logic_error("already started");
        std::exception_ptr error;
        try{std::forward<Operation>(operation)(buffer_);}catch(...){error=std::current_exception();}
        Completion result{ticket_,std::move(buffer_),std::move(error)};
        // The worker has stopped accessing storage before publication.
        ledger_.complete_io(ticket_);
        return result;
    }
private:
    // The caller must keep the ledger and execution alive until run returns.
    Ledger& ledger_;
    std::vector<std::uint8_t> buffer_;
    const Ledger::Ticket ticket_;
    std::atomic<bool> started_{false};
};
} // namespace atto::host
