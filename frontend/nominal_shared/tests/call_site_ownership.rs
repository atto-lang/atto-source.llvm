//! `mut` and `rebind` parameters in the frontend copied from
//! atto-source.cranelift. Its tests/nominal_call_site_ownership.rs has the full
//! set and runs the programs; these cases check that the copy LLVM code is
//! generated from has the same rules.
use atto_nominal_source::parse;

const ITEMS: &str = "
define class Item as pub let int x; end
define class Box as
  val Item item;
  pub constructor(rebind Item item) { self.item = take! item; }
end
fnc wrap(rebind Item item): Box { return new Box(take! item); }
fnc wrap_next(mut Item item): Box { set item.x <- item.x + 1; return new Box(take! item); }
fnc look(rebind Item item): int { return item.x; }
fnc bump(mut Item item): void { set item.x <- item.x + 1; return; }
fnc plain(Item item): int { return item.x; }
";

fn main_with(body: &str) -> String {
    format!("{ITEMS}\npub fnc main(): int {{ let mut Item a = new Item(41); {body} }}")
}

#[track_caller]
fn accepts(source: &str) {
    parse(source, &[]).unwrap_or_else(|error| panic!("{source}\n{error}"));
}

#[track_caller]
fn refuses(source: &str, reason: &str) {
    let error = match parse(source, &[]) {
        Ok(_) => panic!("accepted: {source}"),
        Err(error) => error,
    };
    assert!(error.contains(reason), "{source}\n{error}");
}

#[test]
fn a_parameter_that_keeps_its_value_needs_a_transfer() {
    for call in ["wrap", "wrap_next"] {
        accepts(&main_with(&format!(
            "val kept = {call}(take! a); return 0;"
        )));
        for argument in ["a", "borrow! a"] {
            refuses(
                &main_with(&format!("val kept = {call}({argument}); return 0;")),
                "E_OWNERSHIP: the body keeps parameter item",
            );
        }
    }
}

#[test]
fn a_parameter_that_only_borrows_accepts_both() {
    accepts(&main_with("return look(a) + look(borrow! a) + a.x;"));
    accepts(&main_with("bump(borrow! a); return a.x;"));
    for call in ["look", "bump"] {
        accepts(&main_with(&format!("{call}(take! a); return 0;")));
        refuses(
            &main_with(&format!("{call}(take! a); return a.x;")),
            "E_MOVED",
        );
    }
}

#[test]
fn the_markers_grant_nothing_else() {
    refuses(
        &main_with("return plain(take! a);"),
        "declare the parameter mut or rebind",
    );
    refuses(
        &format!(
            "{ITEMS} fnc write(rebind Item item): void {{ set item.x <- 1; return; }}
                  pub fnc main(): int {{ write(new Item(1)); return 0; }}"
        ),
        "in callable write",
    );
    refuses(
        "define class Item as pub let int x; end
         fnc f(rebind take! Item item): int { return item.x; }
         pub fnc main(): int { return 0; }",
        "belongs at the call",
    );
}

#[test]
fn a_missing_method_is_reported_when_a_body_calls_it() {
    refuses(
        "define class Item as pub let int x; end
         define interface Sink as accept(mut Item item): int; end
         define class Empty implements Sink as pub let int n; end
         fnc send(mut Sink sink, mut Item item): int { return sink.accept(take! item); }
         pub fnc main(): int { return 0; }",
        "missing interface implementation accept",
    );
}
