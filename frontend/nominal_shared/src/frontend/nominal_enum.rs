//! Nominal enums: `define enum Msg { Run { id: int }, Stop }`, qualified
//! construction, equality by `eq`, and exhaustive `match ... over on ...`.
//!
//! An enum without fields is a scalar ordinal (`Ty::Enum`). Any other enum is
//! an immutable record of the ordinal followed by one cell per field
//! (`Ty::Data`). Variants share cells of the same kind and leave the others at
//! zero or "", so two values are equal exactly when all their cells are.
use super::*;

const ENUM_SCHEMA: i64 = 1 << 27;
/// The ordinal, plus at most 31 cells after nested enums are flattened.
const MAX_CELLS: usize = 32;

#[derive(Clone)]
pub(super) struct RawEnum {
    name: String,
    public: bool,
    variants: Vec<(String, Vec<(Option<String>, TypeSyntax)>)>,
}
struct Variant {
    name: String,
    /// Field name (none for `Count: int`), its type and its cells.
    fields: Vec<(Option<String>, Ty, Vec<usize>)>,
}
pub(super) struct Enum {
    public: bool,
    variants: Vec<Variant>,
    /// Kind of each cell; the first is the ordinal.
    cells: Vec<Ty>,
}
impl Enum {
    pub(super) fn plain(names: &[&str]) -> Self {
        let variants = names.iter().map(|name| Variant {
            name: (*name).into(),
            fields: vec![],
        });
        Self {
            public: true,
            variants: variants.collect(),
            cells: vec![Ty::Int],
        }
    }
    /// A record of one string that no source can construct or match.
    pub(super) fn text_record() -> Self {
        Self {
            public: false,
            variants: vec![Variant {
                name: "$record".into(),
                fields: vec![(Some("$text".into()), Ty::Text, vec![1])],
            }],
            cells: vec![Ty::Int, Ty::Text],
        }
    }
}
#[derive(Clone, Debug)]
pub(super) struct Pattern {
    path: Vec<String>,
    payload: PatternPayload,
    alias: Option<String>,
    /// An int or bool literal instead of a variant.
    literal: Option<Literal>,
    guard: Option<Expr>,
}
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash)]
enum Literal {
    Int(i64),
    Bool(bool),
}
#[derive(Clone, Debug)]
enum PatternPayload {
    None,
    Named(Vec<String>),
    Single(String),
}
type Arm<T> = (Pattern, T);

impl Pattern {
    /// The arms `Ok(v)` and `Full(v)` are also read for built-in outcomes.
    pub(super) fn single(name: &str, binding: Option<String>) -> Self {
        Self {
            path: vec![name.to_owned()],
            payload: binding.map_or(PatternPayload::None, PatternPayload::Single),
            alias: None,
            literal: None,
            guard: None,
        }
    }
}

/// One checked arm: its test, its bindings, its guard and its body.
type Lowered<'p, T> = (Value, Vec<(Ty, &'p str, Value)>, Option<&'p Expr>, &'p T);

