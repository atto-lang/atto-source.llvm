//! The browser compiler writes a signal graph as ordinary Atto statements and compiles those.
//! So a change to the statement syntax must not leave that generated text behind.

const PROGRAMS: [(&str, &str); 9] = [
    ("main", include_str!("../../tests/fixtures/reactive-main.atto")),
    ("multi", include_str!("../../tests/fixtures/reactive-multi.atto")),
    ("diamond", include_str!("../../tests/fixtures/reactive-diamond.atto")),
    ("branch", include_str!("../../tests/fixtures/reactive-branch.atto")),
    ("text", include_str!("../../tests/fixtures/reactive-text.atto")),
    ("scope", include_str!("../../tests/fixtures/reactive-scope.atto")),
    ("loan", include_str!("../../tests/fixtures/reactive-loan.atto")),
    ("projection", include_str!("../../tests/fixtures/reactive-projection.atto")),
    ("switch", include_str!("../../tests/fixtures/reactive-switch.atto")),
];

#[test]
fn every_signal_program_compiles_to_wasm() {
    for (name, source) in PROGRAMS {
        if let Err(error) = atto_compiler::compile(source) {
            panic!("reactive-{name}.atto: {error}");
        }
    }
}
