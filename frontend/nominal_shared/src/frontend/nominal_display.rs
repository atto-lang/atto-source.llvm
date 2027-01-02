//! The text that `stdio` and the output endpoints write for a value: `[1, 2]`,
//! `(1, x)`, `Some(1)`, `None`, `Ok([1])` and `Err(Error{message=boom})`, as in
//! the Java compiler. A string is written as it is, also inside another value.
//!
//! The checker leaves `Value::ToText(ty, value)`. After it, `resolve` adds one
//! function for each such type and calls it. The function only borrows its value.
use super::errors::ErrorText;
use super::*;

/// One function: the text of a value, or of the array elements from one index up
/// to another. That one halves its range, so a long array copies little text.
#[derive(Clone, Copy, PartialEq)]
enum Part {
    Whole(Ty),
    Elements(Ty),
}

impl Declarations {
    /// Why a value of this type has no text yet, or None.
    fn without_text(&self, ty: Ty) -> Option<&'static str> {
        let all = |types: &[Ty]| types.iter().find_map(|ty| self.without_text(*ty));
        match ty {
            Ty::Int | Ty::Double | Ty::Bool | Ty::Text | Ty::Error => None,
            Ty::ErrorClass(_) | Ty::Enum(_) => None,
            Ty::Array(id) => self.without_text(self.array_element(id)),
            Ty::Option(id) => self.without_text(self.option_types.borrow()[id]),
            Ty::Result(id) => {
                let (ok, err) = self.result_types.borrow()[id];
                if ok == Ty::Void {
                    self.without_text(err)
                } else {
                    all(&[ok, err])
                }
            }
            Ty::Product(id) | Ty::OwningProduct(id) => all(&self.product_types.borrow()[id]),
            Ty::Void => Some("nothing"),
            Ty::Future(_) | Ty::TaskFuture(_) | Ty::CallFuture(_) => {
                Some("a Future; write `await` before it")
            }
            Ty::Function(_) | Ty::Worker(_) => Some("a function"),
            Ty::Channel(_) => Some("a channel"),
            Ty::Data(_) | Ty::Owning(_) => Some("an enum with fields"),
            Ty::Class(_) | Ty::Shared(_) | Ty::Interface(_) => Some("an object"),
            _ => Some("a value of this type"),
        }
    }
}

impl Checker<'_> {
    /// The argument of an output call as text. It keeps its owner.
    pub(super) fn displayed(&mut self, scope: &mut Scope, arg: &Expr) -> Result<Value, String> {
        let value = self.expression(scope, arg)?;
        let ty = value.ty;
        if let Some(what) = self.declarations.without_text(ty) {
            return Err(error(format!("E_DISPLAY: cannot write {what}")));
        }
        if matches!(ty, Ty::Int | Ty::Double | Ty::Bool | Ty::Text) {
            return Ok(self.scalar_text(value)?.value);
        }
        self.uses_text = true;
        self.uses_arrays = true;
        // A part may be a double.
        self.uses_double_text = true;
        Ok(Value::ToText(ty, Box::new(value.expect(ty, false)?)))
    }
}

fn text(value: &str) -> Value {
    Value::Text(value.into())
}
fn int(value: i64) -> Value {
    Value::Int(value)
}
fn operation(op: Binary, left: Value, right: Value) -> Value {
    Value::Binary(op, Box::new(left), Box::new(right))
}
fn joined(parts: Vec<Value>) -> Value {
    parts
        .into_iter()
        .reduce(|left, right| operation(Binary::Concat, left, right))
        .unwrap_or_else(|| text(""))
}
fn choose(test: Value, yes: Value, no: Value) -> Value {
    Value::Choose(Box::new(test), Box::new(yes), Box::new(no))
}
/// `name{first=1, second=x}`
fn record(name: &str, fields: Vec<(String, Value)>) -> Value {
    let mut parts = vec![text(&format!("{name}{{"))];
    for (at, (field, value)) in fields.into_iter().enumerate() {
        let comma = if at == 0 { "" } else { ", " };
        parts.extend([text(&format!("{comma}{field}=")), value]);
    }
    parts.push(text("}"));
    joined(parts)
}

