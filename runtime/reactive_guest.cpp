// Private ABI for tools/reactive_llvm.rs. One stack-owned graph per invocation.
#include "oreslang/runtime/StaticReactiveGraph.hpp"
#include "oreslang/runtime/SignalArena.hpp"
#include <string_view>
#include <cstdio>
#include <cstdlib>

namespace {
using Graph = atto::reactive::StaticGraph<64, 0>;
using V = Graph::Value;
using Slot = std::uint32_t;
// The compiler schedules all dependencies and lifetimes. The frame
// stores versioned values and one last observed version per unique sink.
// Only IR constants back these views. Their lifetime exceeds every frame.
struct Text {
    std::string_view bytes;
    explicit Text(std::string_view value) noexcept : bytes(value) {}
    Text(Text&&) noexcept = default;
    Text(const Text&) = delete;
};
using TextArena = atto::reactive::SignalArena<Text, 64>;
struct Frame {
    TextArena texts;
    TextArena::Owner owners[64]{};
    Graph graph;
    bool demand[64]{};
    Graph::Read reads[64];
    Graph::Write writes[64];
    std::uint64_t seen[64]{};
};
[[noreturn]] void fail() {
    std::fputs("E_REACTIVE_NATIVE\n", stderr);
    std::exit(70);
}
void check(Graph::Status status) {
    if (status != Graph::Status::ok) fail();
}
void check(TextArena::Status status) {
    if (status != TextArena::Status::ok) fail();
}
std::string_view literal(Slot slot, const char* data, Slot size) {
    if (slot >= 64 || !data || size > 4096) fail();
    return {data, size};
}
V read_slot(Frame* f, Slot slot) {
    if (slot >= 128) fail();
    if (slot >= 64) return f->demand[slot - 64];
    V result{};
    std::uint64_t version{};
    check(f->graph.read(f->reads[slot], result, version));
    return result;
}
}
extern "C" {
V atto_guest(Frame*);
void cell(Frame* f, Slot dst, V initial) {
    if (dst >= 128) fail();
    if (dst >= 64) {
        f->demand[dst - 64] = initial != 0;
        return;
    }
    check(f->graph.source(initial, f->reads[dst], f->writes[dst]));
}
void assign(Frame* f, Slot dst, V next) {
    if (dst >= 128) fail();
    if (dst >= 64) {
        f->demand[dst - 64] = next != 0;
        return;
    }
    check(f->graph.commit(std::array{Graph::Change{f->writes[dst], next}}));
}
void rx_text_cell(Frame* f, Slot dst, const char* data, Slot size) {
    Text initial(literal(dst, data, size));
    check(f->texts.create(std::move(initial), f->owners[dst]));
}
void rx_text_set(Frame* f, Slot dst, const char* data, Slot size) {
    Text next(literal(dst, data, size));
    check(f->texts.set(f->texts.write_only(f->owners[dst]), std::move(next)));
}
void rx_text_equal(Frame* f, Slot dst, Slot src, const char* data, Slot size) {
    if (dst >= 64) fail();
    const auto expected = literal(src, data, size);
    bool equal = false;
    check(f->texts.with_read(f->texts.read_only(f->owners[src]),
        [&](const Text& current) { equal = current.bytes == expected; }));
    assign(f, dst, equal);
}
void choose_cell(Frame* f, Slot dst, Slot flag, Slot yes, Slot no) {
    assign(f, dst, read_slot(f, read_slot(f, flag) ? yes : no));
}
void rx_offset(Frame* f, Slot dst, Slot source, V amount) {
    V result{};
    if (__builtin_add_overflow(read_slot(f, source), amount, &result)) fail();
    assign(f, dst, result);
}
void product(Frame* f, Slot dst, Slot source, V factor) {
    V result{};
    if (__builtin_mul_overflow(read_slot(f, source), factor, &result)) fail();
    assign(f, dst, result);
}
void rx_sum(Frame* f, Slot dst, Slot a, Slot b) {
    V result{};
    if (__builtin_add_overflow(read_slot(f, a), read_slot(f, b), &result)) fail();
    assign(f, dst, result);
}
void observe(Frame* f, Slot src, Slot dst) {
    if (src >= 64 || dst >= 64) fail();
    V current{};
    check(f->graph.read(f->reads[src], current, f->seen[dst]));
    assign(f, dst, current);
}
void rx_notify(Frame* f, Slot src, Slot dst) {
    if (src >= 64 || dst >= 64) fail();
    V current{};
    std::uint64_t version{};
    check(f->graph.read(f->reads[src], current, version));
    if (version == f->seen[dst]) return;
    assign(f, dst, current);
    f->seen[dst] = version;
}
V value(Frame* f, Slot src) { return read_slot(f,src); }
void increase(Frame* f, Slot dst, V amount) {
    V next{};
    if (__builtin_add_overflow(value(f,dst),amount,&next)) fail();
    assign(f,dst,next);
}
}
int main() {
    Frame frame{};
    auto result = atto_guest(&frame);
    std::printf("%lld\n", static_cast<long long>(result));
    return static_cast<unsigned char>(result);
}