impl Parser {
    /// `define enum Name { A, B { x: int } }`, or `define enum Name as A = 1
    /// B: int = 2 end`.
    pub(super) fn enumeration(&mut self, public: bool) -> Result<RawEnum, String> {
        let name = self.name()?;
        let braces = self.eat("{");
        if !braces {
            self.need("as")?;
        }
        let close = if braces { "}" } else { "end" };
        let mut variants: Vec<(String, Vec<_>)> = Vec::new();
        let mut tags = HashSet::new();
        while !self.eat(close) {
            let variant = self.name()?;
            let mut fields = Vec::new();
            if self.eat("{") {
                while !self.eat("}") {
                    let field = self.name()?;
                    self.need(":")?;
                    if fields
                        .iter()
                        .any(|(known, _): &(Option<String>, _)| known.as_ref() == Some(&field))
                    {
                        return Err(error("E_DUPLICATE: duplicate enum field"));
                    }
                    fields.push((Some(field), self.ty(0)?));
                    if !self.eat(",") && self.peek() != "}" {
                        return Err(error("enum fields are separated by commas"));
                    }
                }
            } else if !braces && self.eat(":") {
                fields.push((None, self.ty(0)?));
            }
            if !braces && self.eat("=") {
                let Expr::Int(tag) = self.expr(8, 0)? else {
                    return Err(error("enum tag must be an integer literal"));
                };
                if !tags.insert(tag) {
                    return Err(error("E_DUPLICATE: duplicate enum tag"));
                }
            }
            if variants.iter().any(|(known, _)| *known == variant) {
                return Err(error("E_DUPLICATE: duplicate enum variant"));
            }
            variants.push((variant, fields));
            if variants.len() > MAX_FIELDS {
                return Err(error("enum variant limit"));
            }
            if !self.eat(",") && braces && self.peek() != close {
                return Err(error("enum variants are separated by commas"));
            }
        }
        if variants.is_empty() {
            return Err(error("enum requires a variant"));
        }
        Ok(RawEnum {
            name,
            public,
            variants,
        })
    }
    fn pattern(&mut self) -> Result<Pattern, String> {
        self.need("on")?;
        let literal = match self.peek() {
            "true" | "false" => Some(Literal::Bool(self.peek() == "true")),
            token if token == "-" || token.starts_with(|c: char| c.is_ascii_digit()) => {
                let negative = self.eat("-");
                let digits = crate::frontend::integer_digits(self.peek())?;
                let value: i64 = format!("{}{digits}", if negative { "-" } else { "" })
                    .parse()
                    .map_err(|_| error("integer literal"))?;
                Some(Literal::Int(value))
            }
            _ => None,
        };
        let mut path = Vec::new();
        if literal.is_some() {
            self.at += 1;
        } else {
            path.push(self.name()?);
        }
        while literal.is_none() && self.eat(".") {
            path.push(self.name()?);
        }
        let payload = if literal.is_some() {
            PatternPayload::None
        } else if self.eat("{") {
            let mut names = Vec::new();
            while !self.eat("}") {
                let name = self.name()?;
                if names.contains(&name) {
                    return Err(error("E_DUPLICATE: duplicate pattern field"));
                }
                names.push(name);
                if !self.eat(",") && self.peek() != "}" {
                    return Err(error("pattern fields are separated by commas"));
                }
            }
            PatternPayload::Named(names)
        } else if self.eat("(") {
            let name = self.name()?;
            self.need(")")?;
            PatternPayload::Single(name)
        } else {
            PatternPayload::None
        };
        let alias = if self.eat("as") {
            Some(self.name()?)
        } else {
            None
        };
        let guard = if self.eat("when") || self.eat("if") {
            Some(self.expr(0, 0)?)
        } else {
            None
        };
        self.need("->")?;
        Ok(Pattern {
            path,
            payload,
            alias,
            literal,
            guard,
        })
    }
    /// The arms of a statement match, after `over`.
    pub(super) fn enum_arms(&mut self, depth: usize) -> Result<Vec<Arm<Vec<Stmt>>>, String> {
        let mut arms = Vec::new();
        while !self.eat("end") {
            let pattern = self.pattern()?;
            self.need("{")?;
            let body = self.statements(&["}"], depth + 1)?;
            self.need("}")?;
            self.eat(",");
            arms.push((pattern, body));
            if arms.len() > MAX_FIELDS {
                return Err(error("match arm limit"));
            }
        }
        self.eat(";");
        Ok(arms)
    }
    /// `match value over on A -> expression, ... end`.
    pub(super) fn value_match(&mut self, depth: usize) -> Result<Expr, String> {
        self.need("match")?;
        let result = if self.eat("<") {
            let ty = self.ty(0)?;
            self.need(">")?;
            Some(ty)
        } else {
            None
        };
        let subject = self.expr(0, depth + 1)?;
        self.need("over")?;
        let mut arms = Vec::new();
        while !self.eat("end") {
            let pattern = self.pattern()?;
            let value = self.expr(0, depth + 1)?;
            self.eat(",");
            arms.push((pattern, value));
            if arms.len() > MAX_FIELDS {
                return Err(error("match arm limit"));
            }
        }
        Ok(Expr::Match(result, Box::new(subject), arms))
    }
    /// `Msg.Run { id: 7 }`. A block never starts with `name :`.
    pub(super) fn variant_fields(
        &mut self,
        callee: Expr,
        depth: usize,
    ) -> Result<Result<Expr, Expr>, String> {
        let token = |at: usize| self.tokens.get(self.at + at).map_or("", String::as_str);
        if !matches!(callee, Expr::Member(..)) || token(0) != "{" || token(2) != ":" {
            return Ok(Err(callee));
        }
        self.at += 1;
        let mut fields: Vec<(String, Expr)> = Vec::new();
        while !self.eat("}") {
            let name = self.name()?;
            self.need(":")?;
            if fields.iter().any(|(known, _)| *known == name) {
                return Err(error("E_DUPLICATE: duplicate enum field"));
            }
            fields.push((name, self.expr(0, depth + 1)?));
            if !self.eat(",") && self.peek() != "}" {
                return Err(error("enum fields are separated by commas"));
            }
        }
        Ok(Ok(Expr::Variant(Box::new(callee), fields)))
    }
}

