//! Starting values of an actor: `init { ... }`, `on_start`, `take_init` and
//! `spawn A() with { init { ... } }` (atto-spec language/actor-spawn-options-v1.md,
//! "Integer startup profile"). `actor_typed_start_guest.mjs` runs accepted
//! programs; this file covers what is refused, and why.
use atto_compiler::{check::{TExpr, TStmt}, check_source, compile};

/// The Worker of atto-spec conformance/actor-init/snapshot.atto, without the
/// parts that this frontend lacks: String mail, replies and `await`.
const WORKER: &str = "define actor Worker as
  init { int seed; int step; }
  state { let int count; }

  on_start(): void {
    const data = self.take_init();
    self.handle_state(critical-write |s| -> { s.count = data.seed + data.step; });
    return;
  }

  receive(ActorMail<int> mail): void {
    stdio.println(self.handle_state(critical-read |s| -> s.count));
    return;
  }
end
pub fnc main(): int {
  let int step = 2;
  val left = spawn Worker() with { init { step = step; seed = 40; } };
  set step <- 9;
  val right = spawn Worker() with { init { seed = 40; step = step; } };
  left.send(1);
  right.send(1);
  return 0;
}";

fn error(source: &str) -> String {
    match check_source(source) {
        Ok(_) => panic!("accepted:\n{source}"),
        Err(e) => format!("{e:?}"),
    }
}

/// WORKER with every `from` replaced, as the rows of reject.tsv ask.
fn changed(from: &str, to: &str) -> String {
    assert!(WORKER.contains(from), "{from}");
    WORKER.replace(from, to)
}

#[test]
fn starting_values_keep_source_order_and_name_their_field() {
    let p = check_source(WORKER).unwrap();
    let start = p.actors[0].start.unwrap();
    assert_eq!((start.values, p.funcs[start.func as usize].params.len()), (2, 2));
    let mut orders = Vec::new();
    for s in &p.funcs[p.main as usize].body {
        if let TStmt::Set(_, e) = s {
            if let TExpr::Spawn(0, values) = &e.e {
                orders.push(values.iter().map(|v| v.0).collect::<Vec<_>>());
            }
        }
    }
    assert_eq!(orders, [[1, 0], [0, 1]]);
    compile(WORKER).unwrap();
}

#[test]
fn rejected_as_in_the_specification() {
    let assign = "self.handle_state(critical-write |s| -> { s.count = data.seed + data.step; });";
    let rows = [
        ("step = step;", "", "E_INIT_MISSING"),
        ("step = step;", "other = 1;", "E_INIT_UNKNOWN"),
        ("step = step;", "step = true;", "E_INIT_TYPE"),
        ("step = step;", "seed = 1;", "E_SPAWN_OPTION_DUPLICATE"),
        ("int step; }", "int seed; }", "E_INIT_DUPLICATE"),
        (" with { init { step = step; seed = 40; } }", "", "E_INIT_MISSING"),
        ("self.handle_state(critical-write", "const again = self.take_init(); self.handle_state(critical-write", "E_INIT_TAKE"),
        ("stdio.println(", "const later = self.take_init(); stdio.println(", "E_INIT_TAKE"),
        ("const data", "let data", "E_INIT_TAKE"),
        ("int seed; int step;", "int seed; bool step;", "E_INIT_TYPE"),
        ("step = step;", "step = [1, 2];", "E_INIT_TYPE"),
        ("const data = self.take_init();", "const data = self.take_init(1);", "E_INIT_TAKE"),
        ("on_start(): void {", "take_init(): void { return; } on_start(): void {", "E_INIT_TAKE"),
        (assign, "self.count = data.seed + data.step;", "E_SEALED"),
        ("self.handle_state(critical-read |s| -> s.count)", "self.count", "E_SEALED"),
    ];
    for (from, to, code) in rows {
        let e = error(&changed(from, to));
        assert!(e.contains(code), "{from} => {to}: expected {code}, got {e}");
    }
}

