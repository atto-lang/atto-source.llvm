#include "scoped_loans.hpp"
#include <cassert>
#include <iostream>
#include <stdexcept>
using atto::loan_reference::ScopedLoans;
int main(){
    ScopedLoans s;
    assert(!s.use(0,'P'));
    assert(s.with_scope([&](auto& a){
        assert(a.use(0,'P'));
        auto before=a.snapshot();
        assert(a.with_scope([&](auto& b){
            assert(!b.use(2,'M'));
            assert(b.use(1,'M'));
            auto nested=b.snapshot();
            bool called=false;
            assert(!b.with_scope([&](auto&){called=true;}));
            assert(!called&&b.snapshot()==nested);
        }));
        assert(a.snapshot()==before);
        assert(a.use(1,'R')&&!a.use(2,'T'));
        try{a.with_scope([&](auto& b){assert(b.use(1,'T'));throw std::runtime_error("inner");});assert(false);}catch(const std::runtime_error&){}
        assert(!a.use(1,'R')&&!a.use(2,'M'));
    }));
    assert(!s.use(0,'R'));
    try{s.with_scope([&](auto& a){assert(a.use(2,'M'));throw std::runtime_error("outer");});assert(false);}catch(const std::runtime_error&){}
    assert(s.with_scope([&](auto& a){assert(a.use(0,'T')&&!a.use(1,'R'));}));
    assert(s.with_scope([&](auto& a){assert(!a.use(2,'R')&&!a.use(1,'R'));}));
    std::cout<<"Scoped API: depth exhaustion, outer retention, alias conflict, inner/outer exceptions, permanent moves PASS\n";
}
