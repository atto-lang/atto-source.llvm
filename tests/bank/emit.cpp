// Exercise the restricted frontend directly, without the full compiler CLI.
#include "oreslang/backend/DurableCounterV1Guest.hpp"
#include <iostream>
#include <iterator>

int main() {
    std::string source(std::istreambuf_iterator<char>(std::cin), {});
    try {
        std::cout << oreslang::emit_durable_counter_v1_ir(source);
    } catch (const std::invalid_argument& e) {
        std::cerr << e.what() << '\n';
        return 2;
    }
}
