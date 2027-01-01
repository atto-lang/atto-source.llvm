//! Loads each column handle of an `InvertedArray` once.
//!
//! A store never changes its column arrays, so a handle read from a store
//! local stays valid for as long as that local does. This pass reads the
//! handle where the store is bound and passes the handles a callee needs as
//! extra arguments, so a method called for each row loads none. It runs on
//! checked code and changes no result. A function with an operation outside
//! the inventory of `operands` keeps its code and its signature. The hooks of a
//! general actor take part as callers; a handle may stay live across a wait.
//!
//! An operation on one element of a scalar column needs no handle but a view:
//! the address where the runtime keeps the elements and the length. It is as
//! stable as the handle, so it is loaded and passed in the same way. The same
//! goes for an ordinary array of scalars in a local that is never assigned.
use super::*;
use std::collections::{BTreeMap, BTreeSet};

/// The field of an ordinary array, which is a store with one unnamed column.
const WHOLE: usize = 0;
/// A store local and a field, which are one column, and what is read of it.
type Column = (usize, usize, Kind);
#[derive(Clone, Copy, PartialEq, Eq, PartialOrd, Ord)]
enum Kind {
    Handle,
    View,
}
/// All columns of one store local.
fn of_store(local: usize) -> std::ops::Range<Column> {
    (local, 0, Kind::Handle)..(local + 1, 0, Kind::Handle)
}
/// The row class when `class` is a store. What a function value captures also has
/// a class number, which is beyond the declared ones.
fn rows(declarations: &Declarations, class: usize) -> Option<usize> {
    declarations.classes.get(class)?.rows
}
/// Elements that hold no reference.
fn scalar(ty: Ty) -> bool {
    matches!(ty, Ty::Int | Ty::Bool | Ty::Enum(_))
}
/// The type of a store, or of an array that is read through a view.
fn store_type(declarations: &Declarations, ty: Ty) -> Option<Ty> {
    match ty {
        Ty::Class(class) => rows(declarations, class).map(|_| ty),
        Ty::Array(element) => scalar(declarations.array_element(element)).then_some(ty),
        _ => None,
    }
}
/// The store local and field when `array` is a column of scalars. `types` are
/// those of the locals.
fn scalar_column(
    declarations: &Declarations,
    types: impl Fn(usize) -> Ty,
    array: &Value,
) -> Option<(usize, usize)> {
    match array {
        Value::Local(local) => {
            store_type(declarations, types(*local))?;
            Some((*local, WHOLE))
        }
        Value::Field(class, field, store) => {
            let row = rows(declarations, *class)?;
            match **store {
                Value::Local(local) if scalar(declarations.classes[row].fields[*field].ty) => {
                    Some((local, *field))
                }
                _ => None,
            }
        }
        _ => None,
    }
}
/// The array operand of an operation that a view can serve.
fn viewable(value: &mut Value) -> Option<&mut Value> {
    match value {
        Value::ArrayGet(array, _)
        | Value::ArrayGetCopy(_, array, _)
        | Value::ArraySet(array, _, _, _)
        | Value::ArraySize(array) => Some(array),
        _ => None,
    }
}

