//! General actors: `receive(ActorMail<T>)` with one-way `send`. Every receive,
//! start hook and tear_down hook is compiled as a resumable task that the
//! runtime runs on the owning actor's lane, with its frame in that actor's
//! memory. State is reached only through critical loans.
use super::*;

pub struct MailActorSignature {
    pub messages: Vec<Ty>,
    pub init_types: Vec<Ty>,
    pub state_kinds: Vec<u64>,
    /// First runtime cell of each state field; an enum takes several.
    state_cells: Vec<usize>,
    pub(super) message_layouts: Vec<ActorValueLayout>,
    pub(super) init_layouts: Vec<ActorValueLayout>,
    mail_name: String,
    /// Initial state in declaration order, then a second start hook when the
    /// actor declares both init(...) and on_start().
    defaults: Vec<Option<Expr>>,
    on_start: Option<(RawFunction, (bool, bool))>,
    /// The start hook is `init`, which a restart does not run again.
    init_once: bool,
    /// Methods are ordinary functions, checked even when nothing calls them.
    methods: HashMap<usize, (bool, bool)>,
}
/// The actor's types written out by name. Class and enum numbers are private to
/// one compiled module, so this text is what tells a separately compiled
/// version of the actor that it has the same messages, arguments and state.
pub struct MailActorContract {
    pub messages: String,
    pub init: String,
    pub state: String,
}
/// One descriptor of the compiled general actor table. Hooks index `tasks`.
pub struct MailActorProgram {
    pub name: String,
    pub serial: bool,
    pub messages: Vec<ActorValueLayout>,
    pub init: Vec<ActorValueLayout>,
    pub state_kinds: Vec<u64>,
    pub contract: MailActorContract,
    pub start: usize,
    pub receive: usize,
    pub tear_down: Option<usize>,
}

impl RawActor {
    /// `ActorMail<String>` is also the older HTTP claim ticket, so a graph
    /// that uses HTTP keeps that meaning.
    pub(super) fn is_mail(&self, http_graph: bool) -> bool {
        let [message] = self.receive.params.as_slice() else {
            return false;
        };
        let [payload] = message.ty.args.as_slice() else {
            return false;
        };
        self.contract.is_none()
            && self.pipe_contract.is_none()
            && !self.unary
            && message.ty.name.as_slice() == ["ActorMail"]
            && payload.name.as_slice() != ["HttpRequest"]
            && !(http_graph && payload.name.as_slice() == ["String"])
    }
}

