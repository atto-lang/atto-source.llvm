#include "oreslang/runtime/NativePubSubRegistryBinding.hpp"
#include <atomic>
#include <cstdint>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <thread>
using oreslang::runtime::detail::NativePubSubRegistryBinding;
static void check(bool ok) { if (!ok) throw std::logic_error("binding invariant"); }
static bool admit(NativePubSubRegistryBinding& b, std::uint64_t id) {
    try { b.bind(id); return true; }
    catch (const std::logic_error&) { return false; }
}
int main() {
    for (int i=0;i<256;++i) {
        NativePubSubRegistryBinding b;
        check(!admit(b,0));
        std::atomic<unsigned> ready{0};
        bool a=false,c=false;
        std::thread x([&]{ ++ready; while(ready.load()!=2) std::this_thread::yield(); a=admit(b,1); });
        std::thread y([&]{ ++ready; while(ready.load()!=2) std::this_thread::yield(); c=admit(b,2); });
        x.join(); y.join();
        check(a!=c);
        check(admit(b,a?1:2));
        check(!admit(b,a?2:1));
        check(!admit(b,std::numeric_limits<std::uint64_t>::max()));
    }
    for(int i=0;i<128;++i) {
        NativePubSubRegistryBinding b;
        bool a=false,c=false;
        std::thread x([&]{ a=admit(b,7); });
        std::thread y([&]{ c=admit(b,7); });
        x.join(); y.join();
        check(a&&c&&!admit(b,8));
    }
    std::cout << "BINDING_PASS distinct_races=256 same_identity_races=128 zero_rejected=256 foreign_rejected=640\n";
}
