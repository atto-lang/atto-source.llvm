#include "oreslang/runtime/SignalArena.hpp"
#include <cassert>
#include <memory>

using Value = std::unique_ptr<int>;
using Arena = atto::reactive::SignalArena<Value, 1, std::uint8_t>;
using Status = Arena::Status;
static_assert(!std::is_convertible_v<Arena::Read, Arena::Write>);
static_assert(!std::is_convertible_v<Arena::Write, Arena::Owner>);

int main() {
    Arena a, foreign;
    Arena::Owner h;
    assert(a.create(std::make_unique<int>(42), h) == Status::ok);
    const auto first = h;
    const auto r = a.read_only(h);
    const auto w = a.write_only(h);
    auto next = std::make_unique<int>(7);
    assert(foreign.set(w, std::move(next)) == Status::invalid);
    assert(foreign.release(h) == Status::invalid);
    assert(a.create(std::move(next), h) == Status::full && next);
    try {
        a.with_read(r, [](const Value&) { throw 17; });
        assert(false);
    } catch (int n) { assert(n == 17); }
    assert(a.with_read(r, [&](const Value& v) {
        assert(*v == 42);
        assert(a.set(w, std::move(next)) == Status::busy && next);
        assert(a.with_read(r, [&](const Value& inner) {
            assert(&inner == &v);
            assert(a.release(h) == Status::ok);
            assert(*inner == 42);
        }) == Status::ok);
        assert(a.with_read(r, [](const Value&) { assert(false); }) == Status::invalid);
        assert(a.set(w, std::move(next)) == Status::invalid && next);
        assert(a.create(std::move(next), h) == Status::full && next);
        assert(*v == 42);
    }) == Status::ok);
    for (int gen = 2; gen <= 255; ++gen) {
        assert(a.create(std::move(next), h) == Status::ok);
        assert(a.release(first) == Status::invalid);
        assert(a.with_read(r, [](const Value&) { assert(false); }) == Status::invalid);
        next = std::make_unique<int>(gen);
        assert(a.set(w, std::move(next)) == Status::invalid && next);
        assert(a.set(a.write_only(h), std::move(next)) == Status::ok);
        assert(a.with_read(a.read_only(h), [&](const Value& v) { assert(*v == gen); }) == Status::ok);
        assert(a.release(h) == Status::ok);
        assert(a.release(h) == Status::invalid);
        next = std::make_unique<int>(gen);
    }
    assert(a.create(std::move(next), h) == Status::full && next);
}
