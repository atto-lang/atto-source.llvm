//! `send` returns `Result<Ack, SendError>` (atto-spec spec/05-actors-and-state.md,
//! "Mailboxes and sends"). `actor_send_result_guest.mjs` runs accepted programs;
//! this file covers what is refused, and that ignoring the result changes nothing.
use atto_compiler::{check::Import, check_source};

const WORKER: &str = "define actor Worker as
  receive(ActorMail<int> mail): void { return; }
end
";

fn error(source: &str) -> String {
    match check_source(source) {
        Ok(_) => panic!("accepted:\n{source}"),
        Err(e) => format!("{e:?}"),
    }
}

fn main_with(body: &str) -> String {
    format!("{WORKER}pub fnc main(): int {{ val w = spawn Worker(); {body} return 0; }}")
}

fn imports(body: &str) -> Vec<Import> {
    check_source(&main_with(body)).unwrap().imports
}

#[test]
fn only_a_program_that_reads_the_answer_asks_the_host_for_one() {
    assert_eq!(imports("w.send(1); w.send(2);"), [Import::ActorSpawn, Import::ActorSend]);
    assert_eq!(imports("val r = w.send(1);"), [Import::ActorSpawn, Import::ActorSendResult]);
    assert_eq!(imports("w.send(1); if w.send(2).is_ok() then return 1; fi"),
        [Import::ActorSpawn, Import::ActorSend, Import::ActorSendResult]);
}

#[test]
fn a_result_is_not_an_int_although_it_is_stored_as_one() {
    for (body, code) in [
        ("int r = w.send(1);", "E_TYPE"),
        ("return w.send(1);", "E_TYPE"),
        ("return w.send(1) + 1;", "E_TYPE"),
        ("w.send(w.send(1));", "E_TYPE"),
        ("if w.send(1) then return 1; fi", "E_TYPE"),
        ("if w.send(1) == w.send(2) then return 1; fi", "E_UNSUPPORTED"),
        ("stdio.println(w.send(1));", "E_UNSUPPORTED"),
        ("stdio.println(\"a\" + w.send(1));", "E_TYPE"),
        ("match w.send(1) over on Ok(a) -> { stdio.println(a); } on _ -> { } end", "E_UNSUPPORTED"),
        ("match w.send(1) over on Ok(a) -> { return a; } on _ -> { } end", "E_TYPE"),
        ("match w.send(1) over on Err(e) -> { return e; } on _ -> { } end", "E_TYPE"),
        ("match w.send(1) over on 1 -> { } on _ -> { } end", "E_TYPE"),
        ("let mut r = w.send(1); set r <- 1;", "E_TYPE"),
    ] {
        let e = error(&main_with(body));
        assert!(e.contains(code), "{body}: {e}");
    }
}

#[test]
fn both_outcomes_must_be_handled_and_only_real_members_exist() {
    for (body, code) in [
        ("match w.send(1) over on Ok(a) -> { } end", "E_MATCH"),
        ("match w.send(1) over on Err(e) -> { } end", "E_MATCH"),
        ("match w.send(1) over on Ok(a) when a.sequence > 1 -> { } on Err(e) -> { } end", "E_MATCH"),
        ("match w.send(1) over on Ok(a) -> { } on Ok(b) -> { } on _ -> { } end", "E_MATCH"),
        ("match w.send(1) over on Some(a) -> { } on _ -> { } end", "E_TYPE"),
        ("match w.send(1) over on Ok(a) -> { return a.code; } on _ -> { } end", "E_TYPE"),
        ("match w.send(1) over on Err(e) -> { return e.sequence; } on _ -> { } end", "E_TYPE"),
        ("val r = w.send(1); val s = r.sequence;", "E_TYPE"),
        ("val r = w.send(1).is_ok;", "E_TYPE"),
        ("val r = w.send(1).is_ok(1);", "E_ARITY"),
        ("val r = w.send(1).unwrap();", "E_TYPE"),
    ] {
        let e = error(&main_with(body));
        assert!(e.contains(code), "{body}: {e}");
    }
}

#[test]
fn a_program_cannot_make_or_store_a_result() {
    for (top, code) in [
        ("fnc f(): Result<Ack, SendError> { return Ok(1); }", "E_TYPE"),
        ("fnc f(): Result<Ack, SendError> { return Err(\"a\"); }", "E_TYPE"),
        ("fnc f(): Ack { return 1; }", "E_TYPE"),
        ("fnc f(ActorRef<Worker> w): Result<Ack, SendError> { val a = w.send(1)?; return w.send(2); }", "E_TYPE"),
        ("fnc f(): Option<Ack> { return None; }", "E_UNSUPPORTED_TYPE"),
        ("fnc f(): Result<int, SendError> { return Ok(1); }", "E_UNSUPPORTED_TYPE"),
        ("fnc f(): Result<Ack, string> { return Ok(1); }", "E_UNSUPPORTED_TYPE"),
        ("define class C as pub let Ack a = 1; end", "E_UNSUPPORTED_TYPE"),
        ("define actor B as receive(ActorMail<Ack> mail): void { return; } end", "E_UNSUPPORTED_TYPE"),
        ("define actor B as state { let Ack a = 1; } receive(ActorMail<int> mail): void { return; } end", "E_UNSUPPORTED"),
        ("define actor B as state { let int n = 0; } receive(ActorMail<int> mail): void { val w = spawn Worker();
            self.handle_state(critical-write |s| -> { if w.send(1).is_ok() then s.n = 1; fi }); return; } end", "E_UNSUPPORTED_CRITICAL"),
    ] {
        let e = error(&format!("{WORKER}{top}\npub fnc main(): int {{ return 0; }}"));
        assert!(e.contains(code), "{top}: {e}");
    }
}

#[test]
fn a_file_may_have_its_own_ack() {
    let own = "define class Ack as pub let int n = 1; end\n";
    let uses = |f: &str| format!("{WORKER}{own}{f}pub fnc main(): int {{ val w = spawn Worker(); val a = new Ack(); return w.send(1).is_ok() ? a.n : 0; }}");
    check_source(&uses("")).unwrap();
    // The name would mean two things here.
    let e = error(&uses("fnc f(ActorRef<Worker> w): Result<Ack, SendError> { return w.send(1); }\n"));
    assert!(e.contains("E_UNSUPPORTED_TYPE"), "{e}");
}
