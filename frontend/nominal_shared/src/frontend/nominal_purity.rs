//! Chapter 27 purity proof over the resolved source graph. Check the entire
//! value conditional before emission, including dead arms and resolved calls.
use super::*;
use std::collections::BTreeSet;

#[derive(Default)]
struct Effects<'a> {
    effect: Option<&'static str>,
    calls: BTreeSet<usize>,
    conditionals: Vec<&'a Value>,
}
impl<'a> Effects<'a> {
    fn mark(&mut self, operation: &'static str) {
        self.effect.get_or_insert(operation);
    }
    fn values(&mut self, values: &'a [Value]) {
        for value in values {
            self.value(value);
        }
    }
    fn statements(&mut self, code: &'a [Instruction]) {
        for statement in code {
            match statement {
                Instruction::Let(_, value) | Instruction::Eval(value) => self.value(value),
                Instruction::Set(_, value) => {
                    self.mark("local assignment");
                    self.value(value);
                }
                Instruction::SetField(_, _, _, receiver, value) => {
                    self.mark("field mutation");
                    self.value(receiver);
                    self.value(value);
                }
                Instruction::For(init, condition, step, body, _) => {
                    self.statements(init);
                    self.value(condition);
                    self.statements(body);
                    self.statements(step);
                }
                Instruction::ForEach(_, _, _, array, body) => {
                    self.value(array);
                    self.statements(body);
                }
                Instruction::Loop(body, _) => self.statements(body),
                Instruction::Break | Instruction::Continue => {}
                Instruction::Panic(value) | Instruction::Throw(value) => {
                    self.mark("explicit failure");
                    self.value(value);
                }
                Instruction::Try(body, _, catch) => {
                    self.statements(body);
                    self.statements(catch);
                }
                Instruction::Return(value) => {
                    if let Some(value) = value {
                        self.value(value);
                    }
                }
                Instruction::If(condition, yes, no) => {
                    self.value(condition);
                    self.statements(yes);
                    self.statements(no);
                }
            }
        }
    }
    fn value(&mut self, value: &'a Value) {
        match value {
            Value::Int(_) | Value::Text(_) | Value::Local(_) => {}
            Value::Unary(_, operand)
            | Value::Field(_, _, operand)
            | Value::TextField(_, _, operand)
            | Value::TextLength(operand)
            | Value::TextCodepoints(operand)
            | Value::TextFromCodepoints(_, operand)
            | Value::ArraySize(operand)
            | Value::SumTest(_, _, operand)
            | Value::SumUnwrap(_, _, operand)
            | Value::InterfaceCast(_, _, operand)
            | Value::ToText(_, operand) => self.value(operand),
            Value::Binary(_, left, right)
            | Value::StartsWith(left, right)
            | Value::ProductIndex(_, _, left, right)
            | Value::ArrayGet(left, right)
            | Value::ArrayGetCopy(_, left, right)
            | Value::SumUnwrapOr(_, left, right) => {
                self.value(left);
                self.value(right);
            }
            Value::Choose(condition, yes, no) => {
                self.conditionals.push(value);
                self.value(condition);
                self.value(yes);
                self.value(no);
            }
            Value::Replace(source, needle, replacement) => {
                self.value(source);
                self.value(needle);
                self.value(replacement);
            }
            Value::New(_, _, fields) | Value::ArrayNew(fields) | Value::Product(_, fields) => {
                self.values(fields);
            }
            Value::Call(function, args) | Value::CallOrdered(function, args, _) => {
                self.calls.insert(*function);
                self.values(args);
            }
            Value::InterfaceCall(_, targets, receiver, args) => {
                for (_, function) in targets {
                    self.calls.insert(*function);
                }
                if targets.is_empty() {
                    self.mark("unresolved interface dispatch");
                }
                self.value(receiver);
                self.values(args);
            }
            Value::ArrayAdd(array, element, _) | Value::FlatArrayAdd(_, array, element) => {
                self.mark("array append");
                self.value(array);
                self.value(element);
            }
            Value::ArraySet(array, index, element, _)
            | Value::FlatArraySet(_, array, index, element) => {
                self.mark("array replacement");
                self.value(array);
                self.value(index);
                self.value(element);
            }
            Value::ArrayPop(_, array) => {
                self.mark("array pop");
                self.value(array);
            }
            Value::Sum(_, _, payload) => {
                if let Some(payload) = payload {
                    self.value(payload);
                }
            }
            Value::Print(_, _, operand) => {
                self.mark("stdio output");
                self.value(operand);
            }
            Value::Process(_) => self.mark("ambient process operation"),
            Value::Http(op, args) => {
                if !pure_http(*op) {
                    self.mark("HTTP capability effect");
                }
                self.values(args);
            }
            Value::Cli(op, args) => {
                if !pure_cli(*op) {
                    self.mark("hosted capability effect");
                }
                self.values(args);
            }
            Value::CliStaticSelect(_, _, args, arms) => {
                self.mark("channel selection");
                self.values(args);
                for (_, arm) in arms {
                    self.value(arm);
                }
            }
            Value::CliMixedSelect(args, arms, _, _) => {
                self.mark("mixed selection");
                for (_, arg) in args {
                    self.value(arg);
                }
                for (_, arm) in arms {
                    self.value(arm);
                }
            }
            Value::TaskSpawn(_, _, _, _, args)
            | Value::TaskSpawnV2(_, _, _, _, _, args)
            | Value::TaskSpawnV3(_, _, _, _, _, _, args) => {
                self.mark("task creation");
                self.values(args);
            }
            Value::ChannelNew(_, capacity) => {
                self.mark("channel creation");
                self.value(capacity);
            }
            Value::SuspCall(function, args) => {
                self.mark("suspending call");
                self.calls.insert(*function);
                self.values(args);
            }
            Value::Await(_, future) | Value::TrapAwait(_, future) => {
                self.mark("await");
                self.value(future);
            }
            Value::StreamSink(source, stages, _, _, _, _, _) => {
                self.mark("stream subscription and output");
                self.value(source);
                for stage in stages {
                    self.value(&stage.expression);
                }
            }
            Value::PipeOpen(source, actors, _, _) => {
                self.mark("actor pipe creation");
                self.value(source);
                self.values(actors);
            }
            Value::HttpServe(_, server, receiver, lanes) => {
                self.mark("HTTP serving");
                self.value(server);
                self.value(receiver);
                self.value(lanes);
            }
            Value::StateGuard(body, result) => {
                self.mark("ambient actor state access");
                self.statements(body);
                self.value(result);
            }
            Value::ActorInline(body, result) => {
                self.statements(body);
                self.value(result);
            }
        }
    }
}

