#include "oreslang/runtime/NativeIntArrayRegion.h"
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/wait.h>
#include <unistd.h>
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "transfer check line %d: %s\n", __LINE__, #x); exit(1); } } while (0)
static void success(void) {
    OresNativeIntArrayRegion *s = oreslang_int_array_region_open(), *d = oreslang_int_array_region_open();
    uint64_t a = oreslang_int_array_new(s), b = oreslang_int_array_new(s);
    uint64_t spare = oreslang_int_array_new(s), keep = oreslang_int_array_new(d);
    oreslang_int_array_add(s, a, 41); oreslang_int_array_add(s, a, 42);
    oreslang_int_array_add(d, keep, 99);
    uint64_t old_a = a, old_b = b, x = 0, y = 0;
    uint64_t *src[] = {&a, &b}, *dst[] = {&x, &y};
    oreslang_int_array_test_fail_after(0); // transfer must allocate nothing
    CHECK(oreslang_int_array_try_transfer_many(s, d, 2, dst, src) == ORES_NATIVE_ARRAY_OK);
    oreslang_int_array_test_fail_after(-1);
    CHECK(a == 0 && b == 0 && x == old_a && y == old_b);
    CHECK(oreslang_int_array_length(d, x) == 2 && oreslang_int_array_get(d, x, 1) == 42);
    CHECK(oreslang_int_array_length(d, y) == 0 && oreslang_int_array_get(d, keep, 0) == 99);
    oreslang_int_array_drop(s, spare); oreslang_int_array_region_close(s);
    CHECK(oreslang_int_array_get(d, x, 0) == 41); // source region is gone
    oreslang_int_array_drop(d, x); oreslang_int_array_drop(d, y); oreslang_int_array_drop(d, keep);
    oreslang_int_array_region_close(d);
}
static void quota(int budget) {
    OresNativeIntArrayRegion *s = oreslang_int_array_region_open(), *d = oreslang_int_array_region_open();
    uint64_t a = oreslang_int_array_new(s), b = oreslang_int_array_new(s), x = 0, y = 0;
    oreslang_int_array_add(s, a, 7);
    uint64_t old_a = a, old_b = b, occupied[64] = {0};
    unsigned count = budget ? 4 : 64;
    for (unsigned i = 0; i < count; ++i) {
        occupied[i] = oreslang_int_array_new(d);
        if (budget) oreslang_int_array_reserve(d, occupied[i], 65536);
    }
    uint64_t *src[] = {&a, &b}, *dst[] = {&x, &y};
    CHECK(oreslang_int_array_try_transfer_many(s, d, 2, dst, src) == ORES_NATIVE_ARRAY_LIMIT);
    CHECK(a == old_a && b == old_b && !x && !y);
    CHECK(oreslang_int_array_get(s, a, 0) == 7);
    oreslang_int_array_drop(d, occupied[--count]); // make room; transaction can now commit
    CHECK(oreslang_int_array_try_transfer_many(s, d, 2, dst, src) ==
        (budget ? ORES_NATIVE_ARRAY_OK : ORES_NATIVE_ARRAY_LIMIT));
    if (!budget) {
        oreslang_int_array_drop(d, occupied[--count]);
        CHECK(oreslang_int_array_try_transfer_many(s, d, 2, dst, src) == ORES_NATIVE_ARRAY_OK);
    }
    CHECK(!a && !b && x == old_a && y == old_b);
    oreslang_int_array_region_close(s);
    oreslang_int_array_drop(d, x); oreslang_int_array_drop(d, y);
    while (count) oreslang_int_array_drop(d, occupied[--count]);
    oreslang_int_array_region_close(d);
}
static void invalid(unsigned which) {
    OresNativeIntArrayRegion *s = oreslang_int_array_region_open(), *d = oreslang_int_array_region_open();
    uint64_t a = oreslang_int_array_new(s), b = oreslang_int_array_new(s), x = 0, y = 0;
    uint64_t *src[] = {&a, &b}, *dst[] = {&x, &y};
    if (which == 0) d = s;
    if (which == 1) b = a;
    if (which == 2) dst[1] = dst[0];
    if (which == 3) dst[0] = src[1];
    if (which == 4) x = oreslang_int_array_new(d);
    if (which == 5) a = oreslang_int_array_new(d);
    if (which == 6) oreslang_int_array_test_corrupt_region_accounting(d, 1, 0);
    uint64_t old_a = a;
    (void)oreslang_int_array_try_transfer_many(s, d, 2, dst, src);
    if (which == 7) (void)oreslang_int_array_length(s, old_a);
    _exit(77);
}
/* Exercise repeated transfer through the same source and destination
 * variables, alternating a denied and committed publication. Each failed
 * transaction leaves both slots and the original owner unchanged. */