impl Parser {
    /// `s.count += n;` or `s.count = n;` on the open critical loan `s`.
    pub(super) fn guard_assignment(&mut self) -> Result<Option<Stmt>, String> {
        let token = |at: usize| self.tokens.get(at).map_or("", String::as_str);
        if self.guard_binding.as_deref() != Some(self.peek()) || token(self.at + 1) != "." {
            return Ok(None);
        }
        let operator = match token(self.at + 3) {
            "=" => None,
            op @ ("+" | "-" | "*" | "/") if token(self.at + 4) == "=" => Some(op.to_owned()),
            _ => return Ok(None),
        };
        let binding = self.name()?;
        self.need(".")?;
        let target = Expr::Member(Box::new(Expr::Name(binding)), self.name()?);
        if operator.is_some() {
            self.at += 1;
        }
        self.need("=")?;
        let value = self.expr(0, 0)?;
        self.need(";")?;
        let value = match operator {
            Some(op) => Expr::Binary(op, Box::new(target.clone()), Box::new(value)),
            None => value,
        };
        Ok(Some(Stmt::Set(target, value)))
    }
    /// `mtd (mut self: Actor) name(...)`, `(self: Actor)` or `(Actor self)`.
    pub(super) fn actor_method(&mut self) -> Result<(String, RawFunction, (bool, bool)), String> {
        self.need("(")?;
        let mutable = self.eat("mut");
        let actor = if self.eat("self") {
            self.need(":")?;
            self.name()?
        } else {
            let actor = self.name()?;
            self.need("self")?;
            actor
        };
        self.need(")")?;
        let name = self.name()?;
        let (params, _) = self.parameters(false)?;
        if !self.eat(":") {
            self.need("->")?;
        }
        let result = self.ty(0)?;
        // Without a clause the receiver decides: `mut self` may write.
        let effects = if self.peek() == "using" {
            self.actor_effects()?
        } else {
            (true, mutable)
        };
        if effects.1 && !mutable {
            return Err(error("E_STATE: `using state.write` requires `mut self`"));
        }
        self.need("{")?;
        let body = self.statements(&["}"], 0)?;
        self.need("}")?;
        Ok((
            actor,
            actor_function(name, false, params, result, body),
            effects,
        ))
    }
    pub(super) fn actor_field(&mut self, attached: bool) -> Result<RawField, String> {
        let mutable = if self.eat("let") {
            true
        } else {
            self.need("val")?;
            false
        };
        let ty = self.ty(0)?;
        let name = self.name()?;
        // An attached state block may write `let int count: 0;`.
        let init = if self.eat("=") || (attached && self.eat(":")) {
            Some(self.expr(0, 0)?)
        } else {
            None
        };
        self.need(";")?;
        Ok(RawField {
            name,
            ty,
            public: false,
            mutable,
            writable_ref: false,
            init,
        })
    }
}
pub(super) fn actor_function(
    name: String,
    suspends: bool,
    params: Vec<Parameter>,
    result: TypeSyntax,
    body: Vec<Stmt>,
) -> RawFunction {
    RawFunction {
        name,
        type_parameter: None,
        lifetimes: Vec::new(),
        public: false,
        receiver_mut: false,
        routine: false,
        suspends,
        static_method: false,
        params,
        result,
        body,
    }
}
pub(super) fn void_type() -> TypeSyntax {
    TypeSyntax {
        name: vec!["void".into()],
        args: vec![],
        lifetime: None,
    }
}
pub(super) fn add_actor_field(fields: &mut Vec<RawField>, field: RawField) -> Result<(), String> {
    if fields.len() == MAX_FIELDS || fields.iter().any(|known| known.name == field.name) {
        return Err(error("duplicate or excessive actor state field"));
    }
    fields.push(field);
    Ok(())
}
pub(super) fn add_actor_member(
    members: &mut Vec<(RawFunction, (bool, bool))>,
    member: RawFunction,
    effects: (bool, bool),
) -> Result<(), String> {
    if members
        .iter()
        .any(|(known, _)| known.name == member.name && known.params.len() == member.params.len())
    {
        return Err(error("E_DUPLICATE: duplicate actor member"));
    }
    members.push((member, effects));
    Ok(())
}
/// Fields a hook assigns on every path: direct assignments at the top level
/// of a critical-write loan that itself runs unconditionally.
fn assigned_fields(body: &[Stmt], fields: &mut HashSet<String>) {
    for statement in body {
        let (Stmt::Eval(guard) | Stmt::Let(_, _, guard, _)) = statement else {
            continue;
        };
        let Expr::StateGuard(true, binding, body, _) = guard else {
            continue;
        };
        for statement in body {
            if let Stmt::Set(Expr::Member(receiver, name), _) = statement
                && matches!(receiver.as_ref(), Expr::Name(slot) if slot == binding)
            {
                fields.insert(name.clone());
            }
        }
    }
}

