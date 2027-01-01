//! Arrays of int, bool and plain enum values are read and written through a
//! view of the array, which compiled code loads once. The test host moves the
//! elements on every push and empties an array when it is dropped.
#[path = "support/nominal_guest.rs"]
mod nominal_guest;
use nominal_guest::run;

fn check(source: &str, expected: i64) {
    assert_eq!(run(source), Some(expected), "{source}");
}

#[test]
fn elements_are_read_where_they_are_after_a_push() {
    check(
        "fnc grow(borrow! mut Array<int> xs, int by): int {
           let int before = xs[0];
           for (let int i = 0; i < by; i++) { val last = xs[xs.size - 1]; xs.add(last + xs[0]); }
           return before * 100 + xs[xs.size - 1];
         }
         pub fnc main(): int {
           const mut xs = new Array<int>();
           xs.add(1); xs.set(0, 2);
           val seen = grow(borrow! mut xs, 9);
           let int sum = 0;
           for (const x of xs) { sum = sum + x; }
           return seen * 1000 + sum;
         }",
        // 2, 4, .. 20
        220 * 1000 + 110,
    );
}

#[test]
fn a_local_of_a_loop_reads_the_array_of_its_round() {
    check(
        "fnc make(int from): Array<int> {
           const mut made = new Array<int>();
           for (let int i = 0; i < 3; i++) { made.add(from + i); }
           return take! made;
         }
         fnc total(Array<int> xs): int {
           let int sum = 0;
           for (let int i = 0; i < xs.size; i++) { sum = sum + xs[i]; }
           return sum;
         }
         pub fnc main(): int {
           let int sum = 0;
           for (let int round = 0; round < 30; round++) {
             const mut xs = make(round);
             const Array<int> same = xs;
             if (round > 27) { const inner = make(100); sum = sum + inner[round - 28]; }
             sum = sum + same[1] + total(same);
           }
           return sum;
         }",
        // 4 * (round + 1) for 30 rounds, then 100 and 101
        4 * 465 + 201,
    );
}

#[test]
fn two_names_and_two_arrays_are_kept_apart() {
    check(
        "fnc copy(Array<int> from, borrow! mut Array<int> to): void {
           for (let int i = 0; i < from.size; i++) { to.set(i, from[i] * 2); }
           return;
         }
         fnc later(borrow! mut Array<int> to, Array<int> from): int { copy(to: borrow! mut to, from: from); return to[1]; }
         pub fnc main(): int {
           const mut a = new Array<int>(); const mut b = new Array<int>();
           for (let int i = 0; i < 4; i++) { a.add(i + 1); b.add(0); }
           copy(a, borrow! mut b);
           val doubled = b[3];
           copy(b, borrow! mut a);
           return later(borrow! mut b, a) * 1000 + doubled * 100 + a[2];
         }",
        16 * 1000 + 800 + 12,
    );
}

#[test]
fn loops_over_elements_keep_their_edges() {
    check(
        "define enum Color as RED, GREEN end
         fnc evens(Array<int> xs): int {
           let int sum = 0;
           for (const x of xs) { if ((x & 1) == 1) { continue; } if (x > 6) { break; } sum = sum + x; }
           return sum;
         }
         pub fnc main(): int {
           const mut xs = new Array<int>();
           for (const x of xs) { return 1; }
           for (let int i = 0; i < 9; i++) { xs.add(i); }
           const mut flags = new Array<bool>(); flags.add(true); flags.add(false); flags.add(true);
           let int both = 0;
           for (const flag of flags) { for (const again of flags) { if (flag && again) { both = both + 1; } } }
           const mut colors = new Array<Color>(); colors.add(Color.RED); colors.add(Color.GREEN);
           let int green = 0;
           for (const color of colors) { if (color == Color.GREEN) { green = green + 1; } }
           return evens(xs) * 100 + both * 10 + green;
         }",
        1200 + 40 + 1,
    );
}

#[test]
fn temporaries_and_recursion_pass_their_arrays() {
    check(
        "fnc make(int n): Array<int> { const mut made = new Array<int>(); made.add(n); made.add(n + 1); return take! made; }
         fnc sum(Array<int> xs, int at): int { if (at == xs.size) { return 0; } return xs[at] + sum(xs, at + 1); }
         pub fnc main(): int {
           let int all = 0;
           for (let int i = 0; i < 100; i++) { all = all + sum(make(i), 0); }
           return all;
         }",
        10_000,
    );
}

#[test]
fn a_missing_element_fails_or_is_none() {
    let source = |read: &str| {
        format!(
            "fnc read(borrow! mut Array<int> xs, int at): int {{ {read} }}
             pub fnc main(): int {{ const mut xs = new Array<int>(); xs.add(5); return read(borrow! mut xs, AT); }}"
        )
    };
    let get = source("return xs.get_copy(at).unwrap_or(9) + xs.size;");
    for (at, expected) in [("0", 6), ("1", 10), ("-1", 10)] {
        check(&get.replace("AT", at), expected);
    }
    for body in ["return xs[at];", "xs.set(at, 1); return 0;"] {
        let source = source(body);
        assert_eq!(run(&source.replace("AT", "1")), None);
        assert_eq!(run(&source.replace("AT", "-1")), None);
    }
}

#[test]
fn a_function_value_gets_only_the_arguments_of_its_type() {
    // Code that calls a value does not know the function, so no view is passed.
    check(
        "fnc total(Array<int> xs): int {
           let int sum = 0;
           for (const x of xs) { sum = sum + x; }
           return sum + xs[0];
         }
         fnc twice((fnc(Array<int>) => int) f, Array<int> xs): int { return f(xs) + f(xs); }
         pub fnc main(): int {
           const mut xs = new Array<int>();
           for (let int i = 1; i < 5; i++) { xs.add(i); }
           val int by = xs[1]; val bool up = xs.size > 3;
           val scaled = |Array<int> ys| : int -> {
             let int sum = 0;
             for (let int i = 0; i < ys.size; i++) { sum = sum + ys[i] * (up ? by : 1); }
             return sum;
           };
           return twice(total, xs) * 1000 + twice(scaled, xs) * 10 + total(xs) - 11;
         }",
        22 * 1000 + 40 * 10,
    );
}