static void reuse_slots(void) {
    OresNativeIntArrayRegion *s = oreslang_int_array_region_open(), *d = oreslang_int_array_region_open();
    uint64_t a = 0, x = 0;
    uint64_t *src[] = {&a}, *dst[] = {&x};
    uint64_t previous = 0;
    for (unsigned iteration = 0; iteration < 4; ++iteration) {
        uint64_t occupied[64];
        for (unsigned i = 0; i < 64; ++i) {
            occupied[i] = oreslang_int_array_new(d);
            oreslang_int_array_add(d, occupied[i], 1000 + i);
        }
        a = oreslang_int_array_new(s);
        CHECK(a != 0 && a != previous);
        oreslang_int_array_add(s, a, 40 + iteration);
        const uint64_t original = a;
        /* Quota denial and later commit must both be allocation-free.
         * Repeated denial must not consume destination capacity or owner. */
        oreslang_int_array_test_fail_after(0);
        for (unsigned attempt = 0; attempt < 3; ++attempt) {
            CHECK(oreslang_int_array_try_transfer_many(s, d, 1, dst, src) == ORES_NATIVE_ARRAY_LIMIT);
            CHECK(a == original && x == 0);
            CHECK(oreslang_int_array_get(s, a, 0) == (int64_t)(40 + iteration));
            for (unsigned i = 0; i < 64; ++i) {
                CHECK(oreslang_int_array_length(d, occupied[i]) == 1);
                CHECK(oreslang_int_array_get(d, occupied[i], 0) == (int64_t)(1000 + i));
            }
        }
        oreslang_int_array_test_fail_after(-1);
        CHECK(a == original && x == 0);
        CHECK(oreslang_int_array_get(s, a, 0) == (int64_t)(40 + iteration));
        oreslang_int_array_drop(d, occupied[63]);
        oreslang_int_array_test_fail_after(0);
        CHECK(oreslang_int_array_try_transfer_many(s, d, 1, dst, src) == ORES_NATIVE_ARRAY_OK);
        oreslang_int_array_test_fail_after(-1);
        CHECK(a == 0 && x == original);
        CHECK(oreslang_int_array_get(d, x, 0) == (int64_t)(40 + iteration));
        oreslang_int_array_drop(d, x);
        previous = x;
        x = 0;
        for (unsigned i = 0; i < 63; ++i) {
            CHECK(oreslang_int_array_length(d, occupied[i]) == 1);
            CHECK(oreslang_int_array_get(d, occupied[i], 0) == (int64_t)(1000 + i));
            oreslang_int_array_drop(d, occupied[i]);
        }
    }
    oreslang_int_array_region_close(s);
    oreslang_int_array_region_close(d);
}
/* A typed aggregate record can own arrays nested inside an array element.
 * The saved token IDs here stand for compiler-authenticated temporary loans;
 * only the root owner place crosses the transfer/cleanup boundary.
 */
