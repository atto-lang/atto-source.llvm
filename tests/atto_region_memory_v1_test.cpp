// Record, string and array regions whose storage is one actor's 32-bit heap
// (AttoRegionMemoryV1.h, spec chapter 27).
#include "oreslang/runtime/AttoActorMemoryV1.hpp"
#include "oreslang/runtime/NativeIntArrayRegion.h"
#include "oreslang/runtime/NativeRecordRegion.h"
#include "oreslang/runtime/NativeStringRegion.h"
#include "oreslang/runtime/NativeStringRegionInternal.h"

#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>
#include <vector>

using atto::runtime::ActorMemory;

static int checks = 0;
#define REQUIRE(cond) do { ++checks; if (!(cond)) { \
    std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); std::exit(1); } } while (0)

static std::string text(int64_t handle) {
    const char *data = nullptr;
    size_t bytes = 0;
    REQUIRE(ores_string_region_view(handle, &data, &bytes));
    return {data, bytes};
}
// One turn of an actor: both regions attached, as the runtime does it.
struct Turn {
    OresRecordRegionRootHolder *records = nullptr;
    OresDetachedStringRegion *strings = nullptr;
    void begin(const AttoRegionMemoryV1 *memory) {
        REQUIRE(ores_string_region_begin_in(memory) == 0);
        REQUIRE(ores_record_region_root_create_in(&records, memory));
        REQUIRE(ores_record_region_root_attach(records));
    }
    void suspend() {
        REQUIRE(ores_string_region_own_spans());
        REQUIRE(ores_record_region_root_detach(records));
        REQUIRE(strings = ores_string_region_detach(64 << 20, 65536));
    }
    void resume() {
        REQUIRE(ores_string_region_attach(&strings));
        REQUIRE(ores_record_region_root_attach(records));
    }
    void end() {
        REQUIRE(ores_record_region_root_detach(records));
        REQUIRE(ores_record_region_root_drop(records));
        (void)ores_string_region_end();
    }
};

