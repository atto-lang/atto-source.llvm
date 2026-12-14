#include "TenantVmCpuAccounting.hpp"
#include <cassert>
#include <thread>
#include <array>
#include <iostream>
using namespace oreslang::runtime::vm::internal;
int main() {
    constexpr auto max = std::numeric_limits<std::uint64_t>::max();
    static_assert(saturating_cpu_add(max-1, 2) == max);
    static_assert(saturating_cpu_add(max, 0) == max);
    static_assert(!cpu_budget_exceeded(max, 0));
    static_assert(!cpu_budget_exceeded(max, max));
    static_assert(!cpu_budget_exceeded(1000000, 1));
    static_assert(cpu_budget_exceeded(1000001, 1));
    std::uint64_t cases=0;
    for (std::uint64_t budget=1; budget<=1000; ++budget) {
        auto boundary=budget*cpu_ns_per_ms;
        for (std::uint64_t d=0;d<=20;++d) {
            assert(cpu_budget_exceeded(boundary+d,budget)==(d>0));
            assert(!cpu_budget_exceeded(boundary-d,budget));
            cases+=2;
        }
    }
    assert(cpu_budget_exceeded(max, max/cpu_ns_per_ms));
    assert(!cpu_budget_exceeded(max, max/cpu_ns_per_ms+1));
    for (std::uint64_t a=0;a<128;++a) for (std::uint64_t b=0;b<128;++b) {
        assert(saturating_cpu_add(a,b)==a+b);
        assert(saturating_cpu_add(max-a,b)==(b>a?max:max-a+b));
        cases+=2;
    }
    std::atomic<std::uint64_t> counter{0};
    auto run=[&] { std::array<std::thread,8> workers; for(auto& w:workers) w=std::thread([&]{for(int i=0;i<10000;++i) charge_cpu(counter,1);}); for(auto& w:workers)w.join(); };
    run(); assert(counter.load()==80000);
    counter.store(max-40000); run(); assert(counter.load()==max);
    std::cout << "PASS: " << cases << " arithmetic cases; 160000 concurrent charges\n";
}
