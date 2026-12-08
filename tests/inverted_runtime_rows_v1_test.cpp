#include "InvertedRuntimeRowsV1.hpp"
#include <cstdint>
#include <limits>
#include <stdexcept>
using oreslang::dop::mir::InvertedRuntimeRowsV1;
void check(bool value) { if (!value) throw std::runtime_error("runtime rows regression"); }
template<class E, class F> void reject(F fn) {
    try { fn(); } catch (const E&) { return; }
    throw std::runtime_error("expected denial");
}
int main() {
    reject<std::invalid_argument>([]{ InvertedRuntimeRowsV1 rows(0); });
    constexpr std::size_t capacity=65536;
    InvertedRuntimeRowsV1 rows(capacity);
    check(rows.length()==0 && rows.capacity()==capacity);
    reject<std::out_of_range>([&]{ rows.check_row(0); });
    for(std::size_t i=0;i<capacity;++i) {
        check(rows.append()==i && rows.length()==i+1);
        rows.check_row(i);
        reject<std::out_of_range>([&]{ rows.check_row(i+1); });
    }
    for(std::size_t i=0;i<1048576;++i) rows.check_row(i%capacity);
    reject<std::out_of_range>([&]{ (void)rows.append(); });
    reject<std::out_of_range>([&]{ rows.check_row(std::numeric_limits<std::size_t>::max()); });
    check(rows.length()==capacity);
    InvertedRuntimeRowsV1 huge(std::numeric_limits<std::size_t>::max());
    check(huge.append()==0 && huge.length()==1);
}
