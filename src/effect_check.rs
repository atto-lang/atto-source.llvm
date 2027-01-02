//! Closed-world, typed-IR effect inference for the current native AOT subset.
//! This is an opt-in static admission gate, NOT hard-RT/WCET certification.
//! Any unmodeled typed instruction fails closed rather than being called pure.
use std::collections::{BTreeSet, VecDeque};
use atto_compiler::ast::BinOp;
use atto_compiler::check::{TExpr, TProgram, TStmt, TE};

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Profile { Pure, Deterministic, NoAlloc }

impl Profile {
    pub fn from_flag(flag: &str) -> Option<Self> {
        match flag {
            "pure" => Some(Self::Pure),
            "deterministic" => Some(Self::Deterministic),
            "no-alloc" => Some(Self::NoAlloc),
            _ => None,
        }
    }
}

#[derive(Clone, Debug)]
pub struct Summary {
    pub effects: BTreeSet<&'static str>,
    pub calls: BTreeSet<usize>,
}

#[derive(Default)]
struct Walker {
    effects: BTreeSet<&'static str>,
    calls: BTreeSet<usize>,
    nodes: usize,
}

impl Walker {
    fn tick(&mut self, depth: usize) -> Result<(), String> {
        if depth > 64 || self.nodes >= 100_000 {
            return Err("E_EFFECT_UNKNOWN: typed IR traversal budget exceeded".into());
        }
        self.nodes += 1;
        Ok(())
    }

    fn expr(&mut self, expr: &TE, depth: usize) -> Result<(), String> {
        self.tick(depth)?;
        match &expr.e {
            TExpr::I64(_) | TExpr::F64(_) | TExpr::Bool(_) |
            TExpr::Local(_) | TExpr::EnumVal(_) => {}
            // String constants are data-segment values, not a runtime allocation.
            TExpr::StrConst(_, _) => {}
            TExpr::Neg(arg) | TExpr::FNeg(arg) => {
                // The signed native integer negation lowers to an overflow trap.
                if matches!(&expr.e, TExpr::Neg(_)) {
                    self.effects.insert("panic");
                }
                self.expr(arg, depth + 1)?;
            }
            TExpr::Not(arg) | TExpr::IntToFloat(arg) => self.expr(arg, depth + 1)?,
            TExpr::Bin(op, lhs, rhs) => {
                if matches!(op, BinOp::Add | BinOp::Sub | BinOp::Mul | BinOp::DivTrunc) {
                    self.effects.insert("panic");
                }
                self.expr(lhs, depth + 1)?;
                self.expr(rhs, depth + 1)?;
            }
            TExpr::Ternary(test, yes, no) => {
                self.expr(test, depth + 1)?;
                self.expr(yes, depth + 1)?;
                self.expr(no, depth + 1)?;
            }
            TExpr::Call(target, args) => {
                self.calls.insert(*target as usize);
                for arg in args {
                    self.expr(arg, depth + 1)?;
                }
            }
            TExpr::Alloc(_) => { self.effects.insert("alloc"); }
            TExpr::Spawn(_, values) => {
                for (_, value) in values {
                    self.expr(value, depth + 1)?;
                }
                self.effects.extend(["alloc", "spawns"]);
            }
            TExpr::Send { target, value, .. } => {
                self.effects.insert("actor.send");
                self.expr(target, depth + 1)?;
                self.expr(value, depth + 1)?;
            }
            TExpr::GlobalGet(_) => { self.effects.insert("state.read"); }
            TExpr::Print { value, .. } => {
                self.effects.insert("io");
                self.expr(value, depth + 1)?;
            }
            TExpr::PrintStr { .. } => { self.effects.insert("io"); }
            TExpr::PrintStrVal { value, .. } => {
                self.effects.insert("io");
                self.expr(value, depth + 1)?;
            }
            TExpr::PrintObj { obj, .. } => {
                self.effects.insert("io");
                self.expr(obj, depth + 1)?;
            }
            // The native compiler cannot currently prove these object,
            // iterator, FFI, string helper or exceptional cleanup effects.
            _ => return Err(format!(
                "E_EFFECT_UNKNOWN: unclassified typed expression {:?}", expr.e
            )),
        }
        Ok(())
    }

