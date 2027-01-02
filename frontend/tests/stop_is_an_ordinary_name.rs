//! `stop!` is the reserved operation. Bare `stop` is an ordinary name.
use atto_compiler::compile;

#[test]
fn stop_names_values_callables_and_members() {
    let source = r#"
define class Timer as
  pub final int ticks = 4;
  pub stop(): int { return self.ticks; }
end
fnc stop(int stop): int { return stop + 1; }
fnc last(int start): int {
  let stop = start;
  set stop <- stop + 1;
  return stop;
}
pub fnc main(): int {
  val timer = new Timer();
  return stop(last(1)) + timer.stop();
}
"#;
    let compiled = compile(source);
    assert!(compiled.is_ok(), "{:?}", compiled.err());
}

#[test]
fn stop_operation_requires_the_bang() {
    let body = |statement: &str| format!("pub fnc main(): int {{ val worker = 1; {statement} return worker; }}");
    let bang = compile(&body("stop! worker;")).unwrap_err();
    assert_eq!(bang.code, "E_UNSUPPORTED");
    assert!(bang.message.contains("'stop!'"), "{}", bang.message);
    let bare = compile(&body("stop worker;")).unwrap_err();
    assert_eq!(bare.code, "E_SYNTAX");
    assert!(bare.message.contains("'stop!'"), "{}", bare.message);
    assert_eq!(compile(&body("stop!worker;")).unwrap_err().code, "E_BANG_KEYWORD_WHITESPACE");
}