impl Declarations {
    pub(super) fn is_mail_actor(&self, actor: usize) -> bool {
        self.mail_actors.contains(&actor)
    }
    fn mail(&self, actor: usize) -> Option<&MailActorSignature> {
        self.actors.get(actor)?.mail.as_ref()
    }
    pub(super) fn register_mail_actor(
        &mut self,
        unit: usize,
        name: String,
        actor: RawActor,
    ) -> Result<(), String> {
        let id = self.actors.len();
        let mut receive = actor.receive;
        let message = receive.params.pop().expect("classified mail parameter");
        if receive.result.name.as_slice() != ["void"] {
            return Err(error("E_TYPE: actor receive returns void"));
        }
        let payload = self.resolve_type(unit, &message.ty.args[0])?;
        let messages = self.union_members(payload);
        if messages.iter().any(|ty| {
            !matches!(
                ty,
                Ty::Int | Ty::Bool | Ty::Text | Ty::Class(_) | Ty::Enum(_) | Ty::Data(_)
            )
        }) {
            return Err(error("E_TYPE: unsupported ActorMail payload"));
        }
        let layouts = |types: &[Ty]| {
            types
                .iter()
                .map(|ty| self.actor_value_layout(*ty))
                .collect::<Result<Vec<_>, _>>()
        };
        let message_layouts = layouts(&messages)?;
        let init_once = actor.init_written;
        if let Some((init, _)) = actor.init.as_ref().filter(|_| init_once)
            && init.suspends
        {
            return Err(error("E_STATE: init cannot suspend"));
        }
        let (first, on_start) = match (actor.init, actor.on_start) {
            (Some(init), started) => (init, started),
            (None, Some(started)) => (started, None),
            (None, None) => (
                (
                    actor_function(String::new(), false, vec![], void_type(), vec![]),
                    (false, false),
                ),
                None,
            ),
        };
        let init_types = first
            .0
            .params
            .iter()
            .map(|param| self.resolve_type(unit, &param.ty))
            .collect::<Result<Vec<_>, _>>()?;
        let init_layouts = layouts(&init_types)?;
        let mut assigned = HashSet::new();
        assigned_fields(&first.0.body, &mut assigned);
        if let Some((second, _)) = &on_start {
            if !second.params.is_empty() || second.result.name.as_slice() != ["void"] {
                return Err(error("actor on_start must be void without parameters"));
            }
            assigned_fields(&second.body, &mut assigned);
        }
        let (mut fields, mut defaults) = (vec![], vec![]);
        let (mut state_kinds, mut state_cells) = (vec![], vec![]);
        for field in actor.fields {
            let ty = self.resolve_type(unit, &field.ty)?;
            state_cells.push(state_kinds.len());
            if let Some(cells) = self.enum_cells(ty) {
                state_kinds.extend(
                    cells
                        .iter()
                        .map(|kind| if *kind == Ty::Text { 3 } else { 1 }),
                );
            } else {
                state_kinds.push(match ty {
                    Ty::Int => 1,
                    Ty::ActorRef(target) if self.is_mail_actor(target) => 1,
                    Ty::Bool => 2,
                    Ty::Text => 3,
                    _ => {
                        return Err(error(
                            "E_STATE: actor state fields are int, bool, String, enum or ActorRef",
                        ));
                    }
                });
            }
            if self.target_message(ty).is_some() && (field.mutable || field.init.is_some()) {
                return Err(error(
                    "E_STATE: an ActorTargets field is `val` and set by init",
                ));
            }
            if field.init.is_none() && !assigned.contains(&field.name) {
                return Err(error(format!(
                    "E_INIT: actor state {} has no initial value and the start hook does not always assign it",
                    field.name
                )));
            }
            fields.push(ActorStateField {
                name: field.name,
                ty,
                // An immutable field without a value is written once, by the start hook.
                mutable: field.mutable,
                initial: Value::Int(0),
                has_initial: field.init.is_some(),
            });
            defaults.push(field.init);
        }
        let mut register = |mut function: RawFunction, name: String| -> Result<usize, String> {
            let index = self.functions.len();
            function.name = name;
            self.register_function(unit, None, function)?;
            let signature = &mut self.functions[index];
            if signature.result != Ty::Void {
                return Err(error("E_TYPE: actor hooks return void"));
            }
            signature.actor = Some(id);
            Ok(index)
        };
        let mut start = first.0;
        start.suspends |= on_start.as_ref().is_some_and(|(hook, _)| hook.suspends);
        let init = register(start, format!("$actor_init_{id}"))?;
        let function = register(receive, format!("$actor_{id}"))?;
        let (retire, retire_effects) = match actor.retire {
            Some((hook, _)) if !hook.params.is_empty() => {
                return Err(error("actor tear_down signature"));
            }
            Some((hook, effects)) => (
                Some(register(hook, format!("$actor_retire_{id}"))?),
                effects,
            ),
            None => (None, (false, false)),
        };
        let mut methods = HashMap::new();
        for (method, effects) in &actor.members {
            let index = self.functions.len();
            let mut method = method.clone();
            method.name = method_name(id, &method.name);
            self.register_function(unit, None, method)?;
            self.functions[index].actor = Some(id);
            methods.insert(index, *effects);
        }
        self.actors.push(ActorSignature {
            name,
            generic: None,
            pipe: None,
            mail: Some(MailActorSignature {
                messages,
                init_types,
                state_kinds,
                state_cells,
                message_layouts,
                init_layouts,
                mail_name: message.name,
                defaults,
                on_start,
                init_once,
                methods,
            }),
            isolated: actor.isolated,
            serial: actor.serial,
            unary: false,
            function,
            fields,
            init: Some(init),
            retire,
            retire_effects,
            receive_effects: actor.receive_effects,
            init_effects: first.1,
            members: actor.members,
        });
        Ok(())
    }
}

