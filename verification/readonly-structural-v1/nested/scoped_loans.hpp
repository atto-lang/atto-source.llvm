#pragma once
#include "loan_stack.hpp"
#include <functional>
#include <type_traits>
#include <utility>
namespace atto::loan_reference {
// Thread-confined reference API: the raw frame operations and guard cannot
// escape. Callbacks execute synchronously; only lexical nesting is supported.
class ScopedLoans {
    Loans state_;
public:
    ScopedLoans()=default;
    ScopedLoans(const ScopedLoans&)=delete;
    ScopedLoans& operator=(const ScopedLoans&)=delete;
    template<class F> bool with_scope(F&& callback) {
        static_assert(std::is_void_v<std::invoke_result_t<F,ScopedLoans&>>,
                      "scope callback must return void");
        Loans::Scope guard(state_);
        if(!guard)return false;
        std::invoke(std::forward<F>(callback),*this);
        return true;
    }
    bool use(unsigned handle,char op) noexcept {return state_.use(handle,op);}
    unsigned snapshot() const noexcept {return state_.snapshot();}
};
}