static void owned_tree(void) {
    OresNativeIntArrayRegion* source = oreslang_int_array_region_open();
    OresNativeIntArrayRegion* destination = oreslang_int_array_region_open();
    uint64_t outer = oreslang_int_array_new(source);
    uint64_t inner = oreslang_int_array_new(source);
    uint64_t leaf = oreslang_int_array_new(source);
    oreslang_int_array_add(source, leaf, 42);
    const uint64_t outer_token = outer, inner_token = inner, leaf_token = leaf;
    uint64_t* first[] = {&leaf}, *second[] = {&inner};
    oreslang_int_array_test_fail_after(0);
    CHECK(oreslang_int_array_try_add_owned(source, inner, 100, 1, first) ==
          ORES_NATIVE_ARRAY_NO_MEMORY);
    oreslang_int_array_test_fail_after(-1);
    CHECK(leaf == leaf_token && oreslang_int_array_length(source, inner) == 0);
    CHECK(oreslang_int_array_try_add_owned(source, inner, 100, 1, first) == ORES_NATIVE_ARRAY_OK);
    CHECK(!leaf && oreslang_int_array_get(source, leaf_token, 0) == 42);
    CHECK(oreslang_int_array_try_add_owned(source, outer, 200, 1, second) == ORES_NATIVE_ARRAY_OK);
    CHECK(!inner && oreslang_int_array_get(source, inner_token, 0) == 100);

    uint64_t occupied[62];
    for (unsigned i = 0; i < 62; ++i) occupied[i] = oreslang_int_array_new(destination);
    uint64_t moved = 0, *src[] = {&outer}, *dst[] = {&moved};
    // One root with two descendants needs three destination owner slots.
    CHECK(oreslang_int_array_try_transfer_many(source, destination, 1, dst, src) ==
          ORES_NATIVE_ARRAY_LIMIT);
    CHECK(outer == outer_token && !moved && oreslang_int_array_get(source, leaf_token, 0) == 42);
    oreslang_int_array_drop(destination, occupied[61]);
    oreslang_int_array_test_fail_after(0);
    CHECK(oreslang_int_array_try_transfer_many(source, destination, 1, dst, src) ==
          ORES_NATIVE_ARRAY_OK);
    oreslang_int_array_test_fail_after(-1);
    CHECK(!outer && moved == outer_token);
    oreslang_int_array_region_close(source);
    CHECK(oreslang_int_array_get(destination, moved, 0) == 200);
    CHECK(oreslang_int_array_get(destination, inner_token, 0) == 100);
    CHECK(oreslang_int_array_get(destination, leaf_token, 0) == 42);
    oreslang_int_array_set(destination, leaf_token, 0, 43);
    CHECK(oreslang_int_array_get(destination, leaf_token, 0) == 43);
    // Recursive retirement drops all three backing buffers.
    oreslang_int_array_drop(destination, moved);
    for (unsigned i = 0; i < 61; ++i) oreslang_int_array_drop(destination, occupied[i]);
    oreslang_int_array_region_close(destination);
}

static void cross_region_append(void) {
    OresNativeIntArrayRegion* source = oreslang_int_array_region_open();
    OresNativeIntArrayRegion* destination = oreslang_int_array_region_open();
    uint64_t parent = oreslang_int_array_new(destination);
    uint64_t child = oreslang_int_array_new(source), grandchild = oreslang_int_array_new(source);
    oreslang_int_array_add(source, grandchild, 42);
    const uint64_t child_token = child, grandchild_token = grandchild;
    uint64_t* grandchild_slot[] = {&grandchild};
    CHECK(oreslang_int_array_try_add_owned(source, child, 7, 1, grandchild_slot) == ORES_NATIVE_ARRAY_OK);
    CHECK(!grandchild);
    uint64_t* child_slot[] = {&child};
    oreslang_int_array_test_fail_after(0);
    CHECK(oreslang_int_array_try_add_owned_from_region(source, destination, parent, 8, 1, child_slot) ==
          ORES_NATIVE_ARRAY_NO_MEMORY);
    oreslang_int_array_test_fail_after(-1);
    CHECK(child == child_token && oreslang_int_array_length(destination, parent) == 0);
    CHECK(oreslang_int_array_get(source, child, 0) == 7);
    CHECK(oreslang_int_array_get(source, grandchild_token, 0) == 42);
    CHECK(oreslang_int_array_try_add_owned_from_region(source, destination, parent, 8, 1, child_slot) ==
          ORES_NATIVE_ARRAY_OK);
    CHECK(!child && oreslang_int_array_get(destination, parent, 0) == 8);
    oreslang_int_array_region_close(source);
    CHECK(oreslang_int_array_get(destination, child_token, 0) == 7);
    CHECK(oreslang_int_array_get(destination, grandchild_token, 0) == 42);
    oreslang_int_array_drop(destination, parent);
    oreslang_int_array_region_close(destination);
}