/// The direct operands of `value`, or `None` outside the inventory.
/// What `nested` returns for the value is code, which the callers visit first.
fn operands(value: &mut Value) -> Option<Vec<&mut Value>> {
    Some(match value {
        Value::Int(_) | Value::Text(_) | Value::Local(_) | Value::Viewed(_) | Value::Process(_) => {
            vec![]
        }
        Value::Unary(_, a)
        | Value::Field(_, _, a)
        | Value::TextField(_, _, a)
        | Value::TextLength(a)
        | Value::TextCodepoints(a)
        | Value::TextFromCodepoints(_, a)
        | Value::ArraySize(a)
        | Value::ArrayView(a)
        | Value::ArrayPop(_, a)
        | Value::SumTest(_, _, a)
        | Value::SumUnwrap(_, _, a)
        | Value::InterfaceCast(a)
        | Value::Print(_, _, _, a)
        | Value::ToText(_, a)
        | Value::Await(_, a)
        | Value::TrapAwait(_, a)
        | Value::StateGuard(_, a)
        | Value::ActorInline(_, a)
        | Value::Block(_, a) => vec![a],
        Value::Binary(_, a, b)
        | Value::StartsWith(a, b)
        | Value::ProductIndex(_, _, a, b)
        | Value::ArrayGet(a, b)
        | Value::ArrayGetCopy(_, a, b)
        | Value::ArrayAdd(a, b, _)
        | Value::FlatArrayAdd(_, a, b)
        | Value::SumUnwrapOr(_, a, b) => vec![a, b],
        Value::Choose(a, b, c)
        | Value::Replace(a, b, c)
        | Value::ArraySet(a, b, c, _)
        | Value::FlatArraySet(_, a, b, c) => vec![a, b, c],
        Value::New(_, _, all)
        | Value::ArrayNew(all)
        | Value::Product(_, all)
        | Value::Cli(_, all)
        | Value::SuspCall(_, all)
        | Value::Call(_, all)
        | Value::CallOrdered(_, all, _) => all.iter_mut().collect(),
        Value::InterfaceCall(_, receiver, all) => {
            let mut values = vec![receiver.as_mut()];
            values.extend(all);
            values
        }
        Value::Sum(_, _, payload) => payload.iter_mut().map(|a| a.as_mut()).collect(),
        _ => return None,
    })
}
/// The code that runs before the result of `value` is evaluated.
fn nested(value: &mut Value) -> Option<&mut Vec<Instruction>> {
    match value {
        Value::Block(code, _) | Value::StateGuard(code, _) | Value::ActorInline(code, _) => {
            Some(code)
        }
        _ => None,
    }
}
/// The local a call argument ends in, when it is a place.
fn place(argument: &Value) -> Option<usize> {
    match argument {
        Value::Local(local) => Some(*local),
        Value::Block(_, result) => place(result),
        _ => None,
    }
}
/// Position in `args` of the value for parameter `slot`.
fn argument(slots: Option<&[usize]>, slot: usize) -> usize {
    slots.map_or(slot, |slots| {
        slots
            .iter()
            .position(|known| *known == slot)
            .expect("complete call")
    })
}

