//! A failed `unwrap()` is an ordinary throw, and only `expect` panics
//! (atto-spec language/trap-result-v1.md, "Checked unwrap failures").
#[path = "support/nominal_guest.rs"]
mod nominal_guest;
use nominal_guest::{output, run};

const HELPERS: &str = "
fnc option(bool some): Option<int> { if some { return Some(7); } return None; }
fnc result(bool ok): Result<String, int> { if ok { return Ok(\"text\"); } return Err(3); }
";

#[test]
fn the_error_says_what_failed_and_cleanup_runs() {
    let source = format!(
        "{HELPERS}
         fnc cleaned(): int {{
           try {{ return option(false).unwrap(); }} finally {{ stdio.println(\"cleanup\"); }}
         }}
         pub fnc main(): int {{
           try {{ val int n = cleaned(); stdio.println(\"WRONG\"); }} catch (e) {{ stdio.println(e.message); }}
           try {{ val s = result(false).unwrap(); stdio.println(\"WRONG\"); }} catch (e) {{ stdio.println(e.message); }}
           stdio.println(result(true).unwrap());
           return option(true).unwrap();
         }}"
    );
    assert_eq!(
        output(&source).trim(),
        "cleanup\n\
         called Option::unwrap() on a None value\n\
         called Result::unwrap() on an Err value\n\
         text\n7"
    );
}

#[test]
fn trap_takes_it_as_an_err() {
    let source = format!(
        "{HELPERS}
         pub fnc main(): int {{
           val r = trap! option(false).unwrap();
           do match r over
             on Ok(v) -> {{ stdio.println(\"WRONG\"); }}
             on Err(e) -> {{ stdio.println(e.message); }}
           end
           return 42;
         }}"
    );
    assert_eq!(
        output(&source).trim(),
        "called Option::unwrap() on a None value\n42"
    );
}

/// Nothing else here throws, so `unwrap()` alone has to bring the error's texts.
#[test]
fn it_can_be_the_only_throw_of_a_program() {
    let source = "pub fnc main(): int {
           val Option<int> none = None;
           try { return none.unwrap(); } catch (e) { stdio.println(e.message); return 42; }
         }";
    assert_eq!(
        output(source).trim(),
        "called Option::unwrap() on a None value\n42"
    );
}

#[test]
fn objects_survive_many_failed_unwraps() {
    let source = "define class Box as pub val int n; pub constructor(int n) { self.n = n; } end
         fnc box(bool some): Option<Box> { if some { return Some(new Box(6)); } return None; }
         pub fnc main(): int {
           val kept = new Box(5);
           let int rounds = 0;
           while rounds < 20000 do
             try { val b = box(false).unwrap(); return 1; } catch (e) { set rounds <- rounds + 1; }
           done
           val b = box(true).unwrap();
           return kept.n * 10 + b.n;
         }";
    assert_eq!(run(source), Some(56));
}

#[test]
fn without_a_handler_the_program_fails() {
    for body in [
        "return option(false).unwrap();",
        "val s = result(false).unwrap(); return 1;",
    ] {
        let source = format!("{HELPERS}pub fnc main(): int {{ {body} }}");
        assert_eq!(run(&source), None, "{body}");
    }
}

#[test]
fn a_catch_does_not_take_a_failed_expect() {
    let source = format!(
        "{HELPERS}
         pub fnc main(): int {{
           try {{ return option(false).expect(\"none\"); }} catch (e) {{ return 1; }}
         }}"
    );
    assert_eq!(run(&source), None);
}
