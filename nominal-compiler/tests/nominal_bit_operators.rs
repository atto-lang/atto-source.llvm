//! `|` on two ints, and `^^` and `xor` on two bools, with values that are only
//! known when the program runs.
#[path = "support/nominal_guest.rs"]
mod nominal_guest;
use nominal_guest::run;

#[test]
fn or_and_xor_run_as_written() {
    let source = "
        fnc either(int a, int b): int { return a | b; }
        fnc one(bool a, bool b): bool { return (a ^^ b) && (b xor a); }
        pub fnc main(): int {
            if one(true, true) || one(false, false) { return -1; }
            if !one(true, false) || !one(false, true) { return -2; }
            if either(-8, 3) != -5 { return -3; }
            return either(12, 3) + either(1 <<< 62, 1) - (1 <<< 62);
        }";
    assert_eq!(run(source), Some(16));
}