#[test]
fn other_mistakes_are_refused() {
    let assign = "self.handle_state(critical-write |s| -> { s.count = data.seed + data.step; });";
    let rows = [
        // the values and their schema
        ("const data = self.take_init();", "", "E_INIT_TAKE"),
        ("init { int seed; int step; }", "", "E_INIT_TAKE"),
        ("init { int seed; int step; }", "init { }", "E_INIT_SCHEMA"),
        ("init { int seed; int step; }", "init { int seed; int step; } init { int more; }", "E_INIT_DUPLICATE"),
        ("data.seed + data.step", "data.other", "E_INIT_UNKNOWN"),
        ("return;\n  }\n\n  receive", "val d = data; return;\n  }\n\n  receive", "E_INIT_TAKE"),
        // the spawn
        ("init { step = step; seed = 40; }", "init { step = step; } init { seed = 40; }", "E_SPAWN_OPTION_DUPLICATE"),
        ("init { step = step; seed = 40; }", "schedule { affinity = sticky; }", "E_UNSUPPORTED"),
        ("init { step = step; seed = 40; }", "", "E_INIT_MISSING"),
        ("spawn Worker() with", "spawn Worker(1) with", "E_ACTOR"),
        // on_start
        ("on_start(): void {", "on_start(): int {", "E_TYPE"),
        ("on_start(): void {", "on_start(int n): void {", "E_SYNTAX"),
        ("on_start(): void {", "pub on_start(): void {", "E_ACTOR"),
        ("on_start(): void {", "fnc on_start(): void {", "E_ACTOR"),
        ("on_start(): void {", "on_start(): void { return; } on_start(): void {", "E_DUPLICATE"),
        ("stdio.println(", "self.on_start(); stdio.println(", "E_ACTOR"),
        // every field gets its first value exactly there
        (assign, "", "E_UNINITIALIZED"),
        (assign, "if data.step != 2 then self.handle_state(critical-write |s| -> { s.count = 1; }); fi", "E_UNINITIALIZED"),
        (assign, "self.handle_state(critical-write |s| -> { if data.step > 2 then s.count = 1; fi });", "E_UNINITIALIZED"),
        (assign, "self.handle_state(critical-write |s| -> { let int i = 0; while i < data.step do s.count = i; set i <- i + 1; done });", "E_UNINITIALIZED"),
        (assign, "if data.step > 2 then return; fi self.handle_state(critical-write |s| -> { s.count = 1; });", "E_UNINITIALIZED"),
        (assign, "self.handle_state(critical-write |s| -> { s.count = s.count + 1; });", "E_UNINITIALIZED"),
        ("let int count;", "let int count = 0;", "E_UNSUPPORTED"),
        ("let int count;", "let string count;", "E_UNSUPPORTED"),
        ("let int count;", "val int count;", "E_UNSUPPORTED"),
        // no effects yet
        ("const data = self.take_init();", "const data = self.take_init(); stdio.println(1);", "E_UNSUPPORTED"),
        ("const data = self.take_init();", "const data = self.take_init(); self.help();", "E_UNSUPPORTED"),
        ("const data = self.take_init();", "const data = self.take_init(); val w = spawn Worker() with { init { seed = 1; step = 1; } };", "E_UNSUPPORTED"),
    ];
    for (from, to, code) in rows {
        let source = changed(from, to).replace("  receive(", "  fnc help(): int { return 1; }\n  receive(");
        let e = error(&source);
        assert!(e.contains(code), "{from} => {to}: expected {code}, got {e}");
    }
    // Only an actor that has on_start may leave a field without a value.
    let e = error("define actor A as state { let int n; } receive(ActorMail<int> m): void { return; } end
        pub fnc main(): int { val a = spawn A(); a.send(1); return 0; }");
    assert!(e.contains("E_UNSUPPORTED"), "{e}");
    // Values for an actor that declares none.
    let e = error("define actor A as receive(ActorMail<int> m): void { return; } end
        pub fnc main(): int { val a = spawn A() with { init { n = 1; } }; a.send(1); return 0; }");
    assert!(e.contains("E_INIT_UNKNOWN"), "{e}");
}

#[test]
fn accepted_forms() {
    let assign = "self.handle_state(critical-write |s| -> { s.count = data.seed + data.step; });";
    for to in [
        "if data.step > 2 then self.handle_state(critical-write |s| -> { s.count = 1; }); else self.handle_state(critical-write |s| -> { s.count = 2; }); fi",
        "self.handle_state(critical-write |s| -> { if data.step > 2 then s.count = 1; else s.count = 2; fi });",
        "val n = data.seed * 2; self.handle_state(critical-write |s| -> { s.count = n; s.count = s.count + data.step; });",
        "let int n = 0; while n < data.step do set n <- n + 1; done self.handle_state(critical-write |s| -> { s.count = n; });",
    ] {
        check_source(&changed(assign, to)).unwrap_or_else(|e| panic!("{to}: {e:?}"));
    }
    check_source(&changed("const data", "val data")).unwrap();
    // on_start without starting values, and options that say nothing.
    for spawn in ["spawn A()", "spawn A() with { }", "spawn A() with { init { } }"] {
        check_source(&format!("define actor A as
            state {{ let int n; let bool on; }}
            on_start(): void {{ self.handle_state(critical-write |s| -> {{ s.n = 5; s.on = true; }}); return; }}
            receive(ActorMail<int> m): void {{ return; }}
          end
          pub fnc main(): int {{ val a = {spawn}; a.send(1); return 0; }}")).unwrap_or_else(|e| panic!("{spawn}: {e:?}"));
    }
}

#[test]
fn at_most_256_starting_values() {
    let program = |n: usize| {
        let list = |f: &dyn Fn(usize) -> String| (0..n).map(f).collect::<String>();
        format!("define actor A as
            init {{ {} }}
            state {{ let int n; }}
            on_start(): void {{ const d = self.take_init(); self.handle_state(critical-write |s| -> {{ s.n = d.v{}; }}); return; }}
            receive(ActorMail<int> m): void {{ return; }}
          end
          pub fnc main(): int {{ val a = spawn A() with {{ init {{ {} }} }}; a.send(1); return 0; }}",
            list(&|i| format!("int v{i}; ")), n - 1, list(&|i| format!("v{i} = {i}; ")))
    };
    compile(&program(256)).unwrap();
    assert!(error(&program(257)).contains("E_INIT_LIMIT"));
}

#[test]
fn short_actor_ref_requires_a_direct_spawn() {
    let direct = changed("val left =", "const ActorRef left =");
    compile(&direct).unwrap();
    let copy = direct.replace("val right = spawn Worker() with { init { seed = 40; step = step; } };",
        "const ActorRef right = left;");
    assert!(check_source(&copy).is_err());
    let wrong = changed("val left =", "const ActorRef<Unrelated> left =");
    assert!(check_source(&wrong).is_err());
}
