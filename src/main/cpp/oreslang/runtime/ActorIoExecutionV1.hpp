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
    // Fixed-extent worker view. Trusted operations must not retain the view
    // or data pointer after returning; raw pointer access is not sandboxed.
    class BufferView final {
        friend class ActorIoExecutionV1;
        std::uint8_t* const data_;
        const std::size_t size_;
        BufferView(std::uint8_t* data,std::size_t size) noexcept : data_(data),size_(size) {}
    public:
        BufferView(const BufferView&)=delete;
        BufferView& operator=(const BufferView&)=delete;
        std::size_t size() const noexcept {return size_;}
        std::uint8_t* data() const noexcept {return data_;}
        std::uint8_t& operator[](std::size_t i) const {
            if(i>=size_)throw std::out_of_range("worker buffer extent");
            return data_[i];
        }
    };
    struct Completion {
        Ledger::Ticket ticket;
        std::vector<std::uint8_t> buffer;
        std::exception_ptr error;
    };
    ActorIoExecutionV1(Ledger& ledger,const Ledger::Ticket& handler,std::vector<std::uint8_t> buffer)
        : ledger_(ledger), buffer_(std::move(buffer)), ticket_(ledger_.launch_io(handler,buffer_.size())) {}
    struct AllocateBuffer {};
    // Explicit tag avoids changing existing brace-initialized vector calls.
    ActorIoExecutionV1(Ledger& ledger,const Ledger::Ticket& handler,AllocateBuffer,std::size_t bytes)
        : ActorIoExecutionV1(ledger,ledger.allocate_io(handler,bytes)) {}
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
        BufferView view(buffer_.data(),buffer_.size());
        try{std::forward<Operation>(operation)(view);}catch(...){error=std::current_exception();}
        Completion result{ticket_,std::move(buffer_),std::move(error)};
        // The worker has stopped accessing storage before publication.
        ledger_.complete_io(ticket_);
        return result;
    }
private:
    ActorIoExecutionV1(Ledger& ledger,std::pair<std::vector<std::uint8_t>,Ledger::Ticket> admitted)
        : ledger_(ledger),buffer_(std::move(admitted.first)),ticket_(std::move(admitted.second)) {}
    // The caller must keep the ledger and execution alive until run returns.
    Ledger& ledger_;
    std::vector<std::uint8_t> buffer_;
    const Ledger::Ticket ticket_;
    std::atomic<bool> started_{false};
};
} // namespace atto::host
