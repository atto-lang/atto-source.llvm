//! Every actor reaches its fields only through `handle_state` (owner ruling,
//! 2026-12-31; atto-spec chapter 05). `actor_handle_state_guest.mjs` runs the
//! accepted programs; this file covers what is refused, and why.
use atto_compiler::{check::{TExpr, TStmt}, check_source, compile};

/// One actor with an `int` and a `bool` in state and a fixed `limit`.
fn actor(receive: &str) -> String {
    format!("define actor Counter as
  let int total = 0;
  let bool seen = false;
  val int limit = 10;
  pub fnc current(): int {{ return self.handle_state(critical-read |s| -> s.total); }}
  receive(ActorMail<int> mail): void {{ {receive} return; }}
end
fnc twice(int n): int {{ return n * 2; }}
pub fnc main(): int {{ val c = spawn Counter(); c.send(1); return 0; }}")
}

#[test]
fn guards_are_accepted() {
    for receive in [
        "self.handle_state(critical-write |s| -> { s.total = s.total + mail.value; });",
        "handle_state(critical-write |s| -> { s.total += mail.value; });",
        "self.handle_state(critical-write |s| -> { set s.total <- mail.value; s.seen = true; });",
        "val n = self.handle_state(critical-write |s| -> { s.total = s.total + 1; return s.total; }); stdio.println(n);",
        "val n = self.handle_state(critical-write |s| -> { s.total = 1; ^ s.total; }); stdio.println(n);",
        "self.handle_state(critical-write |st| -> { val int next = st.total + 1; if next > st.limit then st.total = 0; else st.total = next; fi });",
        "if self.handle_state(critical-read |s| -> s.seen) then stdio.println(1); fi",
        "if self.handle_state(critical-read |s| -> And(s.seen, s.total > 3)) then stdio.println(1); fi",
        "stdio.println(self.handle_state(critical-read |s| -> s.total) + self.current());",
        "self.handle_state(critical-write |s| -> { for let int i = 0; i < 9; i++ do if i == 3 then break; fi s.total = i; done });",
        "self.handle_state(critical-write |s| -> { s.total = 1; return; });",
    ] {
        if let Err(e) = compile(&actor(receive)) { panic!("{receive}\n{}: {}", e.code, e.message); }
    }
}

#[test]
fn everything_else_is_refused() {
    for (receive, code) in [
        // direct access, whatever the field's kind
        ("self.total = 1;", "E_SEALED"),
        ("self.total = self.total + 1;", "E_SEALED"),
        ("stdio.println(self.total);", "E_SEALED"),
        ("stdio.println(self.limit);", "E_SEALED"),
        ("self.handle_state(critical-write |s| -> { s.total = self.total; });", "E_SEALED"),
        // the mode and the name of the loan
        ("self.handle_state(|s| -> s.total);", "E_SEALED"),
        ("self.handle_state(critical-update |s| -> s.total);", "E_SEALED"),
        ("self.handle_state(critical - read |s| -> s.total);", "E_SYNTAX"),
        ("self.handle_state(critical-read |_| -> 1);", "E_SEALED"),
        ("self.handle_state(critical-read |mail| -> mail.total);", "E_SEALED"),
        ("self.handle_state(critical-read |s| -> { s.total = 1; });", "E_READONLY"),
        ("self.handle_state(critical-read |s| -> { set s.total <- 1; });", "E_READONLY"),
        ("self.handle_state(critical-read |s| -> { s.total += 1; });", "E_READONLY"),
        ("self.handle_state(critical-write |s| -> { s.limit = 1; });", "E_IMMUTABLE"),
        ("self.handle_state(critical-write |s| -> { s = 1; });", "E_IMMUTABLE"),
        // the loan does not escape
        ("val x = self.handle_state(critical-read |s| -> s);", "E_ESCAPE"),
        ("self.handle_state(critical-write |s| -> { val x = s; });", "E_ESCAPE"),
        ("self.handle_state(critical-read |s| -> s.total); stdio.println(s.total);", "E_UNBOUND"),
        // nothing that could run other code, suspend or leave early
        ("self.handle_state(critical-write |s| -> { s.total = self.handle_state(critical-read |t| -> t.total); });", "E_BORROW"),
        ("self.handle_state(critical-write |s| -> { s.total = self.current(); });", "E_BORROW"),
        ("self.handle_state(critical-write |s| -> { s.total = twice(mail.value); });", "E_UNSUPPORTED_CRITICAL"),
        ("self.handle_state(critical-read |s| -> { stdio.println(s.total); });", "E_UNSUPPORTED_CRITICAL"),
        ("self.handle_state(critical-read |s| -> { if s.seen then return; fi s.total; });", "E_UNSUPPORTED_CRITICAL"),
        ("loop self.handle_state(critical-write |s| -> { break; }); done", "E_SYNTAX"),
        // ordinary name and type rules
        ("self.handle_state(critical-read |s| -> s.missing);", "E_UNBOUND"),
        ("self.handle_state(critical-write |s| -> { s.total = true; });", "E_TYPE"),
    ] {
        match compile(&actor(receive)) {
            Err(e) => assert_eq!(e.code, code, "{receive}\n{}", e.message),
            Ok(_) => panic!("accepted: {receive}"),
        }
    }
}

#[test]
fn handle_state_belongs_to_actors() {
    let own = "define actor A as
  let int n = 0;
  pub fnc handle_state(int x): int { return x; }
  receive(ActorMail<int> mail): void { return; }
end
pub fnc main(): int { return 0; }";
    assert_eq!(compile(own).unwrap_err().code, "E_SEALED");
    // elsewhere it is an ordinary name
    compile("fnc handle_state(int x): int { return x; } pub fnc main(): int { return handle_state(0); }").unwrap();
    compile("define class Box as
  pub let int n = 1;
  pub fnc handle_state(int x): int { return self.n + x; }
end
pub fnc main(): int { val b = new Box(); return b.handle_state(0); }").unwrap();
}

/// A guard adds no new typed operation, so every backend that lowers actor
/// state already lowers guards.
#[test]
fn a_guard_lowers_to_plain_state_access() {
    let typed = check_source(&actor("self.handle_state(critical-write |s| -> { s.total = s.total + mail.value; });")).unwrap();
    let receive = &typed.funcs[typed.actors[0].receive.unwrap() as usize];
    let TStmt::Block(guard) = &receive.body[0] else { panic!("{:?}", receive.body) };
    assert!(matches!(guard.as_slice(), [TStmt::GlobalSet(0, _)]), "{guard:?}");
    let current = typed.funcs.iter().find(|f| f.name == "Counter.current").unwrap();
    assert!(matches!(&current.body[0], TStmt::Return(Some(v)) if matches!(v.e, TExpr::GlobalGet(0))), "{:?}", current.body);
}
