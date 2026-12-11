#include "ErrorRootArenaV1.hpp"
#include <cstdlib>
#include <iostream>
using atto::error_root_v1::Arena;
using atto::error_root_v1::Status;
int main() {
    using A = Arena<2,5>;
    std::size_t cases{}, checks{}, accepted{}, rejected{};
    const auto check = [&](bool ok) { ++checks; if (!ok) std::abort(); };
    for (bool exceptional: {false,true}) for (std::size_t dst: {0U,3U,4U,5U}) {
        std::size_t count = 1;
        for (std::size_t len = 0; len <= 3; ++len, count *= 6) for (std::size_t n = 0; n < count; ++n) {
            A a, b;
            const auto x=a.allocate(0,9).token, y=a.allocate(1,9).token;
            const auto p=a.pin(x,2).token, w=a.pin(x,3).token;
            const auto stale=a.pin(y,4).token; if (a.release(stale)!=Status::Ok) std::abort();
            const auto foreign=b.allocate(0,99).token;
            const std::array<A::Token,6> tokens{x,y,p,w,stale,foreign};
            std::array<A::Token,3> cleanup{};
            std::array<std::size_t,3> indices{};
            auto v=n;
            for (std::size_t i=0;i<len;++i) {indices[i]=v%6;v/=6;cleanup[i]=tokens[indices[i]];}
            auto expected=Status::Ok;
            if (exceptional) expected=dst==5?Status::Bounds:dst!=4?Status::Occupied:Status::Ok;
            std::array<bool,4> seen{};
            if(expected==Status::Ok) for(std::size_t i=0;i<len;++i) {
                const auto idx=indices[i];
                expected=idx==4?Status::Stale:idx==5?Status::Foreign:exceptional&&idx==2?Status::PreservedRoot:seen[idx]?Status::DuplicateRoot:Status::Ok;
                if(expected!=Status::Ok)break;
                seen[idx]=true;
            }
            const std::span<const A::Token> input(cleanup.data(),len);
            const auto outcome=exceptional?a.settle_exit(p,dst,input):A::Outcome{a.release_scope(input)};
            ++cases; check(outcome.status==expected);
            if(expected==Status::Ok)++accepted;else ++rejected;
            std::array<A::Token,5> live{}; std::array<int,5> ids{}; std::size_t live_n{};
            const std::array<int,4> identity{0,1,0,0};
            for(std::size_t i=0;i<4;++i){
                const bool alive=expected!=Status::Ok||(!seen[i]&&!(exceptional&&i==2));
                std::uint64_t message=123;const auto status=a.message(tokens[i],message);
                check(alive?status==Status::Ok&&message==9:status==Status::Stale&&message==123);
                if(alive){live[live_n]=tokens[i];ids[live_n++]=identity[i];}
            }
            if(expected==Status::Ok&&exceptional){live[live_n]=outcome.token;ids[live_n++]=0;}
            std::array<bool,2> cells{};for(std::size_t i=0;i<live_n;++i)cells[static_cast<std::size_t>(ids[i])]=true;
            check(a.live_cells()==static_cast<std::size_t>(cells[0])+static_cast<std::size_t>(cells[1]));
            for(std::size_t i=0;i<live_n;++i)for(std::size_t j=0;j<live_n;++j){bool same=false;check(a.same_identity(live[i],live[j],same)==Status::Ok&&same==(ids[i]==ids[j]));}
            if(a.release_scope({live.data(),live_n})!=Status::Ok)std::abort();
            check(a.live_cells()==0);
        }
    }
    check(cases==2072&&accepted==180&&rejected==1892);
    std::cout << "PASS " << cases << " cases, " << checks << " assertions, " << accepted << " admitted, " << rejected << " rejected; REFERENCE_ONLY\n";
}