static void pop_owned(void) {
    OresNativeIntArrayRegion* region = oreslang_int_array_region_open();
    uint64_t parent = oreslang_int_array_new(region);
    uint64_t first = oreslang_int_array_new(region), second = oreslang_int_array_new(region);
    const uint64_t first_token = first, second_token = second;
    oreslang_int_array_add(region, first, 19);
    oreslang_int_array_add(region, second, 23);
    uint64_t* slots[] = {&second, &first}; // attachment order differs from table order
    int64_t element = -1;
    uint64_t children[] = {0, 0};
    CHECK(!oreslang_int_array_try_pop_owned(region, parent, 2, &element, children));
    CHECK(element == -1 && !children[0] && !children[1]);
    CHECK(oreslang_int_array_try_add_owned(region, parent, 7, 2, slots) == ORES_NATIVE_ARRAY_OK);
    CHECK(!first && !second);
    oreslang_int_array_add(region, parent, 99);
    CHECK(oreslang_int_array_try_pop_owned(region, parent, 0, &element, NULL));
    CHECK(element == 99 && oreslang_int_array_length(region, parent) == 1);
    oreslang_int_array_test_fail_after(0); // no allocation on pop
    CHECK(oreslang_int_array_try_pop_owned(region, parent, 2, &element, children));
    oreslang_int_array_test_fail_after(-1);
    CHECK(element == 7 && children[0] == second_token && children[1] == first_token);
    CHECK(!oreslang_int_array_length(region, parent));
    oreslang_int_array_drop(region, parent);
    CHECK(oreslang_int_array_get(region, children[0], 0) == 23);
    CHECK(oreslang_int_array_get(region, children[1], 0) == 19);
    oreslang_int_array_drop(region, children[0]);
    oreslang_int_array_drop(region, children[1]);
    oreslang_int_array_region_close(region);
}

static void invalid_tree(unsigned which) {
    OresNativeIntArrayRegion* source = oreslang_int_array_region_open();
    OresNativeIntArrayRegion* destination = oreslang_int_array_region_open();
    uint64_t parent = oreslang_int_array_new(source);
    uint64_t child = oreslang_int_array_new(source);
    const uint64_t alias = child;
    uint64_t* places[] = {&child, &child};
    if (which == 0) {
        (void)oreslang_int_array_try_add_owned(source, parent, 1, 2, places);
        _Exit(0);
    }
    CHECK(oreslang_int_array_try_add_owned(source, parent, 1, 1, places) == ORES_NATIVE_ARRAY_OK);
    uint64_t old = alias, moved = 0;
    uint64_t* borrowed_slot[] = {&old};
    uint64_t* root_slot[] = {&parent};
    uint64_t* out[] = {&moved};
    if (which == 1) oreslang_int_array_drop(source, alias); // adopted child
    if (which == 2) (void)oreslang_int_array_try_add_owned(source, alias, 2, 1, root_slot); // cycle
    if (which == 3) (void)oreslang_int_array_try_add_owned(source, parent, 2, 1, borrowed_slot);
    if (which == 4) oreslang_int_array_set(source, parent, 0, 99); // no orphaned children
    if (which == 5) (void)oreslang_int_array_try_transfer_many(source, destination, 1, out, borrowed_slot);
    int64_t element = -1;
    uint64_t child_out = alias;
    if (which == 6) (void)oreslang_int_array_try_pop_owned(source, parent, 0, &element, NULL);
    if (which == 7) (void)oreslang_int_array_try_pop_owned(source, parent, 1, &element, &child_out);
    _Exit(0);
}

/* Appending and popping owned rows validates the region each time. The work per
 * operation must grow with the slot count, not with its square. */
