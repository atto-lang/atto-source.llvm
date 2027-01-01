//! Which functions and loop rounds may free the arrays they made.
//!
//! An invocation has a bounded table of array slots. A function returns the
//! slots it used when no array made during the call can still be reached
//! afterwards; a loop does the same after each round. The analysis only looks
//! for ways out: a result, a store into something older, or an operation it
//! does not follow. Anything unclear keeps the arrays until the caller returns.
use super::{Function, Guest, Instruction, Program};
use std::collections::{BTreeMap, BTreeSet};

#[derive(Clone, Default, PartialEq)]
struct Stores {
    /// Into something this analysis cannot name.
    anywhere: bool,
    /// Into the object or array passed as this parameter.
    parameters: BTreeSet<usize>,
}
#[derive(Default)]
pub(super) struct ArrayLifetimes {
    /// Every returned value is an object or array made during the call.
    fresh_result: Vec<bool>,
    stores: Vec<Stores>,
    /// Arrays made during the call are still there after it returns.
    leaves_arrays: Vec<bool>,
}
enum Node<'a> {
    Code(&'a Instruction),
    Value(&'a Guest),
}

fn walk_code<'a>(code: &'a [Instruction], visit: &mut dyn FnMut(Node<'a>)) {
    for instruction in code {
        visit(Node::Code(instruction));
        match instruction {
            Instruction::Let(_, value)
            | Instruction::Set(_, value)
            | Instruction::Eval(value)
            | Instruction::Panic(value)
            | Instruction::Throw(value)
            | Instruction::Return(Some(value)) => walk_value(value, visit),
            Instruction::SetField(_, _, _, receiver, value, _) => {
                walk_value(receiver, visit);
                walk_value(value, visit);
            }
            Instruction::For(init, condition, step, body, _) => {
                walk_code(init, visit);
                walk_value(condition, visit);
                walk_code(step, visit);
                walk_code(body, visit);
            }
            Instruction::ForEach(_, _, _, array, body) => {
                walk_value(array, visit);
                walk_code(body, visit);
            }
            Instruction::Loop(body, _) => walk_code(body, visit),
            Instruction::Try(body, _, catch) => {
                walk_code(body, visit);
                walk_code(catch, visit);
            }
            Instruction::If(condition, yes, no) => {
                walk_value(condition, visit);
                walk_code(yes, visit);
                walk_code(no, visit);
            }
            Instruction::Break
            | Instruction::Continue
            | Instruction::Cover(..)
            | Instruction::Return(None) => {}
        }
    }
}
fn walk_value<'a>(value: &'a Guest, visit: &mut dyn FnMut(Node<'a>)) {
    visit(Node::Value(value));
    match value {
        Guest::Int(_) | Guest::Text(_) | Guest::Local(_) | Guest::Viewed(_) | Guest::Process(_) => {
        }
        Guest::Unary(_, a)
        | Guest::Field(_, _, a)
        | Guest::TextField(_, _, a)
        | Guest::TextLength(a)
        | Guest::TextCodepoints(a)
        | Guest::TextFromCodepoints(_, a)
        | Guest::ArraySize(a)
        | Guest::ArrayView(a)
        | Guest::SumTest(_, _, a)
        | Guest::SumUnwrap(_, _, a)
        | Guest::InterfaceCast(a)
        | Guest::Print(_, _, _, a)
        | Guest::ToText(_, a)
        | Guest::ArrayPop(_, a) => walk_value(a, visit),
        Guest::Binary(_, a, b)
        | Guest::StartsWith(a, b)
        | Guest::TextContains(a, b)
        | Guest::TextSplit(a, b)
        | Guest::ProductIndex(_, _, a, b)
        | Guest::ArrayGet(a, b)
        | Guest::ArrayGetCopy(_, a, b)
        | Guest::ArrayAdd(a, b, _)
        | Guest::FlatArrayAdd(_, a, b)
        | Guest::SumUnwrapOr(_, a, b)
        | Guest::Row(a, b) => {
            walk_value(a, visit);
            walk_value(b, visit);
        }
        Guest::Choose(a, b, c)
        | Guest::Replace(a, b, c)
        | Guest::ArraySet(a, b, c, _)
        | Guest::FlatArraySet(_, a, b, c) => {
            walk_value(a, visit);
            walk_value(b, visit);
            walk_value(c, visit);
        }
        Guest::New(_, _, values)
        | Guest::Call(_, values)
        | Guest::CallOrdered(_, values, _)
        | Guest::ArrayNew(values)
        | Guest::Product(_, values) => {
            for value in values {
                walk_value(value, visit);
            }
        }
        Guest::Sum(_, _, payload) => {
            if let Some(payload) = payload {
                walk_value(payload, visit);
            }
        }
        Guest::InterfaceCall(_, receiver, values) => {
            walk_value(receiver, visit);
            for value in values {
                walk_value(value, visit);
            }
        }
        Guest::Block(code, value) => {
            walk_code(code, visit);
            walk_value(value, visit);
        }
        // Not followed: the visitor sees the operation and gives up there.
        Guest::StateGuard(..)
        | Guest::ActorInline(..)
        | Guest::Http(..)
        | Guest::Cli(..)
        | Guest::CliStaticSelect(..)
        | Guest::CliMixedSelect(..)
        | Guest::TaskSpawn(..)
        | Guest::TaskSpawnV2(..)
        | Guest::TaskSpawnV3(..)
        | Guest::ChannelNew(..)
        | Guest::SuspCall(..)
        | Guest::HeldAwait(..)
        | Guest::TrapAwait(..)
        | Guest::StreamSink(..)
        | Guest::PipeOpen(..)
        | Guest::HttpServe(..)
        | Guest::Await(..) => {}
    }
}
fn not_followed(value: &Guest) -> bool {
    matches!(
        value,
        Guest::StateGuard(..)
            | Guest::ActorInline(..)
            | Guest::Http(..)
            | Guest::Cli(..)
            | Guest::CliStaticSelect(..)
            | Guest::CliMixedSelect(..)
            | Guest::TaskSpawn(..)
            | Guest::TaskSpawnV2(..)
            | Guest::TaskSpawnV3(..)
            | Guest::ChannelNew(..)
            | Guest::SuspCall(..)
            | Guest::HeldAwait(..)
            | Guest::TrapAwait(..)
            | Guest::StreamSink(..)
            | Guest::PipeOpen(..)
            | Guest::HttpServe(..)
            | Guest::Await(..)
    )
}

/// The code whose arrays are in question: a whole function, or one loop round.
struct Region<'a> {
    program: &'a Program,
    lifetimes: &'a ArrayLifetimes,
    function: &'a Function,
    whole: bool,
    nodes: Vec<Node<'a>>,
    /// Locals that only ever hold objects or arrays made in this region.
    fresh: BTreeSet<usize>,
    /// Locals declared in this region.
    declared: BTreeSet<usize>,
}
impl<'a> Region<'a> {
    fn new(
        program: &'a Program,
        lifetimes: &'a ArrayLifetimes,
        function: &'a Function,
        round: Option<(&'a Guest, &'a [Instruction], &'a [Instruction])>,
    ) -> Self {
        let mut nodes = Vec::new();
        let mut keep = |node| nodes.push(node);
        if let Some((condition, step, body)) = round {
            walk_value(condition, &mut keep);
            walk_code(step, &mut keep);
            walk_code(body, &mut keep);
        } else {
            walk_code(&function.body, &mut keep);
        }
        let mut region = Self {
            program,
            lifetimes,
            function,
            whole: round.is_none(),
            nodes,
            fresh: BTreeSet::new(),
            declared: BTreeSet::new(),
        };
        // A local may be bound more than once; every binding must be fresh.
        let mut bindings = BTreeMap::new();
        for node in &region.nodes {
            match node {
                Node::Code(Instruction::Let(local, value)) => {
                    region.declared.insert(*local);
                    *bindings.entry(*local).or_insert(true) &= region.fresh_value(value);
                }
                Node::Code(Instruction::Set(local, value)) => {
                    *bindings.entry(*local).or_insert(true) &= region.fresh_value(value);
                }
                Node::Code(Instruction::ForEach(array, counter, element, _, _)) => {
                    region.declared.extend([*array, *counter, *element]);
                    bindings.insert(*array, false);
                    bindings.insert(*counter, false);
                    bindings.insert(*element, false);
                }
                Node::Code(Instruction::Try(_, failure, _)) => {
                    region.declared.insert(*failure);
                    bindings.insert(*failure, false);
                }
                _ => {}
            }
        }
        region.fresh = bindings
            .into_iter()
            .filter(|(local, fresh)| {
                *fresh && region.declared.contains(local) && *local >= function.parameters
            })
            .map(|(local, _)| local)
            .collect();
        region
    }
    fn fresh_value(&self, value: &Guest) -> bool {
        match value {
            Guest::New(..) | Guest::ArrayNew(_) | Guest::TextSplit(..) => true,
            Guest::Local(local) => self.fresh.contains(local),
            Guest::Call(function, _) | Guest::CallOrdered(function, _, _) => {
                self.lifetimes.fresh_result[*function]
            }
            _ => false,
        }
    }
    /// The value is no array and leads to none.
    fn array_free(&self, value: &Guest) -> bool {
        let types = &self.program.array_free;
        match value {
            Guest::Int(_)
            | Guest::Text(_)
            | Guest::Unary(..)
            | Guest::Binary(..)
            | Guest::TextField(..)
            | Guest::Replace(..)
            | Guest::TextLength(_)
            | Guest::TextCodepoints(_)
            | Guest::TextFromCodepoints(..)
            | Guest::StartsWith(..)
            | Guest::TextContains(..)
            | Guest::ArraySize(_)
            | Guest::SumTest(..)
            | Guest::Print(..)
            | Guest::ToText(..)
            | Guest::Process(_) => true,
            Guest::Local(local) => self
                .function
                .local_types
                .get(*local)
                .is_some_and(|ty| types.ty(*ty)),
            Guest::Call(function, _) | Guest::CallOrdered(function, _, _) => {
                types.ty(self.program.functions[*function].result)
            }
            Guest::New(class, ..) => types.class(*class),
            Guest::Field(class, field, _) => types.field(*class, *field),
            Guest::Choose(_, yes, no) => self.array_free(yes) && self.array_free(no),
            Guest::SumUnwrapOr(_, _, fallback) => self.array_free(fallback),
            Guest::Sum(_, _, payload) => payload
                .as_ref()
                .is_none_or(|payload| self.array_free(payload)),
            Guest::Block(_, value) => self.array_free(value),
            _ => false,
        }
    }
    fn store_into(&self, target: &Guest, stores: &mut Stores) {
        if self.fresh_value(target) {
            return;
        }
        match target {
            Guest::Local(local) if self.whole && *local < self.function.parameters => {
                stores.parameters.insert(*local);
            }
            _ => stores.anywhere = true,
        }
    }
    fn call(&self, function: usize, arguments: &[(usize, &Guest)], stores: &mut Stores) {
        let called = &self.lifetimes.stores[function];
        stores.anywhere |= called.anywhere;
        for (slot, argument) in arguments {
            if called.parameters.contains(slot) {
                self.store_into(argument, stores);
            }
        }
    }
    /// Where the region may put an array that something older can then reach.
    fn stores(&self) -> Stores {
        let mut stores = Stores::default();
        for node in &self.nodes {
            match node {
                Node::Code(Instruction::SetField(_, _, ty, target, value, _)) => {
                    if !self.program.array_free.ty(*ty) && !self.array_free(value) {
                        self.store_into(target, &mut stores);
                    }
                }
                Node::Code(Instruction::Set(local, value)) => {
                    let rebinds_parameter = self.whole && *local < self.function.parameters;
                    let outlives = !self.whole && !self.declared.contains(local);
                    if (rebinds_parameter || outlives) && !self.array_free(value) {
                        stores.anywhere = true;
                    }
                }
                Node::Code(_) => {}
                Node::Value(Guest::ArrayAdd(array, value, scalar)) => {
                    if !scalar && !self.array_free(value) {
                        self.store_into(array, &mut stores);
                    }
                }
                Node::Value(Guest::ArraySet(array, _, value, ty)) => {
                    if !self.program.array_free.ty(*ty) && !self.array_free(value) {
                        self.store_into(array, &mut stores);
                    }
                }
                Node::Value(Guest::Call(function, arguments)) => {
                    let arguments = arguments.iter().enumerate().collect::<Vec<_>>();
                    self.call(*function, &arguments, &mut stores);
                }
                Node::Value(Guest::CallOrdered(function, arguments, slots)) => {
                    let arguments = slots.iter().copied().zip(arguments).collect::<Vec<_>>();
                    self.call(*function, &arguments, &mut stores);
                }
                Node::Value(Guest::InterfaceCall(implementations, receiver, arguments)) => {
                    let arguments = std::iter::once(&**receiver)
                        .chain(arguments)
                        .enumerate()
                        .collect::<Vec<_>>();
                    for (_, function) in implementations.list() {
                        self.call(function, &arguments, &mut stores);
                    }
                }
                Node::Value(value) => stores.anywhere |= not_followed(value),
            }
        }
        stores
    }
    fn makes_arrays(&self) -> bool {
        self.nodes.iter().any(|node| match node {
            Node::Code(_) => false,
            Node::Value(Guest::ArrayNew(_) | Guest::TextSplit(..)) => true,
            Node::Value(Guest::Call(function, _) | Guest::CallOrdered(function, ..)) => {
                self.lifetimes.leaves_arrays[*function]
            }
            Node::Value(Guest::InterfaceCall(implementations, ..)) => implementations
                .list()
                .iter()
                .any(|(_, function)| self.lifetimes.leaves_arrays[*function]),
            Node::Value(value) => not_followed(value),
        })
    }
    fn returns_fresh(&self) -> bool {
        let mut returns = false;
        self.nodes.iter().all(|node| match node {
            Node::Code(Instruction::Return(value)) => {
                returns = true;
                value.as_ref().is_some_and(|value| self.fresh_value(value))
            }
            _ => true,
        }) && returns
    }
}

fn is_plain_call(function: &Function) -> bool {
    !function.suspends && !function.spawns_tasks && function.actor.is_none()
}
impl ArrayLifetimes {
    pub(super) fn new(program: &Program) -> Self {
        let functions = &program.functions;
        let count = functions.len();
        let mut lifetimes = Self {
            fresh_result: vec![false; count],
            stores: vec![Stores::default(); count],
            leaves_arrays: vec![false; count],
        };
        if !program.uses_arrays {
            return lifetimes;
        }
        // Each fact only ever changes in one direction, so every pass below ends.
        while lifetimes.pass(program, |region, lifetimes, index| {
            let known = !lifetimes.fresh_result[index] && region.returns_fresh();
            known.then_some(Change::FreshResult)
        }) {}
        while lifetimes.pass(program, |region, lifetimes, index| {
            let stores = region.stores();
            (stores != lifetimes.stores[index]).then_some(Change::Stores(stores))
        }) {}
        while lifetimes.pass(program, |region, lifetimes, index| {
            let leaves = !lifetimes.leaves_arrays[index]
                && region.makes_arrays()
                && !lifetimes.nothing_escapes(program, index);
            leaves.then_some(Change::LeavesArrays)
        }) {}
        lifetimes
    }
    fn pass(
        &mut self,
        program: &Program,
        examine: impl Fn(&Region<'_>, &Self, usize) -> Option<Change>,
    ) -> bool {
        let mut changed = false;
        for (index, function) in program.functions.iter().enumerate() {
            let change = examine(&Region::new(program, self, function, None), self, index);
            changed |= change.is_some();
            match change {
                Some(Change::FreshResult) => self.fresh_result[index] = true,
                Some(Change::Stores(stores)) => self.stores[index] = stores,
                Some(Change::LeavesArrays) => self.leaves_arrays[index] = true,
                None => {}
            }
        }
        changed
    }
    fn nothing_escapes(&self, program: &Program, index: usize) -> bool {
        let function = &program.functions[index];
        is_plain_call(function)
            && program.array_free.ty(function.result)
            && self.stores[index] == Stores::default()
    }
    /// The function makes arrays, and none can be reached after it returns.
    pub(super) fn call_frees(&self, program: &Program, index: usize) -> bool {
        program.uses_arrays
            && self.nothing_escapes(program, index)
            && Region::new(program, self, &program.functions[index], None).makes_arrays()
    }
    /// The loop makes arrays, and none can be reached after the round.
    pub(super) fn round_frees(
        &self,
        program: &Program,
        index: usize,
        condition: &Guest,
        step: &[Instruction],
        body: &[Instruction],
    ) -> bool {
        let function = &program.functions[index];
        if !program.uses_arrays || !is_plain_call(function) {
            return false;
        }
        let round = Region::new(program, self, function, Some((condition, step, body)));
        round.makes_arrays() && round.stores() == Stores::default()
    }
}
enum Change {
    FreshResult,
    Stores(Stores),
    LeavesArrays,
}