static void a_turn_lives_in_the_heap_and_leaves_nothing() {
    auto memory = ActorMemory::create(0);
    const auto empty = memory->live_bytes();
    atto_int_array_region_memory(memory->regions());
    Turn turn;
    turn.begin(memory->regions());
    std::vector<int64_t> records, strings;
    for (int64_t i = 0; i < 2000; ++i) {
        const int64_t fields[] = {i, -i};
        records.push_back(ores_record_new_mutable(7, 2, fields, 1));
        strings.push_back(ores_string_concat(ores_string_literal("number ", 7), ores_string_from_i64(i)));
    }
    OresNativeIntArrayRegion *arrays = nullptr;
    REQUIRE(oreslang_int_array_try_region_open(&arrays) == ORES_NATIVE_ARRAY_OK);
    const auto array = oreslang_int_array_new(arrays);
    for (int64_t i = 0; i < 5000; ++i)
        REQUIRE(oreslang_int_array_try_add(arrays, array, i * i) == ORES_NATIVE_ARRAY_OK);
    atto_int_array_region_memory(nullptr);
    REQUIRE(memory->live_bytes() >= empty + 2000 * (16 + 2 * 8) + 2000 * 8 + 5000 * 8);
    turn.suspend();
    // It continues on another carrier; the same handles still work.
    std::thread([&] {
        turn.resume();
        for (int64_t i = 0; i < 2000; ++i) {
            REQUIRE(ores_record_get(records[i], 7, 1) == -i);
            REQUIRE(text(strings[i]) == "number " + std::to_string(i));
        }
        REQUIRE(ores_record_set(records[3], 7, 0, 99) == 0 && ores_record_get(records[3], 7, 0) == 99);
        for (int64_t i = 0; i < 5000; ++i)
            REQUIRE(oreslang_int_array_get(arrays, array, i) == i * i);
        oreslang_int_array_drop(arrays, array);
        oreslang_int_array_region_close(arrays);
        turn.end();
    }).join();
    REQUIRE(memory->live_bytes() == empty);
}
static void scratch_is_released_early() {
    auto memory = ActorMemory::create(0);
    Turn turn;
    turn.begin(memory->regions());
    const int64_t field = 5;
    const auto kept = ores_record_new(1, 1, &field);
    const auto before = memory->live_bytes();
    for (int round = 0; round < 100; ++round) {
        REQUIRE(ores_record_region_scratch_begin() && ores_string_region_scratch_begin());
        for (int i = 0; i < 500; ++i) {
            REQUIRE(ores_record_new(1, 1, &field) > 0);
            REQUIRE(ores_string_from_i64(i) > 0);
        }
        REQUIRE(memory->live_bytes() > before);
        REQUIRE(ores_record_region_scratch_end() && ores_string_region_scratch_end());
    }
    REQUIRE(ores_record_get(kept, 1, 0) == 5);
    turn.end();
}
// A full heap is an ordinary failure of each region, and nothing is lost.
static void a_full_heap_fails_the_turn_only() {
    auto memory = ActorMemory::create(0);
    const auto empty = memory->live_bytes();
    const auto *regions = memory->regions();
    std::vector<void *> filler;
    size_t size = ActorMemory::limit / 2;
    for (; size >= 16; size /= 2)
        while (void *block = regions->allocate(regions->context, size))
            filler.push_back(block);
    const auto full = memory->live_bytes();

    Turn turn;
    turn.begin(regions);
    const int64_t field = 1;
    REQUIRE(ores_record_new(1, 1, &field) == 0);
    REQUIRE(ores_string_from_i64(12) == 0 && !ores_string_region_is_healthy());
    REQUIRE(!ores_string_region_own_spans());
    atto_int_array_region_memory(regions);
    OresNativeIntArrayRegion *arrays = nullptr;
    REQUIRE(oreslang_int_array_try_region_open(&arrays) == ORES_NATIVE_ARRAY_NO_MEMORY && !arrays);
    atto_int_array_region_memory(nullptr);
    turn.end();
    REQUIRE(memory->live_bytes() == full);

    for (void *block : filler)
        regions->release(regions->context, block);
    REQUIRE(memory->live_bytes() == empty);
}
// A receive may suspend with text that it only borrows; that is copied first.
static void no_room_for_borrowed_text() {
    auto memory = ActorMemory::create(0);
    const auto *regions = memory->regions();
    Turn turn;
    turn.begin(regions);
    static const std::string constant(3000, 'c');
    const auto handle = ores_string_literal(constant.data(), static_cast<int64_t>(constant.size()));
    REQUIRE(handle > 0);
    std::vector<void *> filler;
    while (void *block = regions->allocate(regions->context, 1500))
        filler.push_back(block);
    REQUIRE(!ores_string_region_own_spans());
    REQUIRE(ores_string_region_is_healthy() && text(handle) == constant); // still attached and usable
    for (void *block : filler)
        regions->release(regions->context, block);
    REQUIRE(ores_string_region_own_spans() && text(handle) == constant);
    turn.end();
}
// Only strings added since the last wait are looked at; reused slots count as new.
static void every_wait_owns_what_is_new() {
    auto memory = ActorMemory::create(0);
    Turn turn;
    turn.begin(memory->regions());
    std::vector<int64_t> handles;
    for (int round = 0; round < 50; ++round) {
        std::string gone = "text of round " + std::to_string(round);
        const auto borrow = [&] { return ores_string_literal(gone.data(), static_cast<int64_t>(gone.size())); };
        REQUIRE(ores_string_region_scratch_begin() && borrow() > 0 && borrow() > 0);
        REQUIRE(ores_string_region_own_spans() && ores_string_region_scratch_end());
        handles.push_back(borrow());
        turn.suspend();
        gone.assign(gone.size(), '?'); // the carrier's stack is reused
        turn.resume();
    }
    for (int round = 0; round < 50; ++round)
        REQUIRE(text(handles[round]) == "text of round " + std::to_string(round));
    turn.end();
}
static void released_storage_is_cleared() {
    auto memory = ActorMemory::create(0);
    const auto *regions = memory->regions();
    auto *secret = static_cast<char *>(regions->allocate(regions->context, 64));
    std::memset(secret, 's', 64);
    regions->release(regions->context, secret);
    const auto *next = static_cast<const char *>(regions->allocate(regions->context, 64));
    REQUIRE(next == secret);
    for (int i = 0; i < 64; ++i)
        REQUIRE(next[i] == 0);
}
static void without_a_memory_nothing_changes() {
    Turn turn;
    turn.begin(nullptr);
    const int64_t field = 3;
    const auto record = ores_record_new(1, 1, &field);
    const auto name = ores_string_concat(ores_string_literal("a", 1), ores_string_literal("b", 1));
    turn.suspend();
    turn.resume();
    REQUIRE(ores_record_get(record, 1, 0) == 3 && text(name) == "ab");
    turn.end();
}
int main() {
    a_turn_lives_in_the_heap_and_leaves_nothing();
    scratch_is_released_early();
    a_full_heap_fails_the_turn_only();
    no_room_for_borrowed_text();
    every_wait_owns_what_is_new();
    released_storage_is_cleared();
    without_a_memory_nothing_changes();
    std::printf("ATTO_REGION_MEMORY_V1_PASS checks=%d\n", checks);
}
