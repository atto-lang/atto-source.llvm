#include "oreslang/runtime/CudaSystemDriver.hpp"
#include <exception>
#include <iostream>
int main() {
    try {
        // This process never establishes a CUDA context, so the driver must
        // refuse, with or without CUDA hardware. No guest code runs here.
        oreslang::cuda_aot::SystemDriver api;
        std::cerr << "cuda-driver-admitted-without-context:sm=" << api.current_sm() << '\n';
        return 1;
    } catch (const std::exception& refusal) {
        std::cout << "cuda-driver-refused-without-context:" << refusal.what() << '\n';
    }
    return 0;
}
