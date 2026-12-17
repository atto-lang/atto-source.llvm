#include "oreslang/runtime/GpuTypedLaunchIr.hpp"
#include <cstdint>
#include <iostream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

using namespace oreslang::gpu;
using namespace oreslang::gpu::typed_ir;

static Request request(const std::vector<BufferView>& views) {
    Request r{{"oracle", {}, {Effect::DeviceRead, Effect::DeviceWrite}, true},
        {}, {"tenant", "gpu", "queue", 1}, Physical{{1,1,1},{1,1,1}},
        0, {{65535,65535,65535},{1024,1024,64},1024,49152}, 60, 1};
    for (const auto& v : views) {
        r.kernel.parameters.push_back(v.access == Access::Read
            ? Parameter::ReadF32 : Parameter::WriteF32);
        r.arguments.emplace_back(v);
    }
    return r;
}
static bool oracle(const std::vector<BufferView>& views) {
    for (int cell = 0; cell < 5; ++cell) {
        int readers = 0, writers = 0;
        for (const auto& v : views) {
            if (4 * cell >= v.offset && 4 * cell < v.offset + v.length) {
                if (v.access == Access::Read) ++readers;
                else ++writers;
            }
        }
        if (writers > 1 || (writers == 1 && readers > 0)) return false;
    }
    return true;
}
int main(int argc, char** argv) {
    auto bad = request({{"tenant","gpu","allocation",1,20,0,4,static_cast<Access>(99)}});
    try {
        (void)verify(bad);
        std::cerr << "INVALID_ACCESS_ACCEPTED\n";
        return 42;
    } catch (const std::invalid_argument& e) {
        if (std::string_view(e.what()).find("GPU-LAUNCH-005: invalid device-buffer access mode") != 0)
            throw;
    }
    if (argc == 2 && std::string_view(argv[1]) == "--probe") return 0;
    std::vector<BufferView> domain;
    for (int start = 0; start < 5; ++start)
        for (int end = start + 1; end <= 5; ++end)
            for (auto access : {Access::Read, Access::Write, Access::ReadWrite})
                domain.push_back({"tenant","gpu","allocation",1,20,4*start,4*(end-start),access});
    std::uint64_t checked = 0, admitted = 0;
    const auto run = [&](const std::vector<BufferView>& views) {
        bool actual = true;
        try { if (verify(request(views)).executable()) throw std::runtime_error("unexpected authority"); }
        catch (const std::invalid_argument& e) {
            if (std::string_view(e.what()).find("GPU-LAUNCH-005: overlapping mutable device loans") != 0)
                throw;
            actual = false;
        }
        if (actual != oracle(views)) throw std::runtime_error("independent byte oracle disagreement");
        ++checked;
        if (actual) ++admitted;
    };
    for (const auto& a : domain)
        for (const auto& b : domain) {
            run({a,b});
            for (const auto& c : domain) run({a,b,c});
        }
    if (checked != 93150 || admitted != 10292) throw std::runtime_error("Java parity count mismatch");
    std::cout << "HOST_ONLY checks=" << checked << " accepted=" << admitted
              << " rejected=" << checked-admitted << " gpu_executed=false\n";
}