// Read explicitly supplied immutable request/response values. Live counters,
// readiness, actor state and I/O are effects, even when returning a scalar.
fn pure_http(op: HttpOp) -> bool {
    matches!(
        op,
        HttpOp::Method
            | HttpOp::Target
            | HttpOp::OperationId
            | HttpOp::RequestId
            | HttpOp::PipelineId
            | HttpOp::ContractId
            | HttpOp::PathSize
            | HttpOp::PathAt
            | HttpOp::Param
            | HttpOp::ParamAt
            | HttpOp::ParamSize
            | HttpOp::Query
            | HttpOp::Header
            | HttpOp::Cookie
            | HttpOp::ClientStatus
            | HttpOp::ClientHeaderValues
            | HttpOp::ClientHeaderValueAt
    )
}
fn pure_cli(op: CliOp) -> bool {
    matches!(
        op,
        CliOp::ArgsCount
            | CliOp::Arg
            | CliOp::ByteOptionNew(_)
            | CliOp::ByteOptionTake(_)
            | CliOp::Bytes(
                BytesOp::Empty
                    | BytesOp::FromString
                    | BytesOp::FromList
                    | BytesOp::Join
                    | BytesOp::Take
                    | BytesOp::Size
                    | BytesOp::At
                    | BytesOp::IndexOf
                    | BytesOp::Slice
                    | BytesOp::Concat
                    | BytesOp::Equals
                    | BytesOp::Copy,
                _
            )
    )
}

