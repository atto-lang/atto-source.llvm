//! Prove the obligations in `formal/CbcWholeTreeTransferV1.smt2` one tree node and
//! one charge dimension at a time.
//!
//! Each safety query replaces the full capacity conjunctions with their local
//! consequences. That only allows more states, so `unsat` also holds for the
//! original. Each defect witness keeps every original premise and assigns every
//! free constant, so `sat` shows that the defect is possible.
use std::io::Write;
use std::process::{Command, Stdio};

const NODES: usize = 6;
const DIMENSIONS: usize = 2;
const SAFETY: usize = 5;
const WITNESSES: usize = 2;
/// Seconds that Z3 may spend on one query.
const QUERY_LIMIT: u32 = 20;

type Check<T> = Result<T, String>;

struct Model {
    prefix: String,
    clauses: Vec<String>,
    /// The definition of `allFit`, a conjunction over every node and dimension.
    fits: String,
    /// The assertion that every node starts within its budget.
    initial: String,
}

fn replace_once(text: &str, old: &str, new: &str) -> Check<String> {
    match text.matches(old).count() {
        1 => Ok(text.replacen(old, new, 1)),
        found => Err(format!("expected one occurrence of {old:?}, found {found}")),
    }
}

/// The balanced expression that starts at the only occurrence of `head`.
fn expression(text: &str, head: &str) -> Check<String> {
    if text.matches(head).count() != 1 {
        return Err(format!("expected one occurrence of {head:?}"));
    }
    let rest = &text[text.find(head).unwrap()..];
    let mut depth = 0usize;
    for (at, letter) in rest.char_indices() {
        match letter {
            '(' => depth += 1,
            ')' => {
                depth = depth.checked_sub(1).ok_or("unbalanced expression")?;
                if depth == 0 {
                    return Ok(rest[..=at].to_string());
                }
            }
            _ => {}
        }
    }
    Err(format!("unterminated expression {head:?}"))
}

/// Text with the layout between expressions removed, so that only content is compared.
fn compact(text: &str) -> String {
    text.split_whitespace().collect::<Vec<_>>().join(" ").replace(") (", ")(").replace(" (and", "(and")
}

fn conjunction(name: &str) -> String {
    let parts: Vec<String> = points().iter().map(|(n, p)| format!("({name} {n} {p})")).collect();
    format!("(and {})", parts.join(""))
}

fn points() -> Vec<(usize, usize)> {
    (0..NODES).flat_map(|n| (0..DIMENSIONS).map(move |p| (n, p))).collect()
}

impl Model {
    fn parse(source: &str) -> Check<Model> {
        let start = source.find("; Universal by arbitrary n,p").ok_or("obligations not found")?;
        let (prefix, body) = source.split_at(start);
        if prefix.contains("(check-sat)") {
            return Err("unexpected query before the obligations".into());
        }
        let mut clauses = Vec::new();
        for part in body.split("(push)").skip(1) {
            let (clause, rest) = part.split_once("(check-sat)").ok_or("obligation without a query")?;
            if !rest.trim_start().starts_with("(pop)") || rest.contains("(check-sat)") {
                return Err("an obligation must be one query between push and pop".into());
            }
            clauses.push(clause.trim().to_string());
        }
        if clauses.len() != SAFETY + WITNESSES {
            return Err(format!("expected {} obligations, found {}", SAFETY + WITNESSES, clauses.len()));
        }
        if !prefix.contains("(<= 0 n 5) (<= 0 p 1)") {
            return Err("the range of n and p changed".into());
        }
        let fits = expression(prefix, "(define-fun allFit ")?;
        let initial = expression(prefix, "(assert (and (initial ")?;
        if compact(&fits) != format!("(define-fun allFit () Bool{})", conjunction("fits")) {
            return Err("allFit no longer covers every node and dimension exactly once".into());
        }
        if compact(&initial) != format!("(assert{})", conjunction("initial")) {
            return Err("the start condition no longer covers every node and dimension exactly once".into());
        }
        Ok(Model { prefix: prefix.to_string(), clauses, fits, initial })
    }

    fn safety_query(&self, clause: usize, n: usize, p: usize) -> Check<String> {
        let mut local = vec![(0, 0), (0, 1), (n, p)];
        local.sort_unstable();
        local.dedup();
        let starts: Vec<String> = local.iter().map(|(i, j)| format!("(assert (initial {i} {j}))")).collect();
        let text = replace_once(&self.prefix, "(declare-const n Int)", &format!("(define-fun n () Int {n})"))?;
        let text = replace_once(&text, "(declare-const p Int)", &format!("(define-fun p () Int {p})"))?;
        let text = replace_once(&text, &self.fits, "(declare-const allFit Bool)")?;
        let mut text = replace_once(&text, &self.initial, &starts.join("\n"))?;
        for (i, j) in &local {
            text.push_str(&format!("\n(assert (=> allFit (fits {i} {j})))"));
        }
        Ok(format!("{text}\n{}\n(check-sat)\n", self.clauses[clause]))
    }

