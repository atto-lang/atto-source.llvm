// Standalone trusted integer profile. Uses the repository frontend lexer.
// Admits bounded, observed graphs with distinct terminal sinks.
#[allow(dead_code)]
#[path = "../frontend/src/diag.rs"]
mod diag;
#[path = "../frontend/src/lexer.rs"]
mod lexer;
#[allow(dead_code)]
#[path = "../frontend/src/primitive_spelling.rs"]
mod primitive_spelling;
#[allow(dead_code)]
#[path = "../frontend/src/reactive_plan.rs"]
mod reactive_plan;
#[allow(dead_code)]
#[path = "../src/reactive_int.rs"]
mod reactive_int;
use std::io::Read;

fn main() {
    let mut s = String::new();
    if std::io::stdin()
        .take(262145)
        .read_to_string(&mut s)
        .is_err()
        || s.len() > 262144
    {
        std::process::exit(2)
    }
    match reactive_int::compile(&s) {
        Ok(ir) => print!("{ir}"),
        Err(e) => {
            eprintln!("E_REACTIVE_INT: {e}");
            std::process::exit(2)
        }
    }
}
