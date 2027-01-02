//! Prove the obligations in `formal/CbcWholeTreeTransferV1.smt2` one tree node and
//! one charge dimension at a time.
//!
//! Each safety query replaces the full capacity conjunctions with their local
//! consequences. That only allows more states, so `unsat` also holds for the
//! original. Each defect witness keeps every original premise and assigns every
//! free constant. Nothing is left to solve, so this program evaluates it: when all
//! assertions are true, the defect is possible. Z3 4.8 hangs on these two queries.
use std::collections::HashMap;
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
        if text.contains("(declare-") {
            return Err("a witness must assign every free constant".into());
        }
        Ok(format!("{text}\n{}\n", self.clauses[clause]))
    }
}

enum Term {
    Atom(String),
    List(Vec<Term>),
}

#[derive(Clone, Copy, PartialEq, Debug)]
enum Value {
    Int(i64),
    Bool(bool),
}

struct Function<'a> {
    parameters: Vec<&'a str>,
    body: &'a Term,
}

fn read_terms(text: &str) -> Check<Vec<Term>> {
    let mut open: Vec<Vec<Term>> = vec![Vec::new()];
    for line in text.lines() {
        let code = line.split(';').next().unwrap_or("").replace('(', " ( ").replace(')', " ) ");
        for word in code.split_whitespace() {
            match word {
                "(" => open.push(Vec::new()),
                ")" => {
                    let list = open.pop().ok_or("unbalanced text")?;
                    open.last_mut().ok_or("unbalanced text")?.push(Term::List(list));
                }
                _ => open.last_mut().ok_or("unbalanced text")?.push(Term::Atom(word.to_string())),
            }
        }
    }
    match (open.pop(), open.is_empty()) {
        (Some(terms), true) => Ok(terms),
        _ => Err("unbalanced text".into()),
    }
}

fn atom(term: &Term) -> Check<&str> {
    match term {
        Term::Atom(name) => Ok(name),
        Term::List(_) => Err("expected a name".into()),
    }
}

fn integer(value: Value) -> Check<i64> {
    match value {
        Value::Int(number) => Ok(number),
        Value::Bool(_) => Err("expected an integer".into()),
    }
}

fn truth(value: Value) -> Check<bool> {
    match value {
        Value::Bool(answer) => Ok(answer),
        Value::Int(_) => Err("expected a Boolean".into()),
    }
}

fn evaluate(term: &Term, known: &HashMap<&str, Function>, locals: &HashMap<&str, Value>) -> Check<Value> {
    let (name, operands) = match term {
        Term::Atom(name) => (name.as_str(), &[][..]),
        Term::List(parts) => {
            let (head, rest) = parts.split_first().ok_or("empty expression")?;
            (atom(head)?, rest)
        }
    };
    if operands.is_empty() {
        if let Some(value) = locals.get(name) {
            return Ok(*value);
        }
        match name {
            "true" => return Ok(Value::Bool(true)),
            "false" => return Ok(Value::Bool(false)),
            _ => if let Ok(number) = name.parse() {
                return Ok(Value::Int(number));
            }
        }
    }
    if name == "ite" {
        let [condition, yes, no] = operands else { return Err("ite needs three operands".into()) };
        return evaluate(if truth(evaluate(condition, known, locals)?)? { yes } else { no }, known, locals);
    }
    let values = operands.iter().map(|operand| evaluate(operand, known, locals)).collect::<Check<Vec<_>>>()?;
    if let Some(function) = known.get(name) {
        if function.parameters.len() != values.len() {
            return Err(format!("wrong number of operands for {name}"));
        }
        let locals = function.parameters.iter().copied().zip(values).collect();
        return evaluate(function.body, known, &locals);
    }
    if values.is_empty() {
        return Err(format!("unknown name {name}"));
    }
    let integers = || values.iter().map(|value| integer(*value)).collect::<Check<Vec<_>>>();
    let truths = || values.iter().map(|value| truth(*value)).collect::<Check<Vec<_>>>();
    let chain = |holds: fn(i64, i64) -> bool| -> Check<Value> {
        Ok(Value::Bool(integers()?.windows(2).all(|pair| holds(pair[0], pair[1]))))
    };
    let overflow = || "integer overflow".to_string();
    match name {
        "and" => Ok(Value::Bool(truths()?.into_iter().all(|value| value))),
        "or" => Ok(Value::Bool(truths()?.into_iter().any(|value| value))),
        "not" if values.len() == 1 => Ok(Value::Bool(!truth(values[0])?)),
        "=" => Ok(Value::Bool(values.windows(2).all(|pair| pair[0] == pair[1]))),
        "distinct" if values.len() == 2 => Ok(Value::Bool(values[0] != values[1])),
        "<" => chain(|a, b| a < b),
        "<=" => chain(|a, b| a <= b),
        ">" => chain(|a, b| a > b),
        ">=" => chain(|a, b| a >= b),
        "+" => integers()?.into_iter().try_fold(0i64, |sum, number| sum.checked_add(number))
            .map(Value::Int).ok_or_else(overflow),
        "-" => {
            let numbers = integers()?;
            let result = match numbers.split_first() {
                Some((only, [])) => only.checked_neg(),
                Some((first, rest)) => rest.iter().try_fold(*first, |left, number| left.checked_sub(*number)),
                None => None,
            };
            result.map(Value::Int).ok_or_else(overflow)
        }
        _ => Err(format!("unsupported operation {name}")),
    }
}