fn method_name(actor: usize, name: &str) -> String {
    format!("$actor_member_{actor}_{name}")
}
impl Declarations {
    /// Declared state effects when `function` is a general actor's method.
    pub(super) fn mail_method_effects(&self, function: usize) -> Option<(bool, bool)> {
        let mail = self.mail(self.functions[function].actor?)?;
        mail.methods.get(&function).copied()
    }
}
impl Checker<'_> {
    /// The function behind `name(...)` or `self.name(...)` in a general actor.
    pub(super) fn mail_method_callee(
        &self,
        callee: &Expr,
        arity: usize,
    ) -> Result<Option<Expr>, String> {
        let name = match callee {
            Expr::Name(name) => name,
            Expr::Member(receiver, name) if matches!(receiver.as_ref(), Expr::Name(alias) if alias == "self") => {
                name
            }
            _ => return Ok(None),
        };
        let Some(mail) = self.mail_actor() else {
            return Ok(None);
        };
        let target = method_name(self.signature.actor.expect("mail actor"), name);
        if !mail.methods.keys().any(|index| {
            let method = &self.declarations.functions[*index];
            method.name == target && method.params.len() == arity
        }) {
            return Ok(None);
        }
        if self.state_guard.is_some() {
            return Err(error("E_STATE: actor method inside a critical state loan"));
        }
        Ok(Some(Expr::Name(target)))
    }
    pub(super) fn mail_actor(&self) -> Option<&MailActorSignature> {
        let actor = self.signature.actor?;
        self.declarations.mail(actor)
    }
    /// Lowers one hook to a task. Its captures are the runtime's delivery:
    /// payload, sequence and message ordinal for a receive, or init arguments.
    pub(super) fn mail_callback(&mut self, scope: &mut Scope) -> Result<TaskSignature, String> {
        let actor = self.signature.actor.expect("mail actor hook");
        let declared = &self.declarations.actors[actor];
        let mail = declared.mail.as_ref().expect("mail actor hook");
        let start = self.signature.name.starts_with("$actor_init_");
        let mut captures = Vec::new();
        let mut code = Vec::new();
        let once = start && mail.init_once;
        self.uses_cli = true;
        self.uses_text = true;
        self.uses_arrays = true;
        if self.signature.name == format!("$actor_{actor}") {
            self.bind(
                scope,
                mail.mail_name.clone(),
                Ty::MailToken,
                Access::Copy,
                BindingFlavor::Read,
                None,
            )?;
            self.local_types[0] = match mail.messages.as_slice() {
                [message] => *message,
                _ => Ty::Int,
            };
            self.local_types.extend([Ty::Int, Ty::Int]);
            self.locals += 2;
            captures.extend((0..3).map(|index| (index, self.local_types[index])));
        } else if start {
            captures.extend(mail.init_types.iter().copied().enumerate());
            for (index, (initial, field)) in mail.defaults.iter().zip(&declared.fields).enumerate()
            {
                if let Some(initial) = initial {
                    let value = self
                        .expression_expected(&mut Scope::new(), initial, Some(field.ty))?
                        .expect(field.ty, false)?;
                    let write = self.mail_state_write(actor, index, field.ty, value)?;
                    code.push(Instruction::Eval(write));
                }
            }
        }
        let mut body = self.signature.body.as_slice();
        let on_start = if start { mail.on_start.as_ref() } else { None };
        if on_start.is_some()
            && let [first @ .., Stmt::Return(None)] = body
        {
            body = first;
        }
        // A restart keeps its stored state: it skips the defaults and `init`.
        let suspends = self.member_suspends;
        if once {
            self.in_init = true;
            self.member_suspends = Some(false);
        } else if start {
            code = self.unless_restarted(code);
        }
        let (statements, mut returned) = self
            .statements(scope, body)
            .map_err(|failure| format!("{failure} in callable {}", self.signature.name))?;
        self.in_init = false;
        self.member_suspends = suspends;
        code.extend(statements);
        if once {
            if on_start.is_none() && !returned {
                code.push(Instruction::Return(None));
            }
            let first = self.unless_restarted(code);
            code = first;
            returned = false;
        }
        Self::require_consumed_try_writes(scope, 0)?;
        if let Some((hook, effects)) = on_start {
            if returned || contains_return(body) {
                return Err(error("actor init before on_start cannot return early"));
            }
            self.member_effects = Some(*effects);
            let mut hook_scope = Scope::new();
            let (statements, ended) = self
                .statements(&mut hook_scope, &hook.body)
                .map_err(|failure| format!("{failure} in actor on_start"))?;
            self.member_effects = None;
            code.extend(statements);
            Self::require_consumed_try_writes(&hook_scope, 0)?;
            returned = ended;
        }
        if !returned {
            code.push(Instruction::Return(None));
        }
        Ok(TaskSignature {
            function: Function {
                routine: false,
                suspends: true,
                spawns_tasks: false,
                actor: Some(actor),
                result: Ty::Void,
                parameters: 0,
                locals: self.locals,
                local_types: self.local_types.clone(),
                body: code,
            },
            captures,
            layout: Some(self.declarations.actor_value_layout(Ty::Void)?),
        })
    }
    fn unless_restarted(&mut self, code: Vec<Instruction>) -> Vec<Instruction> {
        if code.is_empty() {
            return code;
        }
        let restarted = self
            .cli_value(
                Ty::Bool,
                CliOp::MailRestarted(self.mail_actor().is_some_and(|mail| mail.init_once)),
                vec![],
            )
            .value;
        vec![Instruction::If(restarted, vec![], code)]
    }
    /// `mail.value` and `mail.sequence`; the token itself is not a value.
    pub(super) fn mail_member(
        &mut self,
        scope: &Scope,
        receiver: &Expr,
        name: &str,
    ) -> Result<Option<TypedValue>, String> {
        let Expr::Name(local) = receiver else {
            return Ok(None);
        };
        if scope.get(local).is_none_or(|b| b.ty != Ty::MailToken) {
            return Ok(None);
        }
        let mail = self.mail_actor().expect("mail token outside its actor");
        match name {
            "value" => {
                let ty = match mail.messages.as_slice() {
                    [message] => *message,
                    members => self.union_type(members),
                };
                let mut value = TypedValue::borrowed(ty, Value::Local(0));
                if ty.owner() {
                    self.temporary_loans.insert(0);
                    value.root = Some(0);
                    value.place = Some(0);
                }
                Ok(Some(value))
            }
            "sequence" => Ok(Some(TypedValue::plain(Ty::Int, Value::Local(1)))),
            _ => Err(error("ActorMail exposes value and sequence")),
        }
    }
    fn union_type(&self, members: &[Ty]) -> Ty {
        let types = self.declarations.union_types.borrow();
        Ty::Union(
            types
                .iter()
                .position(|known| known == members)
                .expect("resolved mail union"),
        )
    }
    pub(super) fn mail_match(
        &mut self,
        scope: &mut Scope,
        target: &Expr,
        arms: &[(TypeSyntax, String, Vec<Stmt>)],
    ) -> Result<(Vec<Instruction>, bool), String> {
        let receiver = self.expression(scope, target)?;
        let Ty::Union(union) = receiver.ty else {
            return Err(error("E_TYPE: type match requires union mail"));
        };
        let members = self.declarations.union_types.borrow()[union].clone();
        if arms.len() != members.len() {
            return Err(error("nonexhaustive actor message match"));
        }
        let mut lowered = Vec::new();
        let mut seen = HashSet::new();
        for (ty, name, body) in arms {
            let ty = self.declarations.resolve_type(self.signature.unit, ty)?;
            let ordinal = members
                .iter()
                .position(|member| *member == ty)
                .ok_or_else(|| error("unknown actor message arm"))?;
            if !seen.insert(ordinal) {
                return Err(error("duplicate actor message arm"));
            }
            lowered.push((
                Value::Binary(
                    Binary::Eq,
                    Box::new(Value::Local(2)),
                    Box::new(Value::Int(ordinal as i64)),
                ),
                vec![(ty, name.as_str(), Value::Local(0))],
                body.as_slice(),
            ));
        }
        self.exclusive_arms(scope, vec![], lowered)
    }
    /// `do match result over on Ok(v) -> {...} on Err(e) -> {...} end`.
    pub(super) fn result_match(
        &mut self,
        scope: &mut Scope,
        target: &Expr,
        arms: &[(i64, Option<String>, Vec<Stmt>)],
    ) -> Result<(Vec<Instruction>, bool), String> {
        let receipt = if let Expr::Name(name) = target {
            self.consume(scope, name)?
        } else {
            self.expression(scope, target)?
        };
        if matches!(receipt.ty, Ty::Enum(_) | Ty::Data(_)) {
            return self.outcome_enum(scope, receipt, arms);
        }
        let [(first, _, _), (second, _, _)] = arms else {
            return Err(error("result match requires one Ok arm and one Err arm"));
        };
        if !matches!(receipt.ty, Ty::Result(_)) || receipt.access != Access::Own || first == second
        {
            return Err(error("result match requires an owned Result"));
        }
        let schema = Declarations::sum_schema(receipt.ty).expect("Result schema");
        let local = self.bind(
            &mut scope.clone(),
            format!("$result{}", self.locals),
            receipt.ty,
            Access::Own,
            BindingFlavor::Read,
            None,
        )?;
        let mut lowered = Vec::new();
        for (tag, name, body) in arms {
            let tag = i64::from(*tag == RESULT_OK);
            lowered.push((
                Value::SumTest(schema, tag, Box::new(Value::Local(local))),
                vec![(
                    self.declarations.sum_payload(receipt.ty, tag == 1)?,
                    name.as_deref().unwrap_or("_"),
                    Value::SumUnwrap(schema, tag, Box::new(Value::Local(local))),
                )],
                body.as_slice(),
            ));
        }
        self.exclusive_arms(scope, vec![Instruction::Let(local, receipt.value)], lowered)
    }
    /// Lowers arms of which exactly one runs, joining ownership after them.
    #[allow(clippy::type_complexity)]
    pub(super) fn exclusive_arms(
        &mut self,
        scope: &mut Scope,
        mut code: Vec<Instruction>,
        arms: Vec<(Value, Vec<(Ty, &str, Value)>, &[Stmt])>,
    ) -> Result<(Vec<Instruction>, bool), String> {
        self.uses_text = true;
        let mut chain = vec![Instruction::Panic(Value::Text("invalid match tag".into()))];
        let mut all_return = true;
        let mut continuing: Option<Scope> = None;
        let mut moved = scope.clone();
        for (condition, bindings, body) in arms.into_iter().rev() {
            let mut arm_scope = scope.clone();
            let mut selected = Vec::new();
            for (ty, name, value) in bindings {
                if name == "_" || ty == Ty::Void {
                    continue;
                }
                let index = self.bind(
                    &mut arm_scope,
                    name.to_owned(),
                    ty,
                    if ty.owner() {
                        Access::Read
                    } else {
                        Access::Copy
                    },
                    BindingFlavor::Read,
                    None,
                )?;
                selected.push(Instruction::Let(index, value));
            }
            let taken = self.state_taken.clone();
            let (body, returned) = self.statements(&mut arm_scope, body)?;
            if !returned && self.state_taken != taken {
                return Err(error(
                    "critical state take must agree on every continuing branch",
                ));
            }
            self.state_taken = taken;
            selected.extend(body);
            all_return &= returned;
            if !returned {
                if let Some(previous) = &continuing {
                    Self::check_request_join(scope, previous, &arm_scope)?;
                }
                Self::merge_moves(&mut moved, &arm_scope);
                continuing = Some(arm_scope);
            }
            chain = vec![Instruction::If(condition, selected, chain)];
        }
        Self::merge_moves(scope, &moved);
        code.extend(chain);
        Ok((code, all_return))
    }
    /// The actor timer counts milliseconds, so a finer duration rounds up.
    pub(super) fn mail_sleep(&mut self, nanoseconds: i64) -> TypedValue {
        self.uses_nio = true;
        self.cli_value(
            Ty::NioFuture(NioOp::Sleep),
            CliOp::Nio(NioOp::Sleep),
            vec![Value::Int((nanoseconds + 999_999) / 1_000_000)],
        )
    }
    pub(super) fn mail_state_read(&mut self, index: usize, ty: Ty) -> TypedValue {
        let actor = self.signature.actor.expect("mail actor state");
        let first = self
            .declarations
            .mail(actor)
            .expect("mail actor")
            .state_cells[index];
        if let Ty::Data(id) = ty {
            self.uses_cli = true;
            let count = self.declarations.enum_cells(ty).map_or(0, <[Ty]>::len);
            let cells = (0..count)
                .map(|at| Value::Cli(CliOp::MailStateGet(first + at), vec![]))
                .collect();
            return TypedValue::plain(ty, Value::Product(Declarations::enum_schema(id), cells));
        }
        self.cli_value(ty, CliOp::MailStateGet(first), vec![])
    }
    /// A start hook assigns a `val` field without an initial value once.
    pub(super) fn initializes_state(&mut self, index: usize) -> Result<bool, String> {
        let Some(actor) = self.signature.actor.filter(|_| self.mail_actor().is_some()) else {
            return Ok(false);
        };
        let field = &self.declarations.actors[actor].fields[index];
        let once = self.mail_actor().is_some_and(|mail| mail.init_once);
        if field.has_initial
            || !self.signature.name.starts_with("$actor_init_")
            || once && !self.in_init
        {
            return Ok(false);
        }
        if !self.state_initialized.insert(index) {
            return Err(error(format!("E_STATE: {} is assigned twice", field.name)));
        }
        Ok(true)
    }
    pub(super) fn mail_state_write(
        &mut self,
        actor: usize,
        index: usize,
        ty: Ty,
        value: Value,
    ) -> Result<Value, String> {
        self.uses_cli = true;
        let first = self
            .declarations
            .mail(actor)
            .expect("mail actor")
            .state_cells[index];
        let set = |at: usize, value| Value::Cli(CliOp::MailStateSet(first + at), vec![value]);
        if !matches!(ty, Ty::Data(_)) {
            return Ok(set(0, value));
        }
        let (local, cells) = self.enum_projection(ty)?;
        let mut writes: Vec<Value> = cells
            .into_iter()
            .enumerate()
            .map(|(at, v)| set(at, v))
            .collect();
        let last = writes.pop().expect("enum cell");
        let mut code = vec![Instruction::Let(local, value)];
        code.extend(writes.into_iter().map(Instruction::Eval));
        Ok(Value::Block(code, Box::new(last)))
    }
    pub(super) fn mail_spawn(
        &mut self,
        scope: &mut Scope,
        id: usize,
        args: &[Expr],
        capacity: Option<i64>,
        selection: SupervisorSelection,
    ) -> Result<TypedValue, String> {
        if self.state_guard.is_some() {
            return Err(error("E_STATE: spawn inside a critical state loan"));
        }
        if capacity.is_some() {
            return Err(error(
                "mailbox resource policy not supported on general actors",
            ));
        }
        let operands = self.mail_init_operands(scope, id, args)?;
        let ordinal = self.declarations.mail_index(id);
        Ok(self.cli_value(
            Ty::ActorRef(id),
            CliOp::MailSpawn(ordinal, selection),
            operands,
        ))
    }
    /// The arguments of `init`, evaluated in order.
    pub(super) fn mail_init_operands(
        &mut self,
        scope: &mut Scope,
        id: usize,
        args: &[Expr],
    ) -> Result<Vec<Value>, String> {
        let types = self.declarations.mail_init_types(id)?;
        if args.len() != types.len() {
            return Err(error("E_TYPE: actor init arity"));
        }
        // Values cross heaps through the array accessors of the caller.
        self.uses_arrays = true;
        let mut operands = Vec::new();
        for (arg, ty) in args.iter().zip(types) {
            operands.push(
                self.expression_expected(scope, arg, Some(ty))?
                    .expect(ty, ty.owner())?,
            );
        }
        Ok(operands)
    }
    pub(super) fn mail_method(
        &mut self,
        scope: &mut Scope,
        actor: usize,
        receiver: Value,
        name: &str,
        args: &[Expr],
    ) -> Result<TypedValue, String> {
        if self.state_guard.is_some() {
            return Err(error(
                "E_STATE: actor operation inside a critical state loan",
            ));
        }
        match (name, args) {
            ("send", [message]) => {
                if self.in_init {
                    return Err(error("E_STATE: init cannot send"));
                }
                self.uses_arrays = true;
                let messages = self
                    .declarations
                    .mail(actor)
                    .expect("mail actor")
                    .messages
                    .clone();
                let (ordinal, value) = if let [ty] = messages.as_slice() {
                    (0, self.expression_expected(scope, message, Some(*ty))?)
                } else {
                    let value = self.expression(scope, message)?;
                    let ordinal = messages
                        .iter()
                        .position(|ty| *ty == value.ty)
                        .ok_or_else(|| error("E_TYPE: message outside the actor's mail type"))?;
                    (ordinal, value)
                };
                let ty = messages[ordinal];
                let value = value
                    .expect(ty, ty.owner())
                    .map_err(|failure| format!("{failure} (E_TYPE: actor message)"))?;
                let result = self.declarations.result_type(Ty::SendAck, Ty::SendError);
                let schema = Declarations::sum_schema(result).expect("Result schema");
                Ok(self.cli_value(
                    result,
                    CliOp::MailSend(ordinal, schema),
                    vec![receiver, value],
                ))
            }
            ("get_done", []) => Ok(TypedValue::owned(Ty::DoneFuture, receiver)),
            ("get_ready", []) => Ok(TypedValue::owned(Ty::SpawnFuture(actor), receiver)),
            ("send" | "get_done" | "get_ready", _) => Err(error("E_TYPE: ActorRef method arity")),
            _ => Err(error(
                "E_PRIVATE: ActorRef exposes send, get_ready and get_done only",
            )),
        }
    }
}
impl Declarations {
    /// Position in the compiled table of general actors.
    pub(super) fn mail_index(&self, id: usize) -> usize {
        (0..id).filter(|actor| self.is_mail_actor(*actor)).count()
    }
    /// Position of `message` in an actor's mail type.
    pub(super) fn mail_ordinal(&self, actor: usize, message: Ty) -> Option<usize> {
        self.mail(actor)?
            .messages
            .iter()
            .position(|ty| *ty == message)
    }
    fn mail_init_types(&self, id: usize) -> Result<Vec<Ty>, String> {
        Ok(self
            .mail(id)
            .ok_or_else(|| error("actor spawn contract"))?
            .init_types
            .clone())
    }
    fn mail_contract(
        &self,
        actor: &ActorSignature,
        mail: &MailActorSignature,
    ) -> MailActorContract {
        let list = |types: &[Ty]| {
            let types: Vec<_> = types.iter().map(|ty| self.contract_type(*ty)).collect();
            types.join(",")
        };
        let fields = actor.fields.iter().map(|field| {
            let binding = if field.mutable { "let" } else { "val" };
            format!("{binding} {}:{};", field.name, self.contract_type(field.ty))
        });
        MailActorContract {
            messages: list(&mail.messages),
            init: list(&mail.init_types),
            state: fields.collect(),
        }
    }
    /// A type by its full name and shape. Types here already have a transfer
    /// layout or are state fields, so they are finite.
    pub(super) fn contract_type(&self, ty: Ty) -> String {
        let named = |names: &HashMap<(usize, String), usize>, id: usize| {
            let found = names.iter().filter(|(_, value)| **value == id).min();
            found.map_or_else(String::new, |((unit, name), _)| {
                self.unit_name(*unit) + name
            })
        };
        match ty {
            Ty::Int => "int".into(),
            Ty::Bool => "bool".into(),
            Ty::Text => "String".into(),
            Ty::Bytes => "bytes".into(),
            Ty::Void => "void".into(),
            Ty::Array(id) => format!("[{}]", self.contract_type(self.array_element(id))),
            Ty::Option(id) => {
                let value = self.option_types.borrow()[id];
                format!("Option<{}>", self.contract_type(value))
            }
            Ty::Result(id) => {
                let (ok, err) = self.result_types.borrow()[id];
                format!(
                    "Result<{},{}>",
                    self.contract_type(ok),
                    self.contract_type(err)
                )
            }
            Ty::Channel(id) => {
                let value = self.channel_types.borrow()[id];
                format!("Channel<{}>", self.contract_type(value))
            }
            Ty::ActorRef(id) => format!("ActorRef<{}>", self.actors[id].name),
            Ty::Class(id) => {
                let fields = self.classes[id].fields.iter().map(|field| {
                    let binding = if field.mutable { "let" } else { "val" };
                    format!("{binding} {}:{};", field.name, self.contract_type(field.ty))
                });
                let fields: String = fields.collect();
                format!("class {}{{{fields}}}", named(&self.class_names, id))
            }
            Ty::Enum(id) | Ty::Data(id) => {
                let name = match self.target_message(ty) {
                    Some(message) => format!("ActorTargets<{}>", self.contract_type(message)),
                    None => named(&self.enum_names, id),
                };
                format!("enum {name}{{{}}}", self.enum_contract(id))
            }
            // Not a message, argument or state type. The text says so, and the
            // runtime refuses to upgrade an actor whose contract holds it.
            _ => "?".into(),
        }
    }
    fn unit_name(&self, unit: usize) -> String {
        let unit = &self.units[unit];
        let mut name = String::new();
        for part in [
            &unit.namespace,
            &unit.module.as_ref().map(|(module, _)| module.clone()),
        ] {
            if let Some(part) = part {
                name += part;
                name.push('.');
            }
        }
        name
    }
    pub(super) fn mail_programs(&self, tasks: &HashMap<usize, usize>) -> Vec<MailActorProgram> {
        self.actors
            .iter()
            .filter_map(|actor| {
                let mail = actor.mail.as_ref()?;
                Some(MailActorProgram {
                    name: actor.name.clone(),
                    serial: actor.serial,
                    messages: mail.message_layouts.clone(),
                    init: mail.init_layouts.clone(),
                    state_kinds: mail.state_kinds.clone(),
                    contract: self.mail_contract(actor, mail),
                    start: tasks[&actor.init.expect("start hook")],
                    receive: tasks[&actor.function],
                    tear_down: actor.retire.map(|hook| tasks[&hook]),
                })
            })
            .collect()
    }
}
pub const SEND_ERROR_SCHEMA: i64 = (1 << 25) + 9;
pub(super) const RESULT_OK: i64 = 11;
pub(super) const RESULT_ERR: i64 = 12;

fn contains_return(body: &[Stmt]) -> bool {
    body.iter().any(|statement| match statement {
        Stmt::Return(_) => true,
        Stmt::For(_, _, _, body) | Stmt::ForEach(_, _, body) | Stmt::Loop(body) => {
            contains_return(body)
        }
        Stmt::If(_, yes, no) | Stmt::Try(yes, _, no) => contains_return(yes) || contains_return(no),
        Stmt::ActorMatch(_, arms) => arms.iter().any(|(_, _, body)| contains_return(body)),
        Stmt::TryWriteMatch(_, arms) => arms.iter().any(|(_, _, body)| contains_return(body)),
        Stmt::EnumMatch(_, arms) => arms.iter().any(|(_, body)| contains_return(body)),
        _ => false,
    })
}