/// What one function does with stores.
#[derive(Default)]
struct Uses {
    columns: BTreeSet<Column>,
    /// Callee, its parameter, and the caller's local passed there.
    passed: BTreeSet<(usize, usize, usize)>,
    /// A local and the local it was bound to: two names for one value.
    names: BTreeSet<(usize, usize)>,
    bound: HashMap<usize, usize>,
}
struct Collector<'a> {
    declarations: &'a Declarations,
    local_types: &'a [Ty],
    uses: Uses,
}
impl Collector<'_> {
    fn code(&mut self, code: &mut [Instruction]) -> Option<()> {
        for instruction in code {
            match instruction {
                Instruction::Let(local, value) => {
                    *self.uses.bound.entry(*local).or_default() += 1;
                    self.value(value)?;
                    let named = place(value).map(|other| (*local, other));
                    self.uses.names.extend(named);
                }
                Instruction::Set(local, value) => {
                    // A store is never assigned; count it so it is left alone.
                    *self.uses.bound.entry(*local).or_default() += 2;
                    self.value(value)?;
                }
                Instruction::SetField(_, _, _, receiver, value, _) => {
                    self.value(receiver)?;
                    self.value(value)?;
                }
                Instruction::For(init, condition, step, body, _) => {
                    self.code(init)?;
                    self.value(condition)?;
                    self.code(step)?;
                    self.code(body)?;
                }
                Instruction::ForEach(array, counter, element, value, body) => {
                    self.value(value)?;
                    if scalar(self.local_types[*element]) {
                        for local in [*array, *counter, *element] {
                            *self.uses.bound.entry(local).or_default() += 1;
                        }
                        self.uses.columns.insert((*array, WHOLE, Kind::View));
                        let named = place(value).map(|other| (*array, other));
                        self.uses.names.extend(named);
                    }
                    self.code(body)?;
                }
                Instruction::Loop(body, _) => self.code(body)?,
                Instruction::Break
                | Instruction::Continue
                | Instruction::Cover(_)
                | Instruction::Return(None) => {}
                Instruction::Panic(value)
                | Instruction::Throw(value)
                | Instruction::Eval(value)
                | Instruction::Return(Some(value)) => self.value(value)?,
                Instruction::Try(body, _, catch) => {
                    self.code(body)?;
                    self.code(catch)?;
                }
                Instruction::If(condition, yes, no) => {
                    self.value(condition)?;
                    self.code(yes)?;
                    self.code(no)?;
                }
            }
        }
        Some(())
    }
    fn value(&mut self, value: &mut Value) -> Option<()> {
        if let Some(code) = nested(value) {
            self.code(code)?;
        }
        let viewed = viewable(value)
            .and_then(|array| scalar_column(self.declarations, |at| self.local_types[at], array))
            .map(|(local, field)| self.uses.columns.insert((local, field, Kind::View)))
            .is_some();
        for operand in operands(value)?.into_iter().skip(usize::from(viewed)) {
            self.value(operand)?;
        }
        match value {
            Value::Field(class, field, store) if rows(self.declarations, *class).is_some() => {
                if let Value::Local(local) = store.as_ref() {
                    self.uses.columns.insert((*local, *field, Kind::Handle));
                }
            }
            Value::Call(callee, args) => {
                for (slot, arg) in args.iter().enumerate() {
                    self.uses
                        .passed
                        .extend(place(arg).map(|local| (*callee, slot, local)));
                }
            }
            Value::CallOrdered(callee, args, slots) => {
                for (arg, slot) in args.iter().zip(slots) {
                    self.uses
                        .passed
                        .extend(place(arg).map(|local| (*callee, *slot, local)));
                }
            }
            _ => {}
        }
        Some(())
    }
}