struct Display<'a> {
    declarations: &'a Declarations,
    /// The index of the first function that is added.
    base: usize,
    parts: Vec<Part>,
}
impl Display<'_> {
    fn function(&mut self, part: Part) -> usize {
        let known = self.parts.iter().position(|known| *known == part);
        self.base
            + known.unwrap_or_else(|| {
                self.parts.push(part);
                self.parts.len() - 1
            })
    }
    fn text_of(&mut self, ty: Ty, value: Value) -> Value {
        match ty {
            Ty::Text => value,
            Ty::Int | Ty::Double | Ty::Bool => Value::ToText(ty, Box::new(value)),
            _ => Value::Call(self.function(Part::Whole(ty)), vec![value]),
        }
    }
    fn body(&mut self, part: Part) -> Function {
        let value = || Value::Local(0);
        let mut local_types = vec![match part {
            Part::Whole(ty) | Part::Elements(ty) => ty,
        }];
        let result = match part {
            Part::Elements(ty) => {
                local_types.extend([Ty::Int, Ty::Int]);
                self.elements(ty)
            }
            Part::Whole(ty @ Ty::Array(_)) => {
                let size = || Value::ArraySize(Box::new(value()));
                let elements = self.function(Part::Elements(ty));
                let elements = Value::Call(elements, vec![value(), int(0), size()]);
                let some = joined(vec![text("["), elements, text("]")]);
                choose(operation(Binary::Eq, size(), int(0)), text("[]"), some)
            }
            Part::Whole(ty @ (Ty::Option(_) | Ty::Result(_))) => self.sum(ty),
            Part::Whole(Ty::Product(id) | Ty::OwningProduct(id)) => {
                let types = self.declarations.product_types.borrow()[id].clone();
                let mut parts = vec![text("(")];
                for (at, ty) in types.into_iter().enumerate() {
                    if at != 0 {
                        parts.push(text(", "));
                    }
                    let value = self.declarations.tuple_part(id, value(), at);
                    parts.push(self.text_of(ty, value));
                }
                parts.push(text(")"));
                joined(parts)
            }
            Part::Whole(ty @ Ty::Enum(_)) => {
                let mut names = self.declarations.enum_texts(ty).into_iter().enumerate();
                let first = names.next().map_or(String::new(), |(_, name)| name);
                names.fold(text(&first), |other, (tag, name)| {
                    let test = operation(Binary::Eq, value(), int(tag as i64));
                    choose(test, text(&name), other)
                })
            }
            Part::Whole(_) => self.failure(),
        };
        Function {
            routine: false,
            suspends: false,
            spawns_tasks: false,
            gives_task: false,
            actor: None,
            result: Ty::Text,
            parameters: local_types.len(),
            locals: local_types.len(),
            local_types,
            body: vec![Instruction::Return(Some(result))],
        }
    }
    /// The elements from local 1 up to local 2, of which there is at least one.
    fn elements(&mut self, ty: Ty) -> Value {
        let Ty::Array(id) = ty else {
            unreachable!("an array")
        };
        let [array, from, to] = [0, 1, 2].map(|local| move || Value::Local(local));
        let count = || operation(Binary::Sub, to(), from());
        let middle = || {
            let half = operation(Binary::ArithmeticShiftRight, count(), int(1));
            operation(Binary::Add, from(), half)
        };
        let element = Value::ArrayGet(Box::new(array()), Box::new(from()));
        let one = self.text_of(self.declarations.array_element(id), element);
        let elements = self.function(Part::Elements(ty));
        let part = |from, to| Value::Call(elements, vec![array(), from, to]);
        let both = joined(vec![
            part(from(), middle()),
            text(", "),
            part(middle(), to()),
        ]);
        choose(operation(Binary::Eq, count(), int(1)), one, both)
    }
    fn sum(&mut self, ty: Ty) -> Value {
        let schema = Declarations::sum_schema(ty).expect("an Option or Result");
        let mut case = |name: &str, tag| {
            let inside = self.declarations.sum_payload(ty, tag == 1).expect("a case");
            if inside == Ty::Void {
                return text(&format!("{name}()"));
            }
            let value = Value::SumUnwrap(schema, tag, Box::new(Value::Local(0)));
            let value = self.text_of(inside, value);
            joined(vec![text(&format!("{name}(")), value, text(")")])
        };
        let (yes, no) = match ty {
            Ty::Option(_) => (case("Some", 1), text("None")),
            _ => (case("Ok", 1), case("Err", 0)),
        };
        let test = Value::SumTest(schema, 1, Box::new(Value::Local(0)));
        choose(test, yes, no)
    }
    /// An error says which class it is, whatever type it has here.
    fn failure(&mut self) -> Value {
        let field = |at| Value::Field((ERROR_SCHEMA - 1) as usize, at, Box::new(Value::Local(0)));
        let plain = record("Error", vec![("message".into(), field(1))]);
        let cancelled = operation(Binary::Eq, field(0), int(future::CANCELLED));
        let plain = choose(cancelled, text("#cancelled"), plain);
        let classes = self.declarations.error_texts();
        classes.into_iter().rev().fold(plain, |other, class| {
            let ErrorText {
                identity,
                name,
                message,
                fields,
            } = class;
            let mut parts = Vec::new();
            if message {
                parts.push(("message".into(), field(1)));
            }
            for (name, ty, at) in fields {
                parts.push((name, self.text_of(ty, field(at))));
            }
            let test = operation(Binary::Eq, field(0), int(identity));
            choose(test, record(&name, parts), other)
        })
    }
}

/// Gives each type that the program writes its function.
pub(super) fn resolve(
    declarations: &Declarations,
    functions: &mut Vec<Function>,
    tasks: &mut [TaskSignature],
) -> Result<(), String> {
    let mut display = Display {
        declarations,
        base: functions.len(),
        parts: Vec::new(),
    };
    let bodies = functions
        .iter_mut()
        .chain(tasks.iter_mut().map(|task| &mut task.function));
    for function in bodies {
        held::walk(&mut function.body, &mut |_, value| {
            if let Value::ToText(ty, operand) = value
                && !matches!(ty, Ty::Int | Ty::Double | Ty::Bool)
            {
                let operand = std::mem::replace(operand.as_mut(), Value::Int(0));
                *value = display.text_of(*ty, operand);
            }
            Ok(())
        })?;
    }
    let mut at = 0;
    while let Some(part) = display.parts.get(at).copied() {
        let body = display.body(part);
        functions.push(body);
        at += 1;
    }
    Ok(())
}