fn verify_choice(
    choice: &Value,
    owner: &str,
    summaries: &[Effects<'_>],
    declarations: &Declarations,
) -> Result<(), String> {
    let mut direct = Effects::default();
    direct.value(choice);
    let violation = |effect, path: &[usize]| {
        let names = path
            .iter()
            .map(|index| {
                declarations
                    .functions
                    .get(*index)
                    .map_or("unresolved callable", |function| function.name.as_str())
            })
            .collect::<Vec<_>>();
        if names.is_empty() {
            format!("E_IF_EFFECT: value conditional in {owner} includes {effect}")
        } else {
            format!(
                "E_IF_EFFECT: value conditional in {owner} includes {effect} through {}",
                names.join(" -> ")
            )
        }
    };
    if let Some(effect) = direct.effect {
        return Err(violation(effect, &[]));
    }
    let mut visited = HashSet::new();
    let mut pending: Vec<_> = direct
        .calls
        .iter()
        .rev()
        .map(|index| vec![*index])
        .collect();
    while let Some(path) = pending.pop() {
        let index = *path.last().expect("nonempty resolved call path");
        if !visited.insert(index) {
            continue;
        }
        let Some(summary) = summaries.get(index) else {
            return Err(violation("unresolved callable effect", &path));
        };
        if let Some(effect) = summary.effect {
            return Err(violation(effect, &path));
        }
        for callee in summary.calls.iter().rev() {
            let mut nested = path.clone();
            nested.push(*callee);
            pending.push(nested);
        }
    }
    Ok(())
}

pub(super) fn check(
    declarations: &Declarations,
    functions: &[Function],
    tasks: &[TaskSignature],
) -> Result<(), String> {
    // Summaries are independent of root reachability. Private and dead
    // helpers must not conceal their effects from the proof.
    let summaries: Vec<_> = functions
        .iter()
        .map(|function| {
            let mut summary = Effects::default();
            summary.statements(&function.body);
            summary
        })
        .collect();
    for (index, summary) in summaries.iter().enumerate() {
        for choice in &summary.conditionals {
            verify_choice(
                choice,
                &declarations.functions[index].name,
                &summaries,
                declarations,
            )?;
        }
    }
    for task in tasks {
        let mut summary = Effects::default();
        summary.statements(&task.function.body);
        for choice in summary.conditionals {
            verify_choice(choice, "task", &summaries, declarations)?;
        }
    }
    Ok(())
}

#[cfg(test)]
mod tests {
    use crate::check;

    #[test]
    fn pure_value_calls_and_imperative_effects_remain_admitted() {
        let source = r#"
fnc compute(int n): int {
  if n > 0 do return n + 1; fi
  return 0;
}
fnc mutate(): int { let int n = 0; set n <- 42; return n; }
pub fnc main(): int {
  if false do mutate(); fi
  return true ? compute(41) : compute(8);
}"#;
        assert!(check(source, &[]).is_ok(), "{:?}", check(source, &[]));
    }

    #[test]
    fn rejects_effects_in_dead_values_and_resolved_callees() {
        let cases = [
            (
                r#"define interface Work as result(): int; end
                define class Good implements Work as pub result(): int { return 42; } end
                define class Bad implements Work as pub result(): int { let int n = 0; set n <- 42; return n; } end
                pub fnc main(): int { val Work work = new Good(); return true ? 42 : work.result(); }"#,
                "local assignment",
            ),
            (
                "pub susp fnc main(): int { val queue = Channel<int>.bounded(1); return queue.depth == 0 ? 42 : 1; }",
                "hosted capability effect",
            ),
            (
                r#"fnc mutate(): int { let int n = 0; set n <- 42; return n; }
fnc indirect(): int { return mutate(); }
pub fnc main(): int { return true ? 42 : indirect(); }"#,
                "indirect -> mutate",
            ),
            (
                r#"fnc mutate(): int { val mut items = new Array<int>(); items.add(42); return items.get(0); }
pub fnc main(): int { return true ? 42 : mutate(); }"#,
                "array append",
            ),
            (
                r#"fnc mutate(): int { val mut items = Array.of(1); items.set(0, 42); return items.get(0); }
pub fnc main(): int { return true ? 42 : mutate(); }"#,
                "array replacement",
            ),
            (
                r#"fnc noisy(): int { stdio.println("unexpected"); return 1; }
pub fnc main(): int { return true ? 42 : noisy(); }"#,
                "stdio output",
            ),
            (
                "pub fnc main(): int { return true ? 42 : process.monotonic_ns(); }",
                "ambient process",
            ),
            (
                r#"fnc predicate(): bool { let bool gate = false; set gate <- true; return gate; }
pub fnc main(): int { return predicate() ? 42 : 1; }"#,
                "local assignment",
            ),
            (
                r#"define pub module helper as
fnc mutate(): int { let int n = 0; set n <- 42; return n; }
pub fnc value_of(): int { return true ? 42 : mutate(); }
end"#,
                "E_IF_EFFECT",
            ),
        ];
        for (source, diagnostic) in cases {
            let failure = check(source, &[]).expect_err(source);
            assert!(
                failure.contains("E_IF_EFFECT") && failure.contains(diagnostic),
                "{failure}"
            );
        }
    }
}