struct Rewriter<'a> {
    declarations: &'a Declarations,
    /// Extra parameters of each function, in order.
    extra: &'a [Vec<Column>],
    /// The store type of each parameter of each function.
    stores: &'a [Vec<Option<Ty>>],
    parameters: usize,
    shift: usize,
    /// Handle and view locals, keyed by the shifted store local.
    handles: BTreeMap<Column, usize>,
    /// Shifted store locals whose handles are loaded where they are bound.
    local_types: Vec<Ty>,
}
impl Rewriter<'_> {
    fn moved(&self, local: usize) -> usize {
        if local < self.parameters {
            local
        } else {
            local + self.shift
        }
    }
    fn fresh(&mut self, ty: Ty) -> usize {
        self.local_types.push(ty);
        self.local_types.len() - 1
    }
    fn column(&self, field: usize, store: usize, kind: Kind) -> Value {
        if let Some(local) = self.handles.get(&(store, field, kind)) {
            return Value::Local(*local);
        }
        match kind {
            Kind::Handle => self.handle(field, store),
            Kind::View => Value::ArrayView(Box::new(self.column(field, store, Kind::Handle))),
        }
    }
    /// The array handle as the store itself holds it.
    fn handle(&self, field: usize, store: usize) -> Value {
        let place = Value::Local(store);
        match self.local_types[store] {
            Ty::Class(class) => Value::Field(class, field, Box::new(place)),
            _ => place,
        }
    }
    /// Loads the handles of the store just bound to `store`. When that is
    /// another name for the store in `source`, its handles are already loaded.
    fn load(&self, store: usize, source: Option<usize>, code: &mut Vec<Instruction>) {
        for ((_, field, kind), local) in self.handles.range(of_store(store)) {
            let read = match (source, kind) {
                (Some(source), _) => self.column(*field, source, *kind),
                (None, Kind::Handle) => self.handle(*field, store),
                // The handle of this column comes first, if it is used too.
                (None, Kind::View) => {
                    Value::ArrayView(Box::new(self.column(*field, store, Kind::Handle)))
                }
            };
            code.push(Instruction::Let(*local, read));
        }
    }
    /// `for (const x of xs)` over scalars, as a loop over a view of `xs`. The
    /// loan of the array lasts for the whole loop, so its size cannot change.
    fn element_loop(
        &mut self,
        [array, counter, element]: [usize; 3],
        value: Value,
        mut body: Vec<Instruction>,
    ) -> Instruction {
        let view = self.handles[&(array, WHOLE, Kind::View)];
        let source = place(&value);
        let mut init = vec![Instruction::Let(array, value)];
        self.load(array, source, &mut init);
        let count = self.fresh(Ty::Int);
        let at = || Box::new(Value::Local(counter));
        init.extend([
            Instruction::Let(counter, Value::Int(0)),
            Instruction::Let(count, Value::ArraySize(Box::new(Value::Viewed(view)))),
        ]);
        let read = Value::ArrayGet(Box::new(Value::Viewed(view)), at());
        body.insert(0, Instruction::Let(element, read));
        let next = Value::Binary(Binary::Add, at(), Box::new(Value::Int(1)));
        Instruction::For(
            init,
            Value::Binary(Binary::Lt, at(), Box::new(Value::Local(count))),
            vec![Instruction::Set(counter, next)],
            body,
            LoopScratch::None,
        )
    }
    fn code(&mut self, code: &mut Vec<Instruction>) {
        let mut result = Vec::with_capacity(code.len());
        for mut instruction in std::mem::take(code) {
            let mut bound = None;
            match &mut instruction {
                Instruction::Let(local, value) => {
                    self.value(value);
                    *local = self.moved(*local);
                    bound = Some((*local, place(value)));
                }
                Instruction::Set(local, value) => {
                    self.value(value);
                    *local = self.moved(*local);
                }
                Instruction::SetField(_, _, _, receiver, value, _) => {
                    self.value(receiver);
                    self.value(value);
                }
                Instruction::For(init, condition, step, body, _) => {
                    self.code(init);
                    self.value(condition);
                    self.code(step);
                    self.code(body);
                }
                Instruction::ForEach(array, counter, element, value, body) => {
                    self.value(value);
                    for local in [&mut *array, counter, element] {
                        *local = self.moved(*local);
                    }
                    self.code(body);
                    let locals = [*array, *counter, *element];
                    if self.handles.contains_key(&(*array, WHOLE, Kind::View)) {
                        let value = std::mem::replace(value, Value::Int(0));
                        let body = std::mem::take(body);
                        instruction = self.element_loop(locals, value, body);
                    }
                }
                Instruction::Loop(body, _) => self.code(body),
                Instruction::Break
                | Instruction::Continue
                | Instruction::Cover(_)
                | Instruction::Return(None) => {}
                Instruction::Panic(value)
                | Instruction::Throw(value)
                | Instruction::Eval(value)
                | Instruction::Return(Some(value)) => self.value(value),
                Instruction::Try(body, failure, catch) => {
                    *failure = self.moved(*failure);
                    self.code(body);
                    self.code(catch);
                }
                Instruction::If(condition, yes, no) => {
                    self.value(condition);
                    self.code(yes);
                    self.code(no);
                }
            }
            result.push(instruction);
            if let Some((local, source)) = bound {
                self.load(local, source, &mut result);
            }
        }
        *code = result;
    }
    fn value(&mut self, value: &mut Value) {
        if let Some(code) = nested(value) {
            self.code(code);
        }
        let view = viewable(value).and_then(|array| {
            let types = |local| self.local_types[self.moved(local)];
            let (store, field) = scalar_column(self.declarations, types, array)?;
            let view = self.handles.get(&(self.moved(store), field, Kind::View))?;
            *array = Value::Viewed(*view);
            Some(view)
        });
        let first = usize::from(view.is_some());
        for operand in operands(value)
            .expect("collected inventory")
            .into_iter()
            .skip(first)
        {
            self.value(operand);
        }
        match value {
            Value::Local(local) => *local = self.moved(*local),
            Value::Field(class, field, store) if rows(self.declarations, *class).is_some() => {
                if let Value::Local(store) = **store {
                    *value = self.column(*field, store, Kind::Handle);
                }
            }
            Value::Call(callee, args) => {
                let handles = self.passed(*callee, args, None);
                args.extend(handles);
            }
            Value::CallOrdered(callee, args, slots) => {
                let handles = self.passed(*callee, args, Some(slots));
                let declared = slots.len();
                slots.extend(declared..declared + handles.len());
                args.extend(handles);
            }
            _ => {}
        }
    }
    /// The handles `callee` declares after its own parameters.
    fn passed(&mut self, callee: usize, args: &mut [Value], slots: Option<&[usize]>) -> Vec<Value> {
        let extra = self.extra;
        let mut handles = Vec::with_capacity(extra[callee].len());
        for (slot, field, kind) in &extra[callee] {
            let ty = self.stores[callee][*slot].expect("store parameter");
            let arg = &mut args[argument(slots, *slot)];
            // Any other store is bound first, so it is evaluated once.
            let store = place(arg).unwrap_or_else(|| {
                let local = self.fresh(ty);
                let value = std::mem::replace(arg, Value::Int(0));
                *arg = Value::Block(
                    vec![Instruction::Let(local, value)],
                    Box::new(Value::Local(local)),
                );
                local
            });
            handles.push(self.column(*field, store, *kind));
        }
        handles
    }
}

