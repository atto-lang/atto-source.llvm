#pragma once
#include "oreslang/runtime/NativeBufferedStdio.hpp"
#include <array>
#include <optional>
#include <functional>
namespace oreslang::runtime {
// Trusted serialized owner only. No guest-visible descriptor or OS discovery.
// Binding is immutable; physical operations enumerate each distinct queue once.
class NativeStdioOutputs final {
public:
    enum class Endpoint { Out, Err, Meta };
    using Queue=NativeBufferedStdio;
private:
    Queue out_,err_;
    std::optional<Queue> meta_;
public:
    explicit NativeStdioOutputs(bool dedicated=false,std::size_t records=1024,
        std::size_t bytes=4194304,std::size_t waiters=64,std::size_t pending=1048576)
        :out_(records,bytes,waiters,pending),err_(records,bytes,waiters,pending) {
        if(dedicated)meta_.emplace(records,bytes,waiters,pending);
    }
    NativeStdioOutputs(const NativeStdioOutputs&)=delete;
    NativeStdioOutputs& operator=(const NativeStdioOutputs&)=delete;
    bool dedicated() const noexcept {return meta_.has_value();}
    Queue& queue(Endpoint e) {
        switch(e){
            case Endpoint::Out:return out_;
            case Endpoint::Err:return err_;
            case Endpoint::Meta:return meta_?*meta_:err_;
        }
        throw std::invalid_argument("invalid output endpoint");
    }
    template<class F> void each_physical(F&& f) {
        f(out_);f(err_);if(meta_)f(*meta_);
    }
    void seal() noexcept {each_physical([](Queue& q){q.seal();});}
    void abort() noexcept {each_physical([](Queue& q){q.abort();});}
};
}