impl Declarations {
    pub(super) fn register_enums(&mut self) -> Result<(), String> {
        for unit in 0..self.units.len() {
            for raw in self.units[unit].enums.clone() {
                let key = (unit, raw.name.clone());
                if self.class_names.contains_key(&key)
                    || self.interface_names.contains_key(&key)
                    || self.actor_names.contains_key(&key)
                    || self.enum_names.insert(key, self.enums.len()).is_some()
                {
                    return Err(error("E_DUPLICATE: duplicate enum name"));
                }
                self.enums.push(Enum {
                    public: raw.public,
                    variants: vec![],
                    cells: vec![],
                });
            }
        }
        for unit in 0..self.units.len() {
            for raw in self.units[unit].enums.clone() {
                let id = self.enum_names[&(unit, raw.name.clone())];
                self.define_enum(unit, id, &raw, 0)?;
                let syntax = TypeSyntax {
                    name: vec![raw.name.clone()],
                    args: vec![],
                    lifetime: None,
                };
                if self.resolve_type(unit, &syntax)? != self.enum_type(id) {
                    return Err(error(format!("enum name {} is reserved", raw.name)));
                }
            }
        }
        Ok(())
    }
    /// Lays out one enum after the enums its fields contain.
    fn define_enum(
        &mut self,
        unit: usize,
        id: usize,
        raw: &RawEnum,
        depth: usize,
    ) -> Result<(), String> {
        if !self.enums[id].cells.is_empty() {
            return Ok(());
        }
        if depth > MAX_DEPTH {
            return Err(error("E_TYPE: an enum cannot contain itself"));
        }
        let mut cells = vec![Ty::Int];
        let mut variants = Vec::new();
        for (name, raw_fields) in &raw.variants {
            let mut fields = Vec::new();
            let mut used = HashSet::from([0]);
            for (field, syntax) in raw_fields {
                let nested = match syntax.name.as_slice() {
                    [name] => self.enum_names.get(&(unit, name.clone())).copied(),
                    _ => None,
                };
                if let Some(nested) = nested {
                    let raw = self.units[unit]
                        .enums
                        .iter()
                        .find(|raw| Some(&raw.name) == syntax.name.first())
                        .cloned()
                        .expect("registered enum");
                    self.define_enum(unit, nested, &raw, depth + 1)?;
                }
                let ty = self.resolve_type(unit, syntax)?;
                let kinds = match ty {
                    Ty::Int | Ty::Bool | Ty::Enum(_) => vec![Ty::Int],
                    Ty::Text => vec![Ty::Text],
                    Ty::Data(nested) if !self.enums[nested].cells.is_empty() => {
                        self.enums[nested].cells.clone()
                    }
                    _ => {
                        return Err(error(
                            "E_TYPE: enum fields are int, bool, String or another enum",
                        ));
                    }
                };
                let mut places = Vec::new();
                for kind in kinds {
                    let free = (0..cells.len()).find(|at| cells[*at] == kind && !used.contains(at));
                    let place = free.unwrap_or_else(|| {
                        cells.push(kind);
                        cells.len() - 1
                    });
                    used.insert(place);
                    places.push(place);
                }
                fields.push((field.clone(), ty, places));
            }
            variants.push(Variant {
                name: name.clone(),
                fields,
            });
        }
        if cells.len() > MAX_CELLS {
            return Err(error("enum field limit"));
        }
        self.enums[id].variants = variants;
        self.enums[id].cells = cells;
        Ok(())
    }
    pub(super) fn enum_type(&self, id: usize) -> Ty {
        if self.enums[id].cells.len() == 1 {
            Ty::Enum(id)
        } else {
            Ty::Data(id)
        }
    }
    /// Every variant in order, because a value stores its position.
    pub(super) fn enum_contract(&self, id: usize) -> String {
        let variants = self.enums[id].variants.iter().map(|variant| {
            let fields = variant.fields.iter().map(|(name, ty, _)| {
                let name = name.as_deref().unwrap_or_default();
                format!("{name}:{};", self.contract_type(*ty))
            });
            let fields: String = fields.collect();
            format!("{}{{{fields}}}", variant.name)
        });
        variants.collect::<Vec<_>>().join(",")
    }
    pub(super) fn enum_schema(id: usize) -> i64 {
        ENUM_SCHEMA + id as i64
    }
    /// How a value is stored: the ordinal alone, or every cell.
    pub(super) fn enum_cells(&self, ty: Ty) -> Option<&[Ty]> {
        match ty {
            Ty::Enum(id) | Ty::Data(id) => Some(&self.enums[id].cells),
            _ => None,
        }
    }
    pub(super) fn named_enum(
        &self,
        unit: usize,
        name: &str,
        from: usize,
    ) -> Result<Option<Ty>, String> {
        let Some(id) = self.enum_names.get(&(unit, name.to_owned())).copied() else {
            return Ok(self.target_enum(name));
        };
        if unit != from && !self.enums[id].public {
            return Err(error(format!("private enum {name}")));
        }
        Ok(Some(self.enum_type(id)))
    }
}