/// `hooks` are the tasks that run a general actor. `fixed` lists functions
/// that are entered by other means than a call. Returns whether any code uses a
/// view.
pub(super) fn load_once(
    declarations: &Declarations,
    functions: &mut [Function],
    tasks: &mut [TaskSignature],
    hooks: &HashSet<usize>,
    fixed: impl Iterator<Item = usize>,
) -> bool {
    if declarations
        .classes
        .iter()
        .all(|class| class.rows.is_none())
        && !declarations
            .array_types
            .borrow()
            .iter()
            .any(|ty| scalar(*ty))
    {
        return false;
    }
    let mut fixed: HashSet<usize> = fixed.collect();
    let called = functions.len();
    let mut functions: Vec<&mut Function> = functions.iter_mut().collect();
    for (index, task) in tasks.iter_mut().enumerate() {
        if hooks.contains(&index) {
            functions.push(&mut task.function);
        } else {
            fixed.extend(purity::called(&task.function));
        }
    }
    // Only the runtime enters a hook.
    fixed.extend(called..functions.len());
    let store = |ty: &Ty| store_type(declarations, *ty);
    let stores: Vec<Vec<Option<Ty>>> = functions
        .iter()
        .map(|function| {
            let types = &function.local_types[..function.parameters];
            types.iter().map(store).collect()
        })
        .collect();
    let mut uses: Vec<Option<Uses>> = Vec::with_capacity(functions.len());
    for (index, function) in functions.iter().enumerate() {
        let plain =
            index >= called || !function.suspends && !function.routine && function.actor.is_none();
        let mut collector = Collector {
            declarations,
            local_types: &function.local_types,
            uses: Uses::default(),
        };
        let known = plain && collector.code(&mut function.body.clone()).is_some();
        if !known {
            fixed.insert(index);
            fixed.extend(purity::called(function));
        }
        fixed.extend(purity::dispatched(function));
        uses.push(known.then_some(collector.uses));
    }
    // What a callee reads, its caller must be able to pass.
    let mut changed = true;
    while changed {
        changed = false;
        for index in 0..uses.len() {
            let Some(own) = &uses[index] else { continue };
            let mut found = Vec::new();
            for (callee, slot, local) in &own.passed {
                if !fixed.contains(callee)
                    && stores[*callee][*slot].is_some()
                    && let Some(callee) = &uses[*callee]
                {
                    let read = callee.columns.range(of_store(*slot));
                    found.extend(read.map(|(_, field, kind)| (*local, *field, *kind)));
                }
            }
            // `ps[i]` binds the store again; its columns are those of `ps`.
            for (local, source) in &own.names {
                let read = own.columns.range(of_store(*local));
                found.extend(read.map(|(_, field, kind)| (*source, *field, *kind)));
            }
            let own = uses[index].as_mut().expect("known function");
            for column in found {
                changed |= own.columns.insert(column);
            }
        }
    }
    let extra: Vec<Vec<Column>> = uses
        .iter()
        .enumerate()
        .map(|(index, uses)| match uses {
            Some(uses) if !fixed.contains(&index) => uses
                .columns
                .iter()
                .filter(|(local, ..)| stores[index].get(*local).is_some_and(Option::is_some))
                // What the caller loaded says nothing about a later value.
                .filter(|(local, ..)| !uses.bound.contains_key(local))
                .copied()
                .collect(),
            _ => Vec::new(),
        })
        .collect();
    for (index, function) in functions.iter_mut().enumerate() {
        let Some(uses) = &uses[index] else { continue };
        let parameters = function.parameters;
        let shift = extra[index].len();
        let handle = |field: usize, store: Ty, kind: Kind| match (store, kind) {
            (Ty::Class(class), Kind::Handle) => declarations.classes[class].fields[field].ty,
            (Ty::Array(_), Kind::Handle) => store,
            (Ty::Class(_) | Ty::Array(_), Kind::View) => Ty::Int,
            _ => unreachable!("store local"),
        };
        let mut local_types = function.local_types.clone();
        let passed: Vec<Ty> = extra[index]
            .iter()
            .map(|(local, field, kind)| handle(*field, local_types[*local], *kind))
            .collect();
        local_types.splice(parameters..parameters, passed);
        let mut rewriter = Rewriter {
            declarations,
            extra: &extra,
            stores: &stores,
            parameters,
            shift,
            handles: BTreeMap::new(),
            local_types,
        };
        for (at, column) in extra[index].iter().enumerate() {
            rewriter.handles.insert(*column, parameters + at);
        }
        let mut entered = BTreeSet::new();
        for (local, field, kind) in &uses.columns {
            let parameter = *local < parameters;
            let ty = function.local_types[*local];
            if store(&ty).is_none()
                || (parameter
                    && (extra[index].iter().any(|known| known.0 == *local)
                        || uses.bound.contains_key(local)))
                || (!parameter && uses.bound.get(local) != Some(&1))
            {
                continue;
            }
            let local = rewriter.moved(*local);
            let fresh = rewriter.fresh(handle(*field, ty, *kind));
            rewriter.handles.insert((local, *field, *kind), fresh);
            if parameter {
                entered.insert(local);
            }
        }
        let mut body = std::mem::take(&mut function.body);
        rewriter.code(&mut body);
        let mut code = Vec::new();
        for local in entered {
            rewriter.load(local, None, &mut code);
        }
        code.append(&mut body);
        function.body = code;
        function.parameters += shift;
        function.locals = rewriter.local_types.len();
        function.local_types = rewriter.local_types;
    }
    uses.iter()
        .flatten()
        .any(|uses| uses.columns.iter().any(|(_, _, kind)| *kind == Kind::View))
}

