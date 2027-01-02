// Test driver for the public browser compiler API. Compile before publishing.
fn main() {
    let src = std::fs::read_to_string(std::env::args().nth(1).unwrap()).unwrap();
    match atto_compiler::compile(&src) {
        Ok(bytes) => std::fs::write(std::env::args().nth(2).unwrap(), bytes).unwrap(),
        Err(e) => {
            eprintln!("{e}");
            std::process::exit(2);
        }
    }
}