    // An unreachable arm here is a safety rule that never runs.
    #[deny(unreachable_patterns)]
    fn statements(&mut self, statements: &[TStmt], depth: usize) -> Result<(), String> {
        self.tick(depth)?;
        for statement in statements {
            self.tick(depth)?;
            match statement {
                TStmt::Set(_, value) | TStmt::Expr(value) => self.expr(value, depth + 1)?,
                TStmt::Return(Some(value)) => self.expr(value, depth + 1)?,
                TStmt::Return(None) | TStmt::Break | TStmt::Continue |
                TStmt::Unreachable | TStmt::DebugSite { .. } => {}
                TStmt::Throw(value) => {
                    self.effects.insert("throw");
                    self.expr(value, depth + 1)?;
                }
                TStmt::GlobalSet(_, value) => {
                    self.effects.insert("state.write");
                    self.expr(value, depth + 1)?;
                }
                TStmt::FieldSet { obj, value, .. } => {
                    // Proven-local/escaped field provenance is not in this
                    // current typed IR. Do not silently model a safe write.
                    self.expr(obj, depth + 1)?;
                    self.expr(value, depth + 1)?;
                    return Err("E_EFFECT_UNKNOWN: field write provenance unverified".into());
                }
                TStmt::InitializeField(..) => return Err(
                    "E_EFFECT_UNKNOWN: field initialization provenance unverified".into()),
                TStmt::If(arms, otherwise) => {
                    for (cond, body) in arms {
                        self.expr(cond, depth + 1)?;
                        self.statements(body, depth + 1)?;
                    }
                    if let Some(body) = otherwise {
                        self.statements(body, depth + 1)?;
                    }
                }
                TStmt::Loop { cond, body, update } => {
                    self.effects.insert("unbounded_work");
                    if let Some(cond) = cond {
                        self.expr(cond, depth + 1)?;
                    }
                    self.statements(body, depth + 1)?;
                    self.statements(update, depth + 1)?;
                }
                TStmt::Block(body) => self.statements(body, depth + 1)?,
                TStmt::ForIn { .. } => return Err(
                    "E_EFFECT_UNKNOWN: iterator lifecycle and drop unverified".into()),
            }
        }
        Ok(())
    }
}

/// Infer effect rows from compiler-checked typed IR, not from source keywords.
/// The current slice is deliberately closed-world; imported and latent
/// generator/runtime/actor-lifecycle contracts require future verified models.
pub fn infer(program: &TProgram) -> Result<Vec<Summary>, String> {
    if !program.imports.is_empty() || !program.generators.is_empty()
        || !program.actors.is_empty() || program.heap || program.strings
        || program.guest_eh || !program.data.is_empty() {
        return Err("E_EFFECT_UNKNOWN: imported or asynchronous runtime closure".into());
    }
    if program.funcs.is_empty() || program.funcs.len() > 4096 {
        return Err("E_EFFECT_UNKNOWN: invalid function budget".into());
    }
    let mut rows = Vec::with_capacity(program.funcs.len());
    let mut edge_count = 0usize;
    for function in &program.funcs {
        let mut walker = Walker::default();
        walker.statements(&function.body, 0)?;
        if walker.calls.iter().any(|i| *i >= program.funcs.len()) {
            return Err("E_EFFECT_UNKNOWN: unresolved typed call target".into());
        }
        edge_count = edge_count.saturating_add(walker.calls.len());
        if edge_count > 65_536 {
            return Err("E_EFFECT_UNKNOWN: call graph budget exceeded".into());
        }
        rows.push(Summary { effects: walker.effects, calls: walker.calls });
    }
    // Iterate over the finite union lattice. Handles mutual recursion without
    // certifying recursive termination or bounded stack consumption.
    let mut closure: Vec<BTreeSet<&'static str>> =
        rows.iter().map(|r| r.effects.clone()).collect();
    let mut parents = vec![Vec::<usize>::new(); rows.len()];
    for (caller, row) in rows.iter().enumerate() {
        for callee in &row.calls { parents[*callee].push(caller); }
    }
    let mut queue: VecDeque<usize> = (0..rows.len()).collect();
    let mut queued = vec![true; rows.len()];
    while let Some(caller) = queue.pop_front() {
        queued[caller] = false;
        let mut merged = rows[caller].effects.clone();
        for child in &rows[caller].calls {
            merged.extend(closure[*child].iter().copied());
        }
        if merged != closure[caller] {
            closure[caller] = merged;
            for parent in &parents[caller] {
                if !queued[*parent] {
                    queue.push_back(*parent);
                    queued[*parent] = true;
                }
            }
        }
    }
    for (row, effects) in rows.iter_mut().zip(closure) {
        row.effects = effects;
    }
    Ok(rows)
}