#[cfg(test)]
mod tests {
    use super::*;

    /// Field reads inside loops. The program below has no ordinary objects,
    /// so each one loads a column handle again, as `ArrayView` does for a view.
    fn loads(code: &mut [Instruction], inside: bool) -> usize {
        let mut count = 0;
        for instruction in code {
            count += match instruction {
                Instruction::For(init, condition, step, body, _) => {
                    loads(init, inside)
                        + value(condition, true)
                        + loads(step, true)
                        + loads(body, true)
                }
                Instruction::If(condition, yes, no) => {
                    value(condition, inside) + loads(yes, inside) + loads(no, inside)
                }
                Instruction::Let(_, read)
                | Instruction::Set(_, read)
                | Instruction::Eval(read)
                | Instruction::Return(Some(read)) => value(read, inside),
                _ => 0,
            };
        }
        count
    }
    fn value(read: &mut Value, inside: bool) -> usize {
        let mut count =
            usize::from(inside && matches!(read, Value::Field(..) | Value::ArrayView(_)));
        if let Some(code) = nested(read) {
            count += loads(code, inside);
        }
        let operands = operands(read).expect("known operation");
        count
            + operands
                .into_iter()
                .map(|a| value(a, inside))
                .sum::<usize>()
    }

    #[test]
    fn index_loops_load_no_handles() {
        let source = "define inverted class P as
               pub let int x; pub let int v;
               pub constructor(int x) { self.x = x; self.v = 1; }
               pub step(mut self)(): void { self.x = self.x + self.v; return; }
             end
             fnc sum(InvertedArray<P> ps): int {
               let int sum = 0;
               for (let int i = 0; i < ps.size; i++) { sum = sum + ps[i].x; }
               return sum;
             }
             pub fnc main(): int {
               const mut ps = new InvertedArray<P>();
               ps.push(new P(1)); ps.push(new P(2));
               for (let int s = 0; s < 3; s++) {
                 for (let int i = 0; i < ps.size; i++) { if (ps[i].v == 1) { ps[i].step(); } }
               }
               return sum(ps);
             }";
        let mut program = parse(source, &[]).unwrap();
        let count: usize = program
            .functions
            .iter_mut()
            .map(|function| loads(&mut function.body, false))
            .sum();
        assert_eq!(count, 0);
    }