static void owned_validation_is_linear(void) {
    enum { ROWS = 1000 };
    OresNativeIntArrayRegion* region = NULL;
    CHECK(oreslang_int_array_try_region_open_with_limit(1024, &region) == ORES_NATIVE_ARRAY_OK);
    uint64_t parent = oreslang_int_array_new(region);
    for (int i = 0; i < ROWS; ++i) {
        uint64_t row = oreslang_int_array_new(region);
        uint64_t* place[] = {&row};
        (void)oreslang_int_array_test_take_validation_steps();
        CHECK(oreslang_int_array_try_add_owned(region, parent, i, 1, place) == ORES_NATIVE_ARRAY_OK);
        CHECK(oreslang_int_array_test_take_validation_steps() <= 40 * (uint64_t)(i + 2));
    }
    for (int i = ROWS - 1; i >= 0; --i) {
        int64_t element = -1;
        uint64_t row = 0;
        (void)oreslang_int_array_test_take_validation_steps();
        CHECK(oreslang_int_array_try_pop_owned(region, parent, 1, &element, &row) && element == i);
        CHECK(oreslang_int_array_test_take_validation_steps() <= 40 * (uint64_t)(ROWS + 1));
        oreslang_int_array_drop(region, row);
    }
    /* A deep chain must also stay linear. */
    uint64_t chain = oreslang_int_array_new(region);
    for (int i = 0; i < ROWS; ++i) {
        uint64_t outer = oreslang_int_array_new(region);
        uint64_t* place[] = {&chain};
        (void)oreslang_int_array_test_take_validation_steps();
        CHECK(oreslang_int_array_try_add_owned(region, outer, i, 1, place) == ORES_NATIVE_ARRAY_OK);
        CHECK(oreslang_int_array_test_take_validation_steps() <= 40 * (uint64_t)(ROWS + 3));
        chain = outer;
    }
    oreslang_int_array_drop(region, chain);
    oreslang_int_array_drop(region, parent);
    oreslang_int_array_region_close(region);
}

/* One more array costs the same in a full region as in an empty one, until an array
 * owns another. A dropped slot is used again before a new one. */
static void plain_arrays_are_not_scanned(void) {
    enum { MANY = 1000 };
    OresNativeIntArrayRegion* region = NULL;
    CHECK(oreslang_int_array_try_region_open_with_limit(MANY + 2, &region) == ORES_NATIVE_ARRAY_OK);
    uint64_t all[MANY];
    (void)oreslang_int_array_test_take_validation_steps();
    for (int i = 0; i < MANY; ++i) {
        all[i] = oreslang_int_array_new(region);
        for (int j = 0; j < 9; ++j) oreslang_int_array_add(region, all[i], i + j);
    }
    for (int i = 0; i < MANY; i += 3) {
        oreslang_int_array_clear(region, all[i]);
        oreslang_int_array_drop(region, all[i]);
    }
    for (int i = 0; i < MANY; i += 3) {
        all[i] = oreslang_int_array_new(region);
        oreslang_int_array_add(region, all[i], i);
    }
    CHECK(oreslang_int_array_test_take_validation_steps() == 0);
    for (int i = 0; i < MANY; ++i) CHECK(oreslang_int_array_get(region, all[i], 0) == i);
    uint64_t child = oreslang_int_array_new(region);
    uint64_t* places[] = {&child};
    CHECK(oreslang_int_array_try_add_owned(region, all[0], 1, 1, places) == ORES_NATIVE_ARRAY_OK);
    (void)oreslang_int_array_test_take_validation_steps();
    oreslang_int_array_drop(region, all[1]);
    CHECK(oreslang_int_array_test_take_validation_steps() >= MANY);
    oreslang_int_array_drop(region, all[0]); // the last owner: the next change looks once more
    oreslang_int_array_drop(region, all[2]);
    (void)oreslang_int_array_test_take_validation_steps();
    for (int i = 3; i < MANY; ++i) oreslang_int_array_drop(region, all[i]);
    CHECK(oreslang_int_array_test_take_validation_steps() == 0);
    oreslang_int_array_region_close(region);
}

/* Case 0 is the intact control. Every other case breaks one ownership rule and
 * must abort in the next whole-region check. */