    /// `low_budget` gives the intermediate node 4 no budget in dimension 0.
    fn witness_query(&self, clause: usize, low_budget: bool) -> Check<String> {
        let values = [
            ("active", "Bool", "true"), ("peerActive", "Bool", "false"), ("src", "Int", "3"),
            ("dst", "Int", "5"), ("peer", "Int", "0"), ("gen", "Int", "1"), ("token", "Int", "1"),
            ("q0", "Int", "1"), ("q1", "Int", "1"), ("r0", "Int", "0"), ("r1", "Int", "0"),
            ("n", "Int", "0"), ("p", "Int", "0"),
        ];
        let mut text = self.prefix.clone();
        for (name, kind, value) in values {
            text = replace_once(&text, &format!("(declare-const {name} {kind})"),
                &format!("(define-fun {name} () {kind} {value})"))?;
        }
        let budget = if low_budget { "(ite (and (= a 4) (= d 0)) 0 10)" } else { "10" };
        text = replace_once(&text, "(declare-fun cap (Int Int) Int)",
            &format!("(define-fun cap ((a Int) (d Int)) Int {budget})"))?;
        // No uninterpreted function is left. Z3 4.8 does not finish under QF_UFLIA.
        text = replace_once(&text, "(set-logic QF_UFLIA)", "(set-logic QF_LIA)")?;
        if text.contains("(declare-") {
            return Err("a witness must assign every free constant".into());
        }
        Ok(format!("{text}\n{}\n(check-sat)\n", self.clauses[clause]))
    }
}

fn solve(query: &str, expected: &str) -> Check<()> {
    let mut child = Command::new("z3")
        .args(["-in", "-smt2", &format!("-T:{QUERY_LIMIT}")])
        .stdin(Stdio::piped()).stdout(Stdio::piped()).stderr(Stdio::piped())
        .spawn().map_err(|error| format!("cannot start z3: {error}"))?;
    child.stdin.take().unwrap().write_all(query.as_bytes()).map_err(|error| error.to_string())?;
    let output = child.wait_with_output().map_err(|error| error.to_string())?;
    let answer = String::from_utf8_lossy(&output.stdout);
    if !output.status.success() || !output.stderr.is_empty() || answer.trim() != expected {
        return Err(format!("expected {expected}, got {:?} {}", answer.trim(),
            String::from_utf8_lossy(&output.stderr)));
    }
    Ok(())
}

fn prove(model: &Model) -> Check<()> {
    let mut proved = 0;
    for clause in 0..SAFETY {
        // The third obligation is about the root only, so it has no free node.
        let domain = if clause == 2 { vec![(0, 0)] } else { points() };
        for &(n, p) in &domain {
            solve(&model.safety_query(clause, n, p)?, "unsat")
                .map_err(|error| format!("obligation {} at node {n}, dimension {p}: {error}", clause + 1))?;
        }
        proved += domain.len();
        println!("obligation {}: {} UNSAT (relaxed premises)", clause + 1, domain.len());
    }
    for clause in SAFETY..SAFETY + WITNESSES {
        solve(&model.witness_query(clause, clause == SAFETY)?, "sat")
            .map_err(|error| format!("obligation {}: {error}", clause + 1))?;
        println!("obligation {}: SAT under full original premises", clause + 1);
    }
    println!("CBC_WHOLE_TREE_SPLIT_PASS unsat={proved} sat={WITNESSES}");
    Ok(())
}

fn main() {
    let path = std::env::args().nth(1).unwrap_or_else(|| "formal/CbcWholeTreeTransferV1.smt2".into());
    let result = std::fs::read_to_string(&path).map_err(|error| format!("{path}: {error}"))
        .and_then(|source| Model::parse(&source)).and_then(|model| prove(&model));
    if let Err(error) = result {
        eprintln!("CBC_WHOLE_TREE_SPLIT_FAIL {error}");
        std::process::exit(1);
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    const SOURCE: &str = include_str!("../formal/CbcWholeTreeTransferV1.smt2");

    fn refused(old: &str, new: &str) -> String {
        Model::parse(&replace_once(SOURCE, old, new).unwrap()).err().expect("the change must be refused")
    }

    #[test]
    fn reads_every_obligation() {
        let model = Model::parse(SOURCE).unwrap();
        assert_eq!(model.clauses.len(), 7);
        for clause in 0..SAFETY {
            for (n, p) in points() {
                model.safety_query(clause, n, p).unwrap();
            }
        }
    }

    #[test]
    fn refuses_a_missing_or_repeated_node() {
        assert!(refused("(fits 5 0) (fits 5 1)))", "(fits 5 0)))").contains("allFit"));
        assert!(refused("(fits 5 0) (fits 5 1)))", "(fits 5 0) (fits 5 0)))").contains("allFit"));
        assert!(refused("(initial 5 0) (initial 5 1)", "(initial 5 0)").contains("start condition"));
    }

    #[test]
    fn refuses_a_changed_range_or_obligation_count() {
        assert!(refused("(<= 0 n 5)", "(<= 0 n 4)").contains("range"));
        let end = SOURCE.rfind("(push)").unwrap();
        assert!(Model::parse(&SOURCE[..end]).is_err());
    }
}