/// Explicit profile admission only; default native compilation is unchanged.
/// A positive result cannot be used as a hard-RT or sandbox certificate.
pub fn admit(program: &TProgram, profile: Profile) -> Result<(), String> {
    let rows = infer(program)?;
    let entry = program.main as usize;
    if entry >= rows.len() {
        return Err("E_EFFECT_UNKNOWN: missing typed main entry".into());
    }
    let row = &rows[entry].effects;
    if profile == Profile::NoAlloc && row.contains("alloc") {
        return Err("E_HARD_RT_ALLOCATION: transitive runtime allocation".into());
    }
    if profile == Profile::Pure && row.iter().any(|x| matches!(*x,
        "io" | "state.read" | "state.write" | "actor.send" | "spawns" | "nondet" | "ffi")) {
        return Err("E_PURITY_EFFECT: transitive external observation or mutation".into());
    }
    if profile == Profile::Deterministic && row.iter().any(|x| matches!(*x,
        "io" | "state.read" | "state.write" | "actor.send" | "spawns" | "nondet" | "ffi")) {
        return Err("E_NONDETERMINISTIC: ambient or externally mutable effect".into());
    }
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;
    use atto_compiler::ast::Type;
    use atto_compiler::check::{TFunc, TProgram};

    fn e(expr: TExpr) -> TE { TE { e: expr, ty: Type::Int } }
    fn program(bodies: Vec<Vec<TStmt>>) -> TProgram {
        TProgram {
            funcs: bodies.into_iter().enumerate().map(|(i, body)| TFunc {
                name: format!("f{i}"), params: vec![], ret: Type::Int,
                locals: vec![], body
            }).collect(),
            generators: vec![], main: 0, imports: vec![],
            data: vec![], heap: false, globals: vec![],
            actors: vec![], strings: false, guest_eh: false
        }
    }

    #[test]
    fn field_initialization_remains_outside_verified_effect_profile() {
        let p = program(vec![vec![TStmt::InitializeField(0, e(TExpr::I64(42)), 0)]]);
        assert_eq!(
            infer(&p).unwrap_err(),
            "E_EFFECT_UNKNOWN: field initialization provenance unverified"
        );
    }

    // A test-only rank adapter over the actual infer() output. No change to
    // existing effect admission: a no-alloc row alone does not prove stack depth.
    fn reference_call_ranks(rows: &[Summary]) -> Vec<usize> {
        let n = rows.len();
        let mut pending: Vec<usize> = rows.iter().map(|row| row.calls.len()).collect();
        let mut parents = vec![Vec::<usize>::new(); n];
        let mut ranks = vec![0usize; n];
        let mut longest = vec![0usize; n];
        let mut queue = VecDeque::new();
        for (i, row) in rows.iter().enumerate() {
            for &callee in &row.calls {
                assert!(callee < n);
                parents[callee].push(i);
            }
            if pending[i] == 0 && row.effects.is_empty() {
                ranks[i] = 1;
                queue.push_back(i);
            }
        }
        while let Some(child) = queue.pop_front() {
            for &parent in &parents[child] {
                pending[parent] -= 1;
                longest[parent] = longest[parent].max(ranks[child]);
                if pending[parent] == 0 && rows[parent].effects.is_empty() {
                    ranks[parent] = longest[parent] + 1;
                    queue.push_back(parent);
                }
            }
        }
        ranks
    }

    #[test]
    fn typed_call_graph_rank_refines_independent_three_node_oracle() {
        // This deliberately restricted test uses only allocation-free scalar
        // bodies and synthetic allocation effects. Empty inferred effect rows
        // are not a production resource certificate.
        fn oracle(edges: u16, safe: u8, i: usize, path: u8) -> usize {
            if safe & (1 << i) == 0 || path & (1 << i) != 0 {
                return 0;
            }
            let mut longest = 0;
            for j in 0..3 {
                if edges & (1 << (i * 3 + j)) != 0 {
                    let child = oracle(edges, safe, j, path | (1 << i));
                    if child == 0 {
                        return 0;
                    }
                    longest = longest.max(child);
                }
            }
            longest + 1
        }

        let (mut checks, mut certified) = (0usize, 0usize);
        for edges in 0u16..512 {
            for safe in 0u8..8 {
                let bodies = (0..3).map(|i| {
                    let mut body = Vec::new();
                    if safe & (1 << i) == 0 {
                        body.push(TStmt::Expr(e(TExpr::Alloc(8))));
                    }
                    for j in 0..3 {
                        if edges & (1 << (i * 3 + j)) != 0 {
                            body.push(TStmt::Expr(e(TExpr::Call(j as u32, vec![]))));
                        }
                    }
                    body.push(TStmt::Return(Some(e(TExpr::I64(42)))));
                    body
                }).collect();
                let rows = infer(&program(bodies)).expect("closed synthetic typed IR");
                let ranks = reference_call_ranks(&rows);
                for i in 0..3 {
                    let want = oracle(edges, safe, i, 0);
                    assert_eq!(ranks[i], want, "edges={edges} safe={safe} root={i}");
                    checks += 1;
                    if want > 0 {
                        certified += 1;
                    }
                }
            }
        }
        assert_eq!((checks, certified), (12_288, 879));
        println!("TYPED_CALL_RANK_REFINEMENT checks={checks} certified={certified}");
    }

    #[test]
    fn typed_call_rank_at_maximum_function_budget() {
        let p = program((0..4096).map(|i| {
            if i < 4094 {
                vec![TStmt::Return(Some(e(TExpr::Call(i + 1, vec![]))))]
            } else if i == 4094 {
                vec![TStmt::Return(Some(e(TExpr::I64(42))))]
            } else {
                vec![TStmt::Return(Some(e(TExpr::Call(4095, vec![]))))]
            }
        }).collect());
        let rows = infer(&p).expect("closed maximum-sized typed graph");
        let ranks = reference_call_ranks(&rows);
        for i in 0..4095 {
            assert_eq!(ranks[i], 4095 - i);
        }
        // The disconnected cycle is not a bounded call graph; it must not
        // contaminate a separate acyclic component.
        assert_eq!(ranks[4095], 0);
    }

    #[test]
    fn effect_closure_matches_independent_reachability() {
        // Deliberately include cycles: effect closure is not termination
        // or stack-boundedness certification. Compare actual typed IR inference
        // with a separate reachable-node oracle, not another union worklist.
        let mut graphs = 0usize;
        let mut checks = 0usize;
        for edges in 0u16..512 {
            let mut reach = [0u8; 3];
            for root in 0..3 {
                let mut todo = vec![root];
                while let Some(node) = todo.pop() {
                    if reach[root] & (1 << node) != 0 { continue; }
                    reach[root] |= 1 << node;
                    for child in 0..3 {
                        if edges & (1 << (node * 3 + child)) != 0 { todo.push(child); }
                    }
                }
            }
            for mask in 0u16..512 {
                let bodies = (0..3).map(|node| {
                    let mut body = Vec::new();
                    if mask & (1 << node) != 0 {
                        body.push(TStmt::Expr(e(TExpr::Alloc(8))));
                    }
                    if mask & (1 << (node + 3)) != 0 {
                        body.push(TStmt::Expr(e(TExpr::Print {
                            value: Box::new(e(TExpr::I64(1))), newline: true
                        })));
                    }
                    if mask & (1 << (node + 6)) != 0 {
                        body.push(TStmt::Expr(e(TExpr::Bin(
                            BinOp::Add, Box::new(e(TExpr::I64(1))), Box::new(e(TExpr::I64(2)))
                        ))));
                    }
                    for child in 0..3 {
                        if edges & (1 << (node * 3 + child)) != 0 {
                            body.push(TStmt::Expr(e(TExpr::Call(child as u32, vec![]))));
                        }
                    }
                    body.push(TStmt::Return(Some(e(TExpr::I64(42)))));
                    body
                }).collect();
                let rows = infer(&program(bodies)).expect("closed graph");
                for root in 0..3 {
                    let expected: BTreeSet<_> = ["alloc", "io", "panic"].into_iter()
                        .enumerate().filter_map(|(i, effect)|
                            ((u16::from(reach[root]) & ((mask >> (3 * i)) & 7)) != 0)
                                .then_some(effect)).collect();
                    assert_eq!(rows[root].effects, expected, "edges={edges} mask={mask} root={root}");
                    checks += 1;
                }
                graphs += 1;
            }
        }
        assert_eq!((graphs, checks), (262144, 786432));
        println!("EFFECT_CLOSURE_REFINEMENT graphs={graphs} root_checks={checks}");
    }

    #[test]
    fn effect_closure_at_function_budget_and_disconnected_entry() {
        // Reverse propagation must traverse the entire maximum-sized chain.
        // An unrelated entry must not inherit effects from disconnected nodes.
        let mut p = program((0..4096).map(|i| {
            if i < 4094 {
                vec![TStmt::Return(Some(e(TExpr::Call(i + 1, vec![]))))]
            } else if i == 4094 {
                vec![TStmt::Expr(e(TExpr::Alloc(8))),
                     TStmt::Return(Some(e(TExpr::I64(42))))]
            } else {
                vec![TStmt::Return(Some(e(TExpr::I64(42))))]
            }
        }).collect());
        let rows = infer(&p).expect("maximum function budget admitted");
        assert_eq!(rows.len(), 4096);
        for (i, row) in rows.iter().enumerate() {
            assert_eq!(row.effects.contains("alloc"), i < 4095);
            let expected: BTreeSet<usize> = if i < 4094 {
                [i + 1].into_iter().collect()
            } else { BTreeSet::new() };
            assert_eq!(row.calls, expected);
        }
        assert!(admit(&p, Profile::NoAlloc).unwrap_err().contains("E_HARD_RT_ALLOCATION"));
        p.main = 4095;
        assert!(admit(&p, Profile::NoAlloc).is_ok());
        p.main = 4096;
        assert_eq!(admit(&p, Profile::NoAlloc).unwrap_err(),
                   "E_EFFECT_UNKNOWN: missing typed main entry");
        p.main = 0;
        p.funcs.push(p.funcs[4095].clone());
        assert_eq!(infer(&p).unwrap_err(), "E_EFFECT_UNKNOWN: invalid function budget");
    }

    #[test]
    fn effect_closure_at_distinct_edge_budget() {
        // 256 × 256 distinct directed edges, including self edges.
        let mut p = program((0..256).map(|_| {
            (0..256).map(|target| TStmt::Expr(e(TExpr::Call(target, vec![]))))
                .chain(std::iter::once(TStmt::Return(Some(e(TExpr::I64(42))))))
                .collect()
        }).chain(std::iter::once(vec![TStmt::Return(Some(e(TExpr::I64(42))))])).collect());
        let rows = infer(&p).expect("maximum distinct edge budget admitted");
        assert_eq!(rows.iter().map(|row| row.calls.len()).sum::<usize>(), 65_536);
        // Repeated calls to an existing target don't create new graph edges.
        p.funcs[0].body.insert(0, TStmt::Expr(e(TExpr::Call(0, vec![]))));
        assert!(infer(&p).is_ok());
        // A new distinct edge must fail closed, even if the target is pure.
        p.funcs[0].body.insert(0, TStmt::Expr(e(TExpr::Call(256, vec![]))));
        assert_eq!(infer(&p).unwrap_err(), "E_EFFECT_UNKNOWN: call graph budget exceeded");
    }

    #[test]
    fn closed_scalar_is_pure_and_no_alloc() {
        let p = program(vec![vec![TStmt::Return(Some(e(TExpr::I64(42))))]]);
        for mode in [Profile::Pure, Profile::Deterministic, Profile::NoAlloc] {
            assert!(admit(&p, mode).is_ok());
        }
    }

    #[test]
    fn indirect_alloc_propagates_through_call_graph() {
        let p = program(vec![
            vec![TStmt::Return(Some(e(TExpr::Call(1, vec![]))))],
            vec![TStmt::Expr(e(TExpr::Alloc(8))), TStmt::Return(Some(e(TExpr::I64(42))))],
        ]);
        assert!(infer(&p).unwrap()[0].effects.contains("alloc"));
        assert!(admit(&p, Profile::NoAlloc).unwrap_err().contains("E_HARD_RT_ALLOCATION"));
        assert!(admit(&p, Profile::Pure).is_ok()); // private allocation is compatible with purity
    }

    #[test]
    fn protected_state_and_output_are_not_pure_or_deterministic() {
        let state = program(vec![vec![TStmt::Return(Some(e(TExpr::GlobalGet(0))))]]);
        let out = program(vec![vec![TStmt::Expr(e(TExpr::Print {
            value: Box::new(e(TExpr::I64(1))), newline: true
        })), TStmt::Return(Some(e(TExpr::I64(42))))]]);
        assert!(admit(&state, Profile::Pure).unwrap_err().contains("E_PURITY_EFFECT"));
        assert!(admit(&out, Profile::Deterministic).unwrap_err().contains("E_NONDETERMINISTIC"));
    }

    #[test]
    fn incomplete_typed_calls_never_become_effect_free() {
        let p = program(vec![vec![TStmt::Return(Some(e(TExpr::Call(99, vec![]))))]]);
        assert!(admit(&p, Profile::Pure).unwrap_err().contains("E_EFFECT_UNKNOWN"));
    }

    #[test]
    fn recursion_fixed_point_is_not_a_termination_proof() {
        let p = program(vec![
            vec![TStmt::Return(Some(e(TExpr::Call(1, vec![]))))],
            vec![TStmt::Expr(e(TExpr::Alloc(1))),
                 TStmt::Return(Some(e(TExpr::Call(0, vec![]))))],
        ]);
        assert!(infer(&p).unwrap()[0].effects.contains("alloc"));
        assert!(admit(&p, Profile::NoAlloc).is_err());
    }

    #[test]
    fn checked_division_is_not_reported_as_effect_free() {
        // The native emitter currently rejects division; if a backend
        // supports it later, its exceptional path must already be explicit.
        let lhs = e(TExpr::I64(42));
        let rhs = e(TExpr::I64(0));
        let p = program(vec![vec![TStmt::Return(Some(e(TExpr::Bin(
            BinOp::DivTrunc, Box::new(lhs), Box::new(rhs)
        ))))]]);
        let rows = infer(&p).expect("the checked typed graph is closed");
        assert!(rows[0].effects.contains("panic"));
    }

    #[test]
    fn unverified_runtime_lifecycle_fails_closed() {
        let mut p = program(vec![vec![TStmt::Return(Some(e(TExpr::I64(1))))]]);
        p.heap = true; // hidden constructors/allocator initialization unmodeled
        assert!(admit(&p, Profile::NoAlloc).unwrap_err().contains("E_EFFECT_UNKNOWN"));
        p.heap = false;
        p.guest_eh = true; // hidden throw/unwind/drop closure unmodeled
        assert!(admit(&p, Profile::Pure).unwrap_err().contains("E_EFFECT_UNKNOWN"));
    }
}
