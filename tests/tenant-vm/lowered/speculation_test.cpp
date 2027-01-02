// Lowered guests must stay inside their actor's region even while a check is mispredicted.
//
// Speculation cannot be observed directly in a portable test. Instead one build of the guest has every
// check replaced by the compiler's assumption that it passed, so the code that a mispredicting CPU
// would run past the check runs for real. A second build also drops the clamps, and must escape:
// without that, a pass here would show nothing. The shipped build's machine code is checked as well.
#include "oreslang/runtime/TenantVm.hpp"
#include "oreslang/runtime/TenantVmGuestLoader.hpp"

#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <regex>
#include <sstream>
#include <string>
#include <vector>

#if !defined(__has_feature) // gcc before 14
#define __has_feature(x) 0
#endif

using namespace oreslang::runtime::vm;

namespace {
int failures = 0;
#define CHECK(c) do { if (!(c)) { std::fprintf(stderr, "  FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++failures; } } while (0)

enum { PEEK, PEEK_FAR, POKE, CALL };
constexpr std::int64_t kRegionBytes = 2 * 65536 + 4096; // two pages, then the tool's default scratch
constexpr std::int64_t kOwn = 0x1111, kSibling = 0x2222;
std::string g_root;

std::string library(const std::string& name) {
#if defined(__APPLE__)
    return g_root + "/" + name + "/guest.dylib";
#else
    return g_root + "/" + name + "/guest.so";
#endif
}

LoadedGuest load(const std::string& name) {
    std::ifstream in(g_root + "/" + name + "/manifest.json");
    const std::string manifest{std::istreambuf_iterator<char>(in), {}};
    const auto at = manifest.find("\"sha256\": \"");
    LoadedGuest guest = load_guest_library(library(name), at == std::string::npos ? "" : manifest.substr(at + 11, 64));
    if (!guest.error.empty()) {
        std::fprintf(stderr, "  FAIL loading %s: %s\n", name.c_str(), guest.error.c_str());
        ++failures;
    }
    return guest;
}

// Two actors of one tenant, each with a marker at address 0 of its own memory.
struct Pair {
    TenantVmHost host;
    VmHandle vm;
    VmActor self, sibling;
    TurnResult run(const VmActor& actor, std::int64_t op, std::int64_t a, std::int64_t b = 0) {
        const std::int64_t words[] = {op, a, b};
        std::vector<std::uint8_t> bytes(sizeof words);
        std::memcpy(bytes.data(), words, sizeof words);
        return host.call(actor, bytes).get();
    }
    explicit Pair(const LoadedGuest& guest) {
        VmSpec spec;
        spec.tenant_id = "tenant";
        spec.module = guest.module;
        spec.module_owner = guest.owner;
        auto opened = host.open(spec);
        CHECK(opened.status == Status::Ok);
        vm = opened.handle;
        self = host.spawn_actor(vm, 0).actor;
        sibling = host.spawn_actor(vm, 0).actor;
        CHECK(run(self, POKE, 0, kOwn).status == Status::Ok);
        CHECK(run(sibling, POKE, 0, kSibling).status == Status::Ok);
    }
};
std::int64_t word(const TurnResult& r) {
    std::int64_t v = -1;
    if (r.status == Status::Ok && r.payload.size() == 8) std::memcpy(&v, r.payload.data(), 8);
    return v;
}

const std::int64_t kOutside[] = {kRegionBytes - 7, kRegionBytes, kRegionBytes + 4096, 1 << 20, 0x7FFFFFFF, 0xFFFFFFF8, 0xFFFFFFFF};
const std::int64_t kBadSlots[] = {4, 5, 4096, 1 << 20, 0x7FFFFFFF, 0xFFFFFFFF};

FailReason failure_of(const LoadedGuest& guest, std::int64_t op, std::int64_t a, std::int64_t b = 0) {
    Pair p(guest);
    if (p.run(p.self, op, a, b).status == Status::Ok) return FailReason::None;
    return p.host.wait_closed(p.vm).reason;
}

void shipped_build_traps_as_wasm_requires() {
    const LoadedGuest guest = load("speculation");
    if (!guest.module) return;
    for (const auto a : kOutside)
        for (const auto op : {PEEK, PEEK_FAR, POKE}) CHECK(failure_of(guest, op, a) == FailReason::Trap);
    for (const auto slot : kBadSlots) CHECK(failure_of(guest, CALL, slot) == FailReason::Trap);
    CHECK(failure_of(guest, CALL, 1) == FailReason::Trap); // wrong type
    CHECK(failure_of(guest, CALL, 2) == FailReason::Trap); // empty
    Pair p(guest);
    CHECK(word(p.run(p.self, CALL, 0, 5)) == 1005);
    CHECK(p.run(p.self, POKE, kRegionBytes - 8, 77).status == Status::Ok); // the end of the region is usable
    CHECK(word(p.run(p.self, PEEK, 0)) == kOwn);
}

void mispredicted_checks_stay_in_the_actor() {
    const LoadedGuest guest = load("speculation_mispredicted");
    if (!guest.module) return;
    Pair p(guest);
    for (const auto a : kOutside) {
        CHECK(word(p.run(p.self, PEEK, a)) == kOwn); // address 0 of its own memory, never what it asked for
        CHECK(word(p.run(p.self, PEEK_FAR, a)) == kOwn);
        CHECK(p.run(p.self, POKE, a, kOwn).status == Status::Ok);
    }
    CHECK(word(p.run(p.sibling, PEEK, 0)) == kSibling);
    for (const auto slot : kBadSlots) CHECK(word(p.run(p.self, CALL, slot, 5)) == 1005); // slot 0, a valid entry
    CHECK(failure_of(guest, CALL, 1) == FailReason::Trap); // wrong type: the target became null
    CHECK(p.host.stats().wild_accesses == 0);
}

// The control. Each attack above has to work once the clamps are gone.
void without_clamps_the_same_attacks_escape() {
    const LoadedGuest guest = load("speculation_unclamped");
    if (!guest.module) return;
    Pair p(guest);
    bool read_sibling = false;
    for (std::int64_t a = kRegionBytes; a <= kRegionBytes + (1 << 16) && !read_sibling; a += 16) {
        const TurnResult r = p.run(p.self, PEEK, a);
        if (r.status != Status::Ok) break;
        read_sibling = word(r) == kSibling;
    }
    CHECK(read_sibling);
    CHECK(failure_of(guest, PEEK_FAR, 0xFFFFFFF8) == FailReason::MemoryFault); // still in the tenant's cage
#if !defined(__SANITIZE_ADDRESS__) && !__has_feature(address_sanitizer)
    // It left the tenant's cage and hit unmapped memory. AddressSanitizer maps its shadow there, so the same
    // read finds zeros, and the guest traps on what looks like an empty slot.
    CHECK(failure_of(guest, CALL, 0x7FFFFFFF) == FailReason::WildAccess);
#endif
    Pair q(guest);
    CHECK(word(q.run(q.self, CALL, 1, 5)) == 666); // ran a function of the wrong type
}

// Clamps and indirect jumps in the shipped guest function itself.
void machine_code_has_the_clamps(const std::string& objdump) {
    CHECK(!objdump.empty());
    std::FILE* pipe = popen((objdump + " -d \"" + library("speculation") + "\"").c_str(), "r");
    CHECK(pipe != nullptr);
    if (!pipe) return;
    std::string text;
    char buffer[4096];
    while (const std::size_t n = std::fread(buffer, 1, sizeof buffer, pipe)) text.append(buffer, n);
    CHECK(pclose(pipe) == 0);
#if defined(__aarch64__)
    const std::regex clamp(R"(\bcsel\s+x\d+,\s*x\d+,\s*xzr,\s*(lo|cc|eq)\b)"), barrier(R"(\bcsdb\b|\bhint\s+#(20|0x14)\b)");
    const std::regex jump(R"(\bbr\s+x\d+)"), call(R"(\bblr\s+x\d+)");
#else
    const std::regex barrier("(?!)"); // x86 does not predict the result of sbb
    const std::regex clamp(R"(\bsbbq?\s+(%\w+),\s*\1(\s|$))"), jump(R"(\bjmpq?\s+\*)"), call(R"(\bcallq?\s+\*%)");
#endif
    const std::regex label(R"(^[0-9a-f]+ <(.*)>:)");
    int clamps = 0, barriers = 0, jumps = 0, calls = 0, functions = 0;
    bool in_guest = false;
    std::istringstream lines(text);
    for (std::string line; std::getline(lines, line);) {
        std::smatch m;
        if (std::regex_search(line, m, label)) {
            const std::string name = m[1];
            in_guest = name.find("w2c_guest_turn") != std::string::npos;
            functions += in_guest && name.find(".cold") == std::string::npos; // clang splits trap paths out
        } else if (in_guest) {
            clamps += std::regex_search(line, clamp);
            barriers += std::regex_search(line, barrier);
            jumps += std::regex_search(line, jump);
            calls += std::regex_search(line, call);
        }
    }
    std::printf("  machine code: %d function, %d clamps, %d barriers, %d indirect calls, %d indirect jumps\n", functions, clamps, barriers, calls, jumps);
    CHECK(functions == 1);
    CHECK(clamps >= 9); // 3 input loads, 2 peeks, 1 poke, 1 output store, call index, call type
#if defined(__aarch64__)
    CHECK(barriers >= 2); // call index, call type
#endif
    CHECK(calls == 1);
    CHECK(jumps == 0);
}
} // namespace

int main(int argc, char** argv) {
    if (argc != 3) return 2;
    g_root = argv[1];
    shipped_build_traps_as_wasm_requires();
    mispredicted_checks_stay_in_the_actor();
    without_clamps_the_same_attacks_escape();
    machine_code_has_the_clamps(argv[2]);
    std::printf("%s\n", failures ? "SPECULATION_FAIL" : "SPECULATION_PASS");
    return failures != 0;
}