/// Whether every assertion is true. `text` must define every name it uses.
fn holds(text: &str) -> Check<bool> {
    let commands = read_terms(text)?;
    let mut known = HashMap::new();
    let mut asserted = 0;
    let mut all = true;
    for command in &commands {
        let Term::List(parts) = command else { return Err("expected a command".into()) };
        match (atom(parts.first().ok_or("empty command")?)?, &parts[1..]) {
            ("set-logic", _) => {}
            ("define-fun", [name, Term::List(parameters), _, body]) => {
                let parameters = parameters.iter().map(|parameter| match parameter {
                    Term::List(pair) if pair.len() == 2 => atom(&pair[0]),
                    _ => Err("malformed parameter".into()),
                }).collect::<Check<Vec<_>>>()?;
                known.insert(atom(name)?, Function { parameters, body });
            }
            ("assert", [condition]) => {
                asserted += 1;
                all &= truth(evaluate(condition, &known, &HashMap::new())?)?;
            }
            (other, _) => return Err(format!("unsupported command {other}")),
        }
    }
    if asserted == 0 {
        return Err("nothing is asserted".into());
    }
    Ok(all)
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
        if !holds(&model.witness_query(clause, clause == SAFETY)?)? {
            return Err(format!("obligation {}: the example does not show the defect", clause + 1));
        }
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
    fn evaluates_the_two_examples() {
        let model = Model::parse(SOURCE).unwrap();
        assert_eq!(holds(&model.witness_query(SAFETY, true).unwrap()), Ok(true));
        assert_eq!(holds(&model.witness_query(SAFETY, false).unwrap()), Ok(false));
        assert_eq!(holds(&model.witness_query(SAFETY + 1, false).unwrap()), Ok(true));
        assert_eq!(holds(&model.witness_query(SAFETY + 1, true).unwrap()), Ok(false));
        // A safety obligation must not hold for the same values.
        for clause in 0..SAFETY {
            assert_eq!(holds(&model.witness_query(clause, false).unwrap()), Ok(false));
        }
    }

    #[test]
    fn evaluates_expressions_strictly() {
        assert_eq!(holds("(define-fun f ((a Int)) Int (- a 2)) (assert (= (f 5) (+ 1 2) (ite (< 1 2 3) 3 x)))"), Ok(true));
        assert_eq!(holds("(assert (and true (distinct 1 1)))"), Ok(false));
        for wrong in ["(assert missing)", "(assert (and 1 true))", "(assert (+ 1 2))", "(declare-const a Int)", "(assert true", ""] {
            assert!(holds(wrong).is_err(), "{wrong}");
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