enum { OWNER_CORRUPTIONS = 10 };
static void corrupt_owner(unsigned which) {
    OresNativeIntArrayRegion* region = oreslang_int_array_region_open();
    uint64_t parent = oreslang_int_array_new(region), other = oreslang_int_array_new(region);
    uint64_t a = oreslang_int_array_new(region), b = oreslang_int_array_new(region);
    const uint64_t first = a, second = b;
    uint64_t* places[] = {&a, &b};
    oreslang_int_array_add(region, other, 1);
    oreslang_int_array_add(region, first, 1);
    CHECK(oreslang_int_array_try_add_owned(region, parent, 7, 2, places) == ORES_NATIVE_ARRAY_OK);
    if (which == 1) oreslang_int_array_test_corrupt_owner(region, first, 999999, 0, 0, 0); // unknown owner
    if (which == 2) oreslang_int_array_test_corrupt_owner(region, first, parent, 1, 0, 0); // no such element
    if (which == 3) oreslang_int_array_test_corrupt_owner(region, second, parent, 0, 0, 0); // repeated ordinal
    if (which == 4) oreslang_int_array_test_corrupt_owner(region, second, parent, 0, 2, 0); // ordinal gap
    if (which == 5) oreslang_int_array_test_corrupt_owner(region, parent, 0, 0, 0, 3); // too many children
    if (which == 6) oreslang_int_array_test_corrupt_owner(region, parent, 0, 0, 0, 0); // children not counted
    if (which == 7) oreslang_int_array_test_corrupt_owner(region, other, other, 0, 0, 1); // owns itself
    if (which == 8) oreslang_int_array_test_corrupt_owner(region, parent, first, 0, 0, 2),
                    oreslang_int_array_test_corrupt_owner(region, first, parent, 0, 0, 1); // cycle of two
    if (which == 9) oreslang_int_array_test_corrupt_owner(region, other, 0, 0, 0, 1); // child that does not exist
    uint64_t fresh = 0;
    CHECK(oreslang_int_array_try_new(region, &fresh) == ORES_NATIVE_ARRAY_OK);
    _Exit(0);
}

/* Actor state keeps its handles while contents move between two regions. */
static void exchange_and_copy(void) {
    OresNativeIntArrayRegion *s = oreslang_int_array_region_open(), *d = oreslang_int_array_region_open();
    const uint64_t a = oreslang_int_array_new(s), b = oreslang_int_array_new(d);
    for (int i = 0; i < 5; ++i) oreslang_int_array_add(s, a, i);
    oreslang_int_array_add(d, b, 70); oreslang_int_array_add(d, b, 71);
    oreslang_int_array_test_fail_after(0); // an exchange allocates nothing
    CHECK(oreslang_int_array_try_exchange(s, a, d, b) == ORES_NATIVE_ARRAY_OK);
    CHECK(oreslang_int_array_length(s, a) == 2 && oreslang_int_array_get(s, a, 1) == 71);
    CHECK(oreslang_int_array_length(d, b) == 5 && oreslang_int_array_get(d, b, 4) == 4);
    // A copy that must grow fails without a change; one that fits allocates nothing.
    CHECK(oreslang_int_array_try_copy_from(s, a, d, b) == ORES_NATIVE_ARRAY_OK);
    CHECK(oreslang_int_array_length(d, b) == 2 && oreslang_int_array_get(d, b, 0) == 70);
    oreslang_int_array_test_fail_after(-1);
    const uint64_t c = oreslang_int_array_new(d);
    oreslang_int_array_test_fail_after(0);
    CHECK(oreslang_int_array_try_copy_from(s, a, d, c) == ORES_NATIVE_ARRAY_NO_MEMORY);
    CHECK(oreslang_int_array_length(d, c) == 0);
    oreslang_int_array_test_fail_after(-1);
    // Storage counts against the region that receives it.
    uint64_t full[4];
    for (int i = 0; i < 3; ++i) { full[i] = oreslang_int_array_new(d); oreslang_int_array_reserve(d, full[i], 65536); }
    oreslang_int_array_reserve(s, a, 65536);
    CHECK(oreslang_int_array_try_exchange(s, a, d, c) == ORES_NATIVE_ARRAY_LIMIT);
    CHECK(oreslang_int_array_length(s, a) == 2 && oreslang_int_array_length(d, c) == 0);
    oreslang_int_array_drop(d, full[2]);
    CHECK(oreslang_int_array_try_exchange(s, a, d, c) == ORES_NATIVE_ARRAY_OK);
    CHECK(oreslang_int_array_length(s, a) == 0 && oreslang_int_array_get(d, c, 0) == 70);
    oreslang_int_array_drop(d, full[0]); oreslang_int_array_drop(d, full[1]);
    oreslang_int_array_drop(d, b); oreslang_int_array_drop(d, c); oreslang_int_array_drop(s, a);
    oreslang_int_array_region_close(s); oreslang_int_array_region_close(d);
}
/* A view stays where it is while the array grows, loses and trades elements. */
static void views(void) {
    OresNativeIntArrayRegion *s = oreslang_int_array_region_open(), *d = oreslang_int_array_region_open();
    const uint64_t a = oreslang_int_array_new(s), b = oreslang_int_array_new(d);
    const AttoIntArrayView *const first = atto_int_array_view(s, a), *const second = atto_int_array_view(d, b);
    CHECK(first->length == 0);
    for (int i = 0; i < 1000; ++i) oreslang_int_array_add(s, a, i);
    CHECK(atto_int_array_view(s, a) == first && first->length == 1000 && first->values[999] == 999);
    first->values[3] = 42;
    CHECK(oreslang_int_array_get(s, a, 3) == 42);
    oreslang_int_array_add(d, b, 7);
    CHECK(oreslang_int_array_try_exchange(s, a, d, b) == ORES_NATIVE_ARRAY_OK);
    CHECK(first->length == 1 && first->values[0] == 7 && second->length == 1000 && second->values[3] == 42);
    oreslang_int_array_drop(s, a); oreslang_int_array_drop(d, b);
    CHECK(first->length == 0 && first->values == NULL);
    oreslang_int_array_region_close(s); oreslang_int_array_region_close(d);
}
static void *take_block(void *context, size_t bytes) { (void)context; return calloc(1, bytes); }
static void give_block(void *context, void *data) { (void)context; free(data); }
static void invalid_exchange(int mode) {
    signal(SIGABRT, SIG_DFL);
    OresNativeIntArrayRegion *s = oreslang_int_array_region_open(), *d = oreslang_int_array_region_open();
    const uint64_t a = oreslang_int_array_new(s), b = oreslang_int_array_new(s), x = oreslang_int_array_new(d);
    if (mode == 0) (void)oreslang_int_array_try_exchange(s, a, s, b);
    if (mode == 1) (void)oreslang_int_array_try_exchange(s, x, d, a);
    if (mode == 2) (void)oreslang_int_array_try_copy_from(s, a, s, b);
    if (mode == 3) { oreslang_int_array_drop(s, a); (void)oreslang_int_array_try_copy_from(s, a, d, x); }
    if (mode == 4) {
        const AttoRegionMemoryV1 memory = {NULL, take_block, give_block};
        OresNativeIntArrayRegion *own = NULL;
        CHECK(oreslang_int_array_try_region_open_cli_in(&own, &memory) == ORES_NATIVE_ARRAY_OK);
        (void)oreslang_int_array_try_exchange(s, a, own, oreslang_int_array_new(own));
    }
    if (mode == 5) { oreslang_int_array_drop(s, a); (void)atto_int_array_view(s, a); }
    if (mode == 6) (void)atto_int_array_view(d, a); // another region's array
    if (mode == 7) { // an array that owns others has no view
        uint64_t child = oreslang_int_array_new(s), *places[] = {&child};
        CHECK(oreslang_int_array_try_add_owned(s, a, 1, 1, places) == ORES_NATIVE_ARRAY_OK);
        (void)atto_int_array_view(s, a);
    }
    _exit(0);
}