    #[test]
    fn loops_over_an_array_look_it_up_once() {
        let source = "fnc bump(borrow! mut Array<int> xs, int by): void {
               for (let int i = 0; i < xs.size; i++) { xs.set(i, xs[i] + by); }
               return;
             }
             fnc sum(Array<int> xs): int {
               let int sum = 0;
               for (const x of xs) { sum = sum + x; }
               return sum;
             }
             pub fnc main(): int {
               const mut xs = new Array<int>();
               xs.add(1); xs.add(2);
               for (let int i = 0; i < 9; i++) { val by = xs[0]; bump(borrow! mut xs, by); }
               return sum(xs);
             }";
        let mut program = parse(source, &[]).unwrap();
        assert!(program.uses_array_view);
        for function in &mut program.functions {
            assert_eq!(loads(&mut function.body, false), 0);
        }
        let views = |code: &[Instruction]| {
            let made =
                |code: &&Instruction| matches!(code, Instruction::Let(_, Value::ArrayView(_)));
            code.iter().filter(made).count()
        };
        let made = program
            .functions
            .iter()
            .map(|function| views(&function.body));
        assert_eq!(made.sum::<usize>(), 1, "main passes its view to both");
        let source = "pub fnc main(): int { const mut xs = new Array<String>(); return xs.size; }";
        assert!(!parse(source, &[]).unwrap().uses_array_view);
    }

    #[test]
    fn loops_in_an_actor_hook_load_no_handles() {
        let source = "define inverted class P as
               pub let int x; pub let int v;
               pub constructor(int x) { self.x = x; self.v = 1; }
               pub step(mut self)(): void { self.x = self.x + self.v; return; }
             end
             define actor World as
               state { let InvertedArray<P> ps = new InvertedArray<P>(); }
               advance(int by): void using state.write {
                 self.handle_state(critical-write |s| -> {
                   for (let int t = 0; t < by; t++) { for (borrow! mut p of s.ps) { p.step(); } }
                 });
                 return;
               }
               susp receive(ActorMail<int> mail): void using state.write {
                 val int n = mail.value;
                 await process.sleep_async(n);
                 self.handle_state(critical-write |s| -> {
                   s.ps.push(new P(n));
                   for (let int i = 0; i < s.ps.size; i++) { s.ps[i].step(); }
                 });
                 self.advance(n);
                 return;
               }
             end
             pub fnc main(): int { val w = spawn World(); w.send(1); return 0; }";
        let mut program = parse(source, &[]).unwrap();
        let receive = program.mail_actors[0].receive;
        let hook = &mut program.tasks[receive].function;
        assert_eq!(loads(&mut hook.body, false), 0);
    }
}