pub(super) fn cell_of(ty: Ty, count: usize, value: Value, at: usize) -> Value {
    let (Ty::Enum(id) | Ty::Data(id)) = ty else {
        unreachable!("enum record");
    };
    cell(id, count, value, at)
}
fn cell(id: usize, count: usize, value: Value, at: usize) -> Value {
    Value::ProductIndex(
        Declarations::enum_schema(id),
        count,
        Box::new(value),
        Box::new(Value::Int(at as i64)),
    )
}

impl Checker<'_> {
    pub(super) fn hidden_local(&mut self, ty: Ty) -> Result<usize, String> {
        let name = format!("$enum{}", self.locals);
        self.bind(
            &mut Scope::new(),
            name,
            ty,
            Access::Copy,
            BindingFlavor::Read,
            None,
        )
    }
    fn enum_of(&self, scope: &Scope, expr: &Expr) -> Result<Option<usize>, String> {
        let unit = self.signature.unit;
        let ty = match expr {
            Expr::Name(name) if !scope.contains_key(name) => {
                self.declarations.named_enum(unit, name, unit)?
            }
            Expr::Member(module, name) => match module.as_ref() {
                Expr::Name(alias) if !scope.contains_key(alias) => {
                    match self.declarations.units[unit].imports.get(alias) {
                        Some(owner) => self.declarations.named_enum(*owner, name, unit)?,
                        None => None,
                    }
                }
                _ => None,
            },
            _ => None,
        };
        Ok(match ty {
            Some(Ty::Enum(id) | Ty::Data(id)) => Some(id),
            _ => None,
        })
    }
    /// `Msg.Stop`, `Msg.Stop()`, `Msg.Count(7)` or `Msg.Run { id: 7 }`.
    pub(super) fn enum_literal(
        &mut self,
        scope: &mut Scope,
        expr: &Expr,
    ) -> Result<Option<TypedValue>, String> {
        let (path, args): (&Expr, Vec<(Option<&str>, &Expr)>) = match expr {
            Expr::Member(..) => (expr, vec![]),
            Expr::Call(callee, args) => (callee, args.iter().map(|arg| (None, arg)).collect()),
            Expr::Variant(callee, fields) => (
                callee,
                fields
                    .iter()
                    .map(|(name, value)| (Some(name.as_str()), value))
                    .collect(),
            ),
            _ => return Ok(None),
        };
        let owner = match path {
            Expr::Member(owner, name) => self.enum_of(scope, owner)?.map(|id| (id, name)),
            _ => None,
        };
        let Some((id, name)) = owner else {
            return match expr {
                Expr::Variant(..) => Err(error("unknown enum")),
                _ => Ok(None),
            };
        };
        let declared = &self.declarations.enums[id];
        let count = declared.cells.len();
        let ordinal = declared
            .variants
            .iter()
            .position(|variant| variant.name == *name)
            .ok_or_else(|| error(format!("unknown enum variant {name}")))?;
        let fields = declared.variants[ordinal].fields.clone();
        if fields.len() != args.len() {
            return Err(error(format!("E_TYPE: enum variant {name} field count")));
        }
        if count == 1 {
            return Ok(Some(TypedValue::plain(
                Ty::Enum(id),
                Value::Int(ordinal as i64),
            )));
        }
        let mut cells: Vec<Value> = declared
            .cells
            .iter()
            .map(|kind| match kind {
                Ty::Text => Value::Text(String::new()),
                _ => Value::Int(0),
            })
            .collect();
        cells[0] = Value::Int(ordinal as i64);
        self.uses_text = true;
        // Fields are evaluated once, in source order.
        let mut code = Vec::new();
        for (field, value) in args {
            let (_, ty, places) = fields
                .iter()
                .find(|(known, _, _)| known.as_deref() == field)
                .ok_or_else(|| error(format!("E_TYPE: enum variant {name} field")))?;
            let value = self
                .expression_expected(scope, value, Some(*ty))?
                .expect(*ty, false)?;
            let simple = matches!(value, Value::Int(_) | Value::Text(_) | Value::Local(_));
            if let ([place], true) = (places.as_slice(), simple) {
                cells[*place] = value;
                continue;
            }
            let local = self.hidden_local(*ty)?;
            code.push(Instruction::Let(local, value));
            for (at, place) in places.iter().enumerate() {
                cells[*place] = match ty {
                    Ty::Data(nested) => cell(*nested, places.len(), Value::Local(local), at),
                    _ => Value::Local(local),
                };
            }
        }
        let value = Value::Product(Declarations::enum_schema(id), cells);
        Ok(Some(TypedValue::plain(
            Ty::Data(id),
            if code.is_empty() {
                value
            } else {
                Value::Block(code, Box::new(value))
            },
        )))
    }
    /// A local for an enum record and the reads of all its cells.
    pub(super) fn enum_projection(&mut self, ty: Ty) -> Result<(usize, Vec<Value>), String> {
        let Ty::Data(id) = ty else {
            return Err(error("enum record"));
        };
        let local = self.hidden_local(ty)?;
        let count = self.declarations.enums[id].cells.len();
        let cells = (0..count)
            .map(|at| cell(id, count, Value::Local(local), at))
            .collect();
        Ok((local, cells))
    }
    /// Arms named like a channel or `Result` outcome, matched on an enum.
    pub(super) fn outcome_enum(
        &mut self,
        scope: &mut Scope,
        subject: TypedValue,
        arms: &[(i64, Option<String>, Vec<Stmt>)],
    ) -> Result<(Vec<Instruction>, bool), String> {
        let arms = arms
            .iter()
            .map(|(tag, binding, body)| {
                let name = match *tag {
                    1 => "Accepted",
                    2 => "Full",
                    3 => "Closed",
                    mail::RESULT_OK => "Ok",
                    _ => "Err",
                };
                (Pattern::single(name, binding.clone()), body.clone())
            })
            .collect::<Vec<_>>();
        self.enum_match_value(scope, subject, &arms)
    }
    /// Reads one field of a value known to hold the variant.
    fn enum_field(&self, id: usize, value: &dyn Fn() -> Value, ty: Ty, places: &[usize]) -> Value {
        let count = self.declarations.enums[id].cells.len();
        match ty {
            Ty::Data(nested) => Value::Product(
                Declarations::enum_schema(nested),
                places
                    .iter()
                    .map(|place| cell(id, count, value(), *place))
                    .collect(),
            ),
            _ => cell(id, count, value(), places[0]),
        }
    }
    /// `r.id` where `r` names a matched variant.
    pub(super) fn enum_case_member(
        &self,
        id: usize,
        ordinal: usize,
        local: usize,
        name: &str,
    ) -> Result<TypedValue, String> {
        let (_, ty, places) = self.declarations.enums[id].variants[ordinal]
            .fields
            .iter()
            .find(|(field, _, _)| field.as_deref() == Some(name))
            .ok_or_else(|| error(format!("unknown enum field {name}")))?;
        let value = self.enum_field(id, &|| Value::Local(local), *ty, places);
        Ok(TypedValue::plain(*ty, value))
    }
    pub(super) fn enum_equality(
        &mut self,
        id: usize,
        equal: bool,
        left: Value,
        right: Value,
    ) -> Result<TypedValue, String> {
        let sides = [
            self.hidden_local(Ty::Data(id))?,
            self.hidden_local(Ty::Data(id))?,
        ];
        let cells = self.declarations.enums[id].cells.clone();
        self.uses_text = true;
        let mut same: Option<Value> = None;
        for (at, kind) in cells.iter().enumerate().rev() {
            let [left, right] =
                sides.map(|side| Box::new(cell(id, cells.len(), Value::Local(side), at)));
            let test = Value::Binary(
                if *kind == Ty::Text {
                    Binary::TextEq
                } else {
                    Binary::Eq
                },
                left,
                right,
            );
            same = Some(match same {
                None => test,
                Some(rest) => Value::Binary(Binary::And, Box::new(test), Box::new(rest)),
            });
        }
        let same = same.expect("ordinal cell");
        let value = if equal {
            same
        } else {
            Value::Unary(Unary::Not, Box::new(same))
        };
        Ok(TypedValue::plain(
            Ty::Bool,
            Value::Block(
                vec![
                    Instruction::Let(sides[0], left),
                    Instruction::Let(sides[1], right),
                ],
                Box::new(value),
            ),
        ))
    }
    /// Checks the arms and returns, for each, its condition and bindings.
    fn enum_patterns<'p, T>(
        &self,
        ty: Ty,
        subject: usize,
        arms: &'p [Arm<T>],
    ) -> Result<Vec<Lowered<'p, T>>, String> {
        let (Ty::Enum(id) | Ty::Data(id)) = ty else {
            return Self::literal_patterns(ty, subject, arms);
        };
        let declared = &self.declarations.enums[id];
        let count = declared.cells.len();
        let tag = || match ty {
            Ty::Data(_) => cell(id, count, Value::Local(subject), 0),
            _ => Value::Local(subject),
        };
        let mut seen = HashSet::new();
        let mut lowered = Vec::new();
        for (position, (pattern, body)) in arms.iter().enumerate() {
            if pattern.path.as_slice() == ["_"] {
                if position + 1 != arms.len()
                    || pattern.guard.is_some()
                    || pattern.alias.is_some()
                    || !matches!(pattern.payload, PatternPayload::None)
                {
                    return Err(error("the arm `on _` must come last and binds nothing"));
                }
                if seen.len() == declared.variants.len() {
                    return Err(error("the arm `on _` can never run"));
                }
                lowered.push((Value::Int(1), vec![], None, body));
                return Ok(lowered);
            }
            if pattern.literal.is_some() {
                return Err(error("E_TYPE: a literal cannot match an enum"));
            }
            let (name, owner) = pattern.path.split_last().expect("pattern path");
            if !owner.is_empty() {
                let mut path = Expr::Name(owner[0].clone());
                for part in &owner[1..] {
                    path = Expr::Member(Box::new(path), part.clone());
                }
                if self.enum_of(&Scope::new(), &path)? != Some(id) {
                    return Err(error("E_TYPE: pattern names another enum"));
                }
            }
            let ordinal = declared
                .variants
                .iter()
                .position(|variant| variant.name == *name)
                .ok_or_else(|| error(format!("unknown enum variant {name}")))?;
            // A guarded arm may not run, so it covers nothing.
            if seen.contains(&ordinal) || pattern.guard.is_none() && !seen.insert(ordinal) {
                return Err(error("E_DUPLICATE: duplicate match arm"));
            }
            let fields = &declared.variants[ordinal].fields;
            let mut bindings = Vec::new();
            let mut bind = |field: Option<&str>, name: &'p str| -> Result<(), String> {
                let (_, ty, places) = fields
                    .iter()
                    .find(|(known, _, _)| known.as_deref() == field)
                    .ok_or_else(|| error(format!("unknown field in pattern {name}")))?;
                let value = self.enum_field(id, &|| Value::Local(subject), *ty, places);
                bindings.push((*ty, name, value));
                Ok(())
            };
            match &pattern.payload {
                PatternPayload::None => {}
                PatternPayload::Named(names) => {
                    for name in names {
                        bind(Some(name), name)?;
                    }
                }
                PatternPayload::Single(name) => bind(None, name)?,
            }
            if let Some(alias) = &pattern.alias {
                bindings.push((Ty::EnumCase(id, ordinal), alias, Value::Local(subject)));
            }
            lowered.push((
                Value::Binary(
                    Binary::Eq,
                    Box::new(tag()),
                    Box::new(Value::Int(ordinal as i64)),
                ),
                bindings,
                pattern.guard.as_ref(),
                body,
            ));
        }
        if seen.len() != declared.variants.len() {
            return Err(error("E_EXHAUSTIVE: match does not cover every variant"));
        }
        Ok(lowered)
    }
    /// Arms such as `on 0 -> ...` over an int or bool.
    fn literal_patterns<T>(
        ty: Ty,
        subject: usize,
        arms: &[Arm<T>],
    ) -> Result<Vec<Lowered<'_, T>>, String> {
        if !matches!(ty, Ty::Int | Ty::Bool) {
            return Err(error("E_TYPE: match requires an enum, int or bool value"));
        }
        let mut seen = HashSet::new();
        let mut lowered = Vec::new();
        for (position, (pattern, body)) in arms.iter().enumerate() {
            let guard = pattern.guard.as_ref();
            if pattern.alias.is_some() || !matches!(pattern.payload, PatternPayload::None) {
                return Err(error("E_TYPE: a literal pattern binds nothing"));
            }
            if pattern.path.as_slice() == ["_"] {
                if position + 1 != arms.len() || guard.is_some() {
                    return Err(error("the arm `on _` must come last and binds nothing"));
                }
                if ty == Ty::Bool && seen.len() == 2 {
                    return Err(error("the arm `on _` can never run"));
                }
                lowered.push((Value::Int(1), vec![], None, body));
                return Ok(lowered);
            }
            let value = match (pattern.literal, ty) {
                (Some(Literal::Int(value)), Ty::Int) => value,
                (Some(Literal::Bool(value)), Ty::Bool) => i64::from(value),
                _ => return Err(error("E_TYPE: pattern does not match the value's type")),
            };
            if seen.contains(&value) || guard.is_none() && !seen.insert(value) {
                return Err(error("E_DUPLICATE: duplicate match arm"));
            }
            let test = Value::Binary(
                Binary::Eq,
                Box::new(Value::Local(subject)),
                Box::new(Value::Int(value)),
            );
            lowered.push((test, vec![], guard, body));
        }
        if ty != Ty::Bool || seen.len() != 2 {
            return Err(error("E_EXHAUSTIVE: match needs an `on _` arm"));
        }
        Ok(lowered)
    }
    /// The arm's test followed by its guard, which sees the arm's bindings.
    fn guarded(
        &mut self,
        scope: &Scope,
        test: Value,
        bindings: &[(Ty, &str, Value)],
        guard: Option<&Expr>,
    ) -> Result<Value, String> {
        let Some(guard) = guard else {
            return Ok(test);
        };
        if !Self::guard_expression_allowed(guard) {
            return Err(error("a match guard compares values without calls"));
        }
        let mut arm = scope.clone();
        let code = self.bind_pattern(&mut arm, bindings)?;
        let guard = self.expression(&mut arm, guard)?.expect(Ty::Bool, false)?;
        Ok(Value::Choose(
            Box::new(test),
            Box::new(Value::Block(code, Box::new(guard))),
            Box::new(Value::Int(0)),
        ))
    }
    fn bind_pattern(
        &mut self,
        arm: &mut Scope,
        bindings: &[(Ty, &str, Value)],
    ) -> Result<Vec<Instruction>, String> {
        let mut code = Vec::new();
        for (ty, name, value) in bindings {
            if *name != "_" {
                let index = self.bind(
                    arm,
                    (*name).to_owned(),
                    *ty,
                    Access::Copy,
                    BindingFlavor::Read,
                    None,
                )?;
                code.push(Instruction::Let(index, value.clone()));
            }
        }
        Ok(code)
    }
    pub(super) fn enum_match(
        &mut self,
        scope: &mut Scope,
        target: &Expr,
        arms: &[Arm<Vec<Stmt>>],
    ) -> Result<(Vec<Instruction>, bool), String> {
        let subject = self.expression(scope, target)?;
        self.enum_match_value(scope, subject, arms)
    }
    pub(super) fn enum_match_value(
        &mut self,
        scope: &mut Scope,
        subject: TypedValue,
        arms: &[Arm<Vec<Stmt>>],
    ) -> Result<(Vec<Instruction>, bool), String> {
        let ty = subject.ty;
        let local = self.hidden_local(ty)?;
        let mut lowered = Vec::new();
        for (test, bindings, guard, body) in self.enum_patterns(ty, local, arms)? {
            let condition = self.guarded(scope, test, &bindings, guard)?;
            lowered.push((condition, bindings, body.as_slice()));
        }
        self.exclusive_arms(scope, vec![Instruction::Let(local, subject.value)], lowered)
    }
    pub(super) fn enum_value_match(
        &mut self,
        scope: &mut Scope,
        target: &Expr,
        arms: &[Arm<Expr>],
        expected: Option<Ty>,
    ) -> Result<TypedValue, String> {
        let subject = self.expression(scope, target)?;
        let local = self.hidden_local(subject.ty)?;
        let mut result = expected;
        let mut lowered = Vec::new();
        let mut moved = scope.clone();
        let taken = self.state_taken.clone();
        for (test, bindings, guard, body) in self.enum_patterns(subject.ty, local, arms)? {
            let condition = self.guarded(scope, test, &bindings, guard)?;
            let mut arm = scope.clone();
            let code = self.bind_pattern(&mut arm, &bindings)?;
            let value = self.expression_expected(&mut arm, body, result)?;
            if self.state_taken != taken {
                return Err(error("critical state take inside a match expression"));
            }
            if value.ty == Ty::Void || result.is_some_and(|ty| ty != value.ty) {
                return Err(error("E_TYPE: match arms have different types"));
            }
            result = Some(value.ty);
            let value = value.expect(value_type(result), value_type(result).owner())?;
            let value = if code.is_empty() {
                value
            } else {
                Value::Block(code, Box::new(value))
            };
            Self::check_request_join(scope, &moved, &arm)?;
            Self::merge_moves(&mut moved, &arm);
            lowered.push((condition, value));
        }
        Self::merge_moves(scope, &moved);
        let ty = value_type(result);
        // Only the selected arm runs, so an arm may read state or send.
        let chosen = self.bind(
            &mut Scope::new(),
            format!("$match{}", self.locals),
            ty,
            if ty.owner() {
                Access::Own
            } else {
                Access::Copy
            },
            BindingFlavor::Read,
            None,
        )?;
        // Every variant is covered, so the last arm needs no test.
        let (_, last) = lowered
            .pop()
            .ok_or_else(|| error("match requires an arm"))?;
        let chain = lowered.into_iter().rev().fold(
            Instruction::Let(chosen, last),
            |rest, (test, value)| {
                Instruction::If(test, vec![Instruction::Let(chosen, value)], vec![rest])
            },
        );
        let value = Value::Block(
            vec![Instruction::Let(local, subject.value), chain],
            Box::new(Value::Local(chosen)),
        );
        Ok(if ty.owner() {
            TypedValue::owned(ty, value)
        } else {
            TypedValue::plain(ty, value)
        })
    }
}
fn value_type(ty: Option<Ty>) -> Ty {
    ty.expect("checked arm type")
}