int main(void) {
    exchange_and_copy();
    views();
    for (int i = 0; i != 8; ++i) {
        pid_t child = fork(); CHECK(child >= 0);
        if (!child) invalid_exchange(i);
        int status = 0; CHECK(waitpid(child, &status, 0) == child);
        CHECK(WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT);
    }
    owned_validation_is_linear();
    plain_arrays_are_not_scanned();
    for (unsigned i = 0; i != OWNER_CORRUPTIONS; ++i) {
        pid_t child = fork(); CHECK(child >= 0);
        if (!child) corrupt_owner(i);
        int status = 0; CHECK(waitpid(child, &status, 0) == child);
        if (!i) CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
        else CHECK(WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT);
    }
    success(); quota(0); quota(1);
    owned_tree();
    cross_region_append();
    pop_owned();
    reuse_slots();
    for (unsigned i = 0; i != 8; ++i) {
        pid_t child = fork(); CHECK(child >= 0);
        if (!child) invalid(i);
        int status = 0; CHECK(waitpid(child, &status, 0) == child);
        CHECK(WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT);
    }
    for (unsigned i = 0; i != 8; ++i) {
        pid_t child = fork(); CHECK(child >= 0);
        if (!child) invalid_tree(i);
        int status = 0; CHECK(waitpid(child, &status, 0) == child);
        CHECK(WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT);
    }
    return 0;
}
