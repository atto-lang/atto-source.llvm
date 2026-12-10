// Shared exact-transcript replay for abstract SMT models and defect controls.
// No production compiler or runtime refinement is implied by these results.
use std::{env, fs, io::Write, process::{Command, Stdio}};

fn solve(model: &str, count: usize) -> Vec<String> {
    let mut child = Command::new("timeout")
        .args(["60s", "z3", "-in", "-smt2"])
        .stdin(Stdio::piped()).stdout(Stdio::piped()).stderr(Stdio::piped())
        .spawn().expect("start bounded solver");
    {
        let mut input = child.stdin.take().expect("solver stdin");
        input.write_all(model.as_bytes()).expect("write model");
    }
    let out = child.wait_with_output().expect("wait for solver");
    assert!(out.status.success(), "solver failed: {:?}", out.status);
    assert!(out.stderr.is_empty(), "unexpected solver stderr: {:?}", out.stderr);
    let raw = String::from_utf8(out.stdout).expect("solver UTF-8");
    let responses: Vec<String> = raw.lines().map(str::to_owned).collect();
    assert_eq!(responses.len(), count, "solver response count");
    assert!(responses.iter().all(|s| s == "sat" || s == "unsat"),
            "invalid solver response: {:?}", responses);
    responses
}
fn main() {
    let args: Vec<String> = env::args().skip(1).collect();
    assert!(args.len() >= 3 && (args.len() - 3) % 4 == 0,
            "usage: replay MODEL UNSAT SAT [NAME ANCHOR REPLACEMENT INDEX]...");
    let u: usize = args[1].parse().expect("UNSAT count");
    let s: usize = args[2].parse().expect("SAT count");
    assert!(u > 0 && s > 0 && args.len() > 3);
    let count = u.checked_add(s).expect("response count overflow");
    let expected: Vec<String> = (0..count)
        .map(|i| if i < u { "unsat" } else { "sat" }.to_owned()).collect();
    let model = fs::read_to_string(&args[0]).expect("read exact model");
    assert_eq!(solve(&model, count), expected, "baseline transcript mismatch");
    for row in args[3..].chunks_exact(4) {
        let name = &row[0];
        let anchor = row[1].as_str();
        let replacement = row[2].as_str();
        let index: usize = row[3].parse().expect("obligation index");
        assert!(index < u, "{name}: must target a baseline safety obligation");
        assert!(!anchor.is_empty() && anchor != replacement, "{name}: invalid mutation");
        assert_eq!(model.matches(anchor).count(), 1, "{name}: nonunique anchor");
        let changed = model.replacen(anchor, replacement, 1);
        let results = solve(&changed, count);
        assert_eq!(results[index], "sat", "{name}: defect not detected");
        println!("SMT_MUTANT_DETECTED {name}");
    }
    println!("SMT_REPLAY_PASS unsat={u} sat={s} mutants={}", (args.len()-3)/4);
}
