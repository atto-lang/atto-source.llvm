// The private memory of one general actor: state cells, text and saved frames
// in one 32-bit actor heap (AttoActorMemoryV1.hpp).
#include "oreslang/runtime/AttoActorMemoryV1.hpp"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <thread>
#include <vector>

using atto::runtime::ActorMemory;

static std::atomic<int> checks{0};
#define REQUIRE(cond) do { ++checks; if (!(cond)) { \
    std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); std::exit(1); } } while (0)

// number, text, text
static const uint8_t kinds[] = {0, 1, 1};
static bool is_text(size_t field) { return kinds[field] == 1; }

static void state_lives_in_the_heap() {
    auto memory = ActorMemory::create(3);
    REQUIRE(memory && memory->fields() == 3);
    const auto empty = memory->live_bytes();
    REQUIRE(empty >= 2 * 3 * 8); // live and committed cells, 8 bytes each
    REQUIRE(memory->number(0) == 0 && memory->text(1).empty());
    memory->set_number(0, INT64_MIN);
    REQUIRE(memory->number(0) == INT64_MIN);
    REQUIRE(memory->set_text(1, std::string(100, 'x')));
    REQUIRE(memory->live_bytes() >= empty + 100);
    REQUIRE(memory->text(1) == std::string(100, 'x'));
    REQUIRE(memory->set_text(1, ""));
    REQUIRE(memory->text(1).empty() && memory->live_bytes() == empty);
    REQUIRE(ActorMemory::create(0)->fields() == 0);
}
static void commit_and_rollback() {
    auto memory = ActorMemory::create(3);
    const auto empty = memory->live_bytes();
    memory->set_number(0, 1);
    REQUIRE(memory->set_text(1, "one") && memory->set_text(2, "kept"));
    memory->commit(is_text);
    const auto committed = memory->live_bytes();
    memory->set_number(0, 2);
    REQUIRE(memory->set_text(1, "two") && memory->set_text(1, "three"));
    memory->rollback(is_text);
    REQUIRE(memory->number(0) == 1 && memory->text(1) == "one" && memory->text(2) == "kept");
    REQUIRE(memory->live_bytes() == committed);
    REQUIRE(memory->set_text(1, "four"));
    memory->commit(is_text);
    memory->rollback(is_text);
    REQUIRE(memory->text(1) == "four" && memory->live_bytes() == committed);
    REQUIRE(memory->set_text(1, "") && memory->set_text(2, ""));
    memory->commit(is_text);
    REQUIRE(memory->live_bytes() == empty);
}
// Text outside the fields, as the arrays of the state keep it.
static void kept_text() {
    auto memory = ActorMemory::create(0);
    REQUIRE(memory);
    const auto empty = memory->live_bytes();
    int64_t none = 1, one = 0, two = 0;
    REQUIRE(memory->keep_text("", none) && none == 0 && memory->kept_text(none).empty());
    REQUIRE(memory->keep_text(std::string(100, 'x'), one) && memory->keep_text("two", two) && one && two);
    REQUIRE(memory->kept_text(one) == std::string(100, 'x') && memory->kept_text(two) == "two");
    memory->free_text(one);
    memory->free_text(none);
    REQUIRE(memory->kept_text(two) == "two");
    memory->free_text(two);
    REQUIRE(memory->live_bytes() == empty);
    int64_t unchanged = 7;
    REQUIRE(!memory->keep_text(std::string(ActorMemory::limit, 'x'), unchanged) && unchanged == 7);
}
// A number that happens to look like a text cell is never treated as one.
static void numbers_are_not_references() {
    auto memory = ActorMemory::create(3);
    REQUIRE(memory->set_text(1, "text"));
    memory->commit(is_text);
    for (int64_t word = 0; word < 4096; ++word) {
        memory->set_number(0, word | (int64_t{4} << 32));
        if (word % 2) memory->commit(is_text); else memory->rollback(is_text);
    }
    REQUIRE(memory->text(1) == "text");
}
static void restart_keeps_committed_values() {
    auto memory = ActorMemory::create(3);
    memory->set_number(0, 7);
    REQUIRE(memory->set_text(1, "saved"));
    memory->commit(is_text);
    memory->set_number(0, 8);
    REQUIRE(memory->set_text(1, "lost"));
    ActorMemory::Saved saved;
    REQUIRE(memory->take(is_text, saved) && saved.bytes() == 5);
    REQUIRE(memory->live_bytes() == ActorMemory::create(3)->live_bytes()); // no text is left in it
    memory.reset();
    auto next = ActorMemory::create(saved);
    REQUIRE(next && next->number(0) == 7 && next->text(1) == "saved" && next->text(2).empty());
    // The values are committed, so a failed turn goes back to them.
    next->set_number(0, 100);
    REQUIRE(next->set_text(1, "written") && next->set_text(2, "second"));
    next->rollback(is_text);
    REQUIRE(next->number(0) == 7 && next->text(1) == "saved" && next->text(2).empty());
    REQUIRE(next->set_text(1, ""));
    next->commit(is_text);
    REQUIRE(next->live_bytes() == ActorMemory::create(3)->live_bytes()); // nothing was left behind
}
static void frames() {
    auto memory = ActorMemory::create(3);
    const auto empty = memory->live_bytes();
    std::vector<std::pair<uint32_t, unsigned char *>> live;
    std::vector<size_t> sizes;
    for (size_t alignment = 8; alignment <= 4096; alignment *= 2)
        for (const size_t bytes : {size_t{8}, size_t{200}, size_t{960}, size_t{961}, size_t{5000}, size_t{70000}}) {
            uint32_t block = 0;
            auto *data = static_cast<unsigned char *>(memory->allocate_frame(bytes, alignment, block));
            REQUIRE(data && block && reinterpret_cast<uintptr_t>(data) % alignment == 0);
            for (size_t i = 0; i < bytes; ++i) REQUIRE(data[i] == 0);
            std::memset(data, static_cast<int>(live.size() + 1), bytes);
            live.push_back({block, data});
            sizes.push_back(bytes);
        }
    REQUIRE(memory->set_text(1, "beside the frames"));
    for (size_t i = 0; i < live.size(); ++i) // no frame moved or overlaps another
        for (size_t at = 0; at < sizes[i]; ++at) REQUIRE(live[i].second[at] == static_cast<unsigned char>(i + 1));
    for (size_t i = 0; i < live.size(); i += 2) memory->release_frame(live[i].first);
    for (size_t i = 1; i < live.size(); i += 2) {
        for (size_t at = 0; at < sizes[i]; ++at) REQUIRE(live[i].second[at] == static_cast<unsigned char>(i + 1));
        memory->release_frame(live[i].first);
    }
    REQUIRE(memory->set_text(1, "") && memory->live_bytes() == empty);
    uint32_t block = 0;
    REQUIRE(!memory->allocate_frame(ActorMemory::limit, 16, block) && !block);
}
// A field that grows a little on every turn, up to a sixth of the limit, must
// not run out: its freed copies have to become usable space again.
static void growing_text() {
    auto memory = ActorMemory::create(3);
    std::string text;
    for (size_t turn = 0; text.size() < ActorMemory::limit / 6; ++turn) {
        text.append(1000 + text.size() / 40, static_cast<char>('a' + turn % 26));
        REQUIRE(memory->set_text(1, text));
        if (turn % 5 == 4) {
            REQUIRE(memory->set_text(1, text));
            memory->rollback(is_text);
            REQUIRE(memory->set_text(1, text));
        }
        memory->commit(is_text);
        REQUIRE(memory->text(1) == text);
    }
    std::printf("growing text: %zu bytes of text, %zu bytes committed\n", text.size(), memory->committed_bytes());
}
static void refusal_changes_nothing() {
    auto memory = ActorMemory::create(3);
    REQUIRE(memory->set_text(1, "before"));
    memory->commit(is_text);
    const auto bytes = memory->live_bytes();
    const std::string large(ActorMemory::limit + 1, 'x');
    REQUIRE(!memory->set_text(1, large));
    REQUIRE(memory->text(1) == "before" && memory->live_bytes() == bytes);
    // Full of frames: another is refused, and one release makes room again.
    std::vector<uint32_t> blocks;
    for (;;) {
        uint32_t block = 0;
        if (!memory->allocate_frame(1 << 20, 16, block)) break;
        blocks.push_back(block);
    }
    REQUIRE(blocks.size() >= 60 || sizeof(void *) == 4);
    REQUIRE(memory->committed_bytes() <= ActorMemory::limit);
    REQUIRE(memory->text(1) == "before");
    if (!blocks.empty()) {
        memory->release_frame(blocks.back());
        REQUIRE(memory->allocate_frame(1 << 20, 16, blocks.back()));
    }
}
static void one_actor_limit() {
    REQUIRE(!ActorMemory::set_limits(ActorMemory::least - 1, 0));
    REQUIRE(!ActorMemory::set_limits(ActorMemory::limit + 1, 0));
    REQUIRE(!ActorMemory::set_limits(ActorMemory::limit, ActorMemory::least - 1));
    REQUIRE(ActorMemory::set_limits(300000, 0));
    auto memory = ActorMemory::create(3);
    REQUIRE(memory->set_text(1, std::string(200000, 'x')) && !memory->set_text(2, std::string(200000, 'y')));
    REQUIRE(memory->committed_bytes() <= 300000 && ActorMemory::total_bytes() == 0);
    REQUIRE(ActorMemory::set_limits(ActorMemory::limit, 0));
}
// Every byte an actor commits counts once, until its memory is gone.
static void process_limit() {
    constexpr size_t total = 1 << 20;
    REQUIRE(ActorMemory::set_limits(ActorMemory::limit, total));
    {
        std::vector<std::unique_ptr<ActorMemory>> actors;
        size_t sum = 0;
        for (;;) {
            auto memory = ActorMemory::create(3);
            if (!memory) break;
            sum += memory->committed_bytes();
            REQUIRE(ActorMemory::total_bytes() == sum && sum <= total);
            actors.push_back(std::move(memory));
            REQUIRE(actors.size() <= total / 4096);
        }
        REQUIRE(actors.size() >= total / ActorMemory::least && ActorMemory::total_bytes() == sum);
        // A refusal charges nothing, and room that one gives back is for anyone.
        const std::string large(150000, 'z');
        REQUIRE(!actors[0]->set_text(1, large) && ActorMemory::total_bytes() == sum);
        for (int i = 0; i < 4; ++i) actors.pop_back();
        REQUIRE(actors[0]->set_text(1, large) && ActorMemory::total_bytes() <= total);
        actors[0]->commit(is_text);
    }
    REQUIRE(ActorMemory::total_bytes() == 0);
    // An actor that filled the whole limit can still start again.
    auto memory = ActorMemory::create(3);
    REQUIRE(memory->set_text(1, "kept"));
    memory->commit(is_text);
    std::vector<uint32_t> frames;
    for (uint32_t block = 0; memory->allocate_frame(60000, 16, block);) frames.push_back(block);
    REQUIRE(ActorMemory::total_bytes() > total - 70000 && !ActorMemory::create(3) == (ActorMemory::total_bytes() == total));
    for (const auto block : frames) memory->release_frame(block);
    {
        // The old heap counts until it is gone, then the values do.
        const auto before = ActorMemory::total_bytes();
        ActorMemory::Saved saved;
        REQUIRE(memory->take(is_text, saved) && ActorMemory::total_bytes() == before);
        memory.reset();
        REQUIRE(ActorMemory::total_bytes() == before && saved.charge.bytes() == before);
        saved.charge.keep(saved.bytes());
        REQUIRE(ActorMemory::total_bytes() == 4);
        auto next = ActorMemory::create(saved);
        REQUIRE(next && next->text(1) == "kept" && saved.charge.bytes() == 0);
        REQUIRE(ActorMemory::total_bytes() == next->committed_bytes());
    }
    {
        // So does one whose state is most of the limit, and it never counts twice.
        auto large = ActorMemory::create(3);
        const std::string half(total * 2 / 5, 'h');
        REQUIRE(large->set_text(1, half) && large->set_text(2, half));
        large->commit(is_text);
        ActorMemory::Saved saved;
        REQUIRE(large->take(is_text, saved));
        large.reset();
        saved.charge.keep(saved.bytes());
        large = ActorMemory::create(saved);
        REQUIRE(large && large->text(1) == half && large->text(2) == half);
        REQUIRE(ActorMemory::total_bytes() == large->committed_bytes());
        // One that is given up half way gives everything back.
        ActorMemory::Saved lost;
        REQUIRE(large->take(is_text, lost));
    }
    REQUIRE(ActorMemory::total_bytes() == 0);
    // Many actors at once never pass the limit, and lose or gain nothing.
    std::vector<std::thread> threads;
    std::atomic<size_t> refused{0};
    for (int t = 0; t < 8; ++t)
        threads.emplace_back([&, t] {
            for (int round = 0; round < 300; ++round) {
                auto mine = ActorMemory::create(3);
                if (!mine || !mine->set_text(1, std::string(static_cast<size_t>(40000 * (t + 1)), 'a'))) ++refused;
                REQUIRE(ActorMemory::total_bytes() <= total);
            }
        });
    for (auto &thread : threads) thread.join();
    REQUIRE(ActorMemory::total_bytes() == 0 && refused > 0);
    REQUIRE(ActorMemory::set_limits(ActorMemory::limit, 0));
}
// A restart can run out of memory when it has some of the fields. Nothing of
// that half stays charged, and the next restart has all of the limit again.
static void restart_that_fails_half_way() {
    constexpr size_t total = 1 << 20, size = 200000;
    REQUIRE(ActorMemory::set_limits(ActorMemory::limit, total));
    size_t refused_first = 0, refused_second = 0, worked = 0;
    // With the smaller charge other actors took what the second text counted.
    for (const size_t charge : {2 * size, size + 1}) for (size_t room = 0; room <= size; room += 4096) {
        auto memory = ActorMemory::create(3);
        REQUIRE(memory && memory->set_text(1, std::string(size, 'a')) && memory->set_text(2, std::string(size, 'b')));
        memory->commit(is_text);
        ActorMemory::Saved saved, others;
        REQUIRE(memory->take(is_text, saved));
        memory.reset();
        saved.charge.keep(charge);
        // Other actors hold all but `room` bytes.
        const size_t taken = total - ActorMemory::total_bytes() - room;
        REQUIRE(others.charge.add(taken));
        memory = ActorMemory::create(saved);
        if (memory) {
            ++worked;
            REQUIRE(memory->text(1) == std::string(size, 'a') && memory->text(2) == std::string(size, 'b'));
            REQUIRE(ActorMemory::total_bytes() == taken + memory->committed_bytes());
        } else {
            // Each text gives its charge back just before it is stored.
            ++(saved.charge.bytes() ? refused_first : refused_second);
            REQUIRE(ActorMemory::total_bytes() == taken + saved.charge.bytes());
        }
    }
    REQUIRE(refused_first && refused_second && worked && ActorMemory::total_bytes() == 0);
    REQUIRE(ActorMemory::set_limits(ActorMemory::limit, 0));
}
// What an actor keeps while an upgrade is on trial.
void copies_of_committed_values() {
    auto memory = ActorMemory::create(3);
    REQUIRE(memory && !memory->commit(is_text));
    memory->set_number(0, 7);
    REQUIRE(memory->set_text(1, "seven") && memory->commit(is_text) && !memory->commit(is_text));
    memory->set_number(0, 8);
    REQUIRE(memory->set_text(1, "eight"));
    {
        ActorMemory::Saved saved;
        REQUIRE(memory->copy(is_text, saved) && saved.bytes() == 5);
        REQUIRE(memory->number(0) == 8 && memory->text(1) == "eight" && memory->commit(is_text));
        memory.reset(); // the copy does not need the heap
        memory = ActorMemory::create(saved);
        REQUIRE(memory && memory->number(0) == 7 && memory->text(1) == "seven" && memory->text(2).empty());
    }
    // Copies count against the limit of the process, and a refused one is given back.
    const size_t total = 1 << 20;
    memory.reset();
    REQUIRE(ActorMemory::set_limits(ActorMemory::limit, total));
    memory = ActorMemory::create(3);
    REQUIRE(memory && memory->set_text(1, std::string(total * 2 / 5, 'k')) && memory->commit(is_text) && !ActorMemory::scarce());
    const auto before = ActorMemory::total_bytes();
    {
        ActorMemory::Saved first, second;
        REQUIRE(memory->copy(is_text, first) && first.charge.bytes() == total * 2 / 5 && ActorMemory::total_bytes() == before + total * 2 / 5);
        REQUIRE(!memory->copy(is_text, second) && second.charge.bytes() == 0 && ActorMemory::total_bytes() == before + total * 2 / 5);
        const size_t rest = total - ActorMemory::total_bytes();
        REQUIRE(first.charge.add(rest - total / 16) && ActorMemory::scarce() && !first.charge.add(total));
    }
    REQUIRE(ActorMemory::total_bytes() == before);
    memory.reset();
    REQUIRE(ActorMemory::total_bytes() == 0 && ActorMemory::set_limits(ActorMemory::limit, 0));
}
int main() {
    kept_text();
    state_lives_in_the_heap();
    commit_and_rollback();
    numbers_are_not_references();
    restart_keeps_committed_values();
    frames();
    growing_text();
    refusal_changes_nothing();
    one_actor_limit();
    process_limit();
    restart_that_fails_half_way();
    copies_of_committed_values();
    std::printf("ATTO_ACTOR_MEMORY_V1_PASS checks=%d\n", checks.load());
}
