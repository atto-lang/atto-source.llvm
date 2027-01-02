#include "oreslang/backend/DurableCounterV1Guest.hpp"
#include <iostream>
#include <iterator>

int main() {
    try {
        std::string source(std::istreambuf_iterator<char>{std::cin},{});
        std::cout << oreslang::emit_durable_counter_v1_ir(source);
        return std::cout ? 0 : 1;
    } catch (const std::invalid_argument &e) {
        std::cerr << e.what() << '\n';
        return 2;
    }
}
