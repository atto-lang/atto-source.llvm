//! General actor calls and the exported descriptor table read by the runtime
//! (NativeSourceMailActorsV1.h).
use super::actor_v2::{LayoutData, data, fill_layout, put32, put64, reloc_layout};
use super::*;
use crate::nominal_frontend::{CliOp, SEND_ERROR_SCHEMA, SupervisorSelection};
use cranelift_module::DataId;

const DESCRIPTOR: usize = 176;
/// AttoSourceMailContractV1: version and size, then three texts.
const CONTRACT: usize = 56;

#[derive(Clone, Copy)]
pub(super) struct MailImports<T> {
    spawn: T,
    send: T,
    reserve: T,
    restarted: T,
    start: T,
    slot_drop: T,
    targets: T,
    broadcast: T,
    report: T,
    state_get: T,
    state_set: T,
}
impl MailImports<FuncId> {
    pub(super) fn declare(module: &mut IrModule) -> Result<Self, String> {
        let mut import = |name, count| declare(module, name, Linkage::Import, count, &[I32]);
        Ok(Self {
            spawn: import("ores_source_mail_spawn", 6)?,
            send: import("ores_source_mail_send", 6)?,
            restarted: import("ores_source_mail_restarted", 2)?,
            reserve: import("ores_source_mail_reserve", 2)?,
            start: import("ores_source_mail_start", 4)?,
            slot_drop: import("ores_source_mail_slot_drop", 1)?,
            targets: import("ores_source_mail_targets", 3)?,
            broadcast: import("ores_source_mail_broadcast", 4)?,
            report: import("ores_source_mail_report", 4)?,
            state_get: import("ores_source_mail_state_get", 2)?,
            state_set: import("ores_source_mail_state_set", 2)?,
        })
    }
    pub(super) fn references(
        self,
        module: &mut IrModule,
        ctx: &mut cranelift_codegen::Context,
    ) -> MailImports<FuncRef> {
        let mut r = |id| module.declare_func_in_func(id, &mut ctx.func);
        MailImports {
            spawn: r(self.spawn),
            send: r(self.send),
            restarted: r(self.restarted),
            reserve: r(self.reserve),
            start: r(self.start),
            slot_drop: r(self.slot_drop),
            targets: r(self.targets),
            broadcast: r(self.broadcast),
            report: r(self.report),
            state_get: r(self.state_get),
            state_set: r(self.state_set),
        }
    }
}

impl Lower<'_, '_> {
    pub(super) fn mail_operation(&mut self, op: CliOp, args: Vec<Value>) -> Result<Value, String> {
        let runtime = self.imports.mail.ok_or("E_MAIL_ACTOR_RUNTIME")?;
        match op {
            CliOp::MailSpawn(ordinal, selection) => {
                let access = self.value_access()?;
                let ptr = if args.is_empty() {
                    constant(self.builder, 0)
                } else {
                    self.cli_stack_values(&args)
                };
                let ordinal = constant(self.builder, ordinal as i64);
                let count = constant(self.builder, args.len() as i64);
                let workers = constant(
                    self.builder,
                    i64::from(selection == SupervisorSelection::Workers),
                );
                Ok(self.http_out(runtime.spawn, vec![ordinal, ptr, count, access, workers]))
            }
            CliOp::MailSend(ordinal, schema) => {
                let [actor, payload] = args.as_slice() else {
                    return Err("E_MAIL_SEND_ARITY".into());
                };
                let access = self.value_access()?;
                let ordinal = constant(self.builder, ordinal as i64);
                self.cli_checked(
                    runtime.send,
                    vec![*actor, ordinal, *payload, access],
                    schema,
                    SEND_ERROR_SCHEMA,
                    true,
                )
            }
            CliOp::MailRestarted(keep) => {
                let keep = constant(self.builder, i64::from(keep));
                Ok(self.http_out(runtime.restarted, vec![keep]))
            }
            CliOp::MailReserve(ordinal) => {
                let ordinal = constant(self.builder, ordinal as i64);
                Ok(self.http_out(runtime.reserve, vec![ordinal]))
            }
            CliOp::MailStart => {
                let (slot, init) = args.split_first().ok_or("E_MAIL_START_ARITY")?;
                let access = self.value_access()?;
                let ptr = if init.is_empty() {
                    constant(self.builder, 0)
                } else {
                    self.cli_stack_values(init)
                };
                let count = constant(self.builder, init.len() as i64);
                let status = call(self.builder, runtime.start, &[*slot, ptr, count, access]);
                self.cli_success(status);
                Ok(constant(self.builder, 0))
            }
            CliOp::MailSlotDrop => {
                let status = call(self.builder, runtime.slot_drop, &args);
                self.cli_success(status);
                Ok(constant(self.builder, 0))
            }
            CliOp::MailTargets => Ok(self.http_out(runtime.targets, args)),
            CliOp::MailBroadcast => {
                let [entries, payload] = args.as_slice() else {
                    return Err("E_MAIL_BROADCAST_ARITY".into());
                };
                let access = self.value_access()?;
                Ok(self.http_out(runtime.broadcast, vec![*entries, *payload, access]))
            }
            CliOp::MailReport => Ok(self.http_out(runtime.report, args)),
            CliOp::MailStateGet(index) => {
                let index = constant(self.builder, index as i64);
                Ok(self.http_out(runtime.state_get, vec![index]))
            }
            CliOp::MailStateSet(index) => {
                let [value] = args.as_slice() else {
                    return Err("E_MAIL_STATE_ARITY".into());
                };
                let index = constant(self.builder, index as i64);
                let status = call(self.builder, runtime.state_set, &[index, *value]);
                self.cli_success(status);
                Ok(constant(self.builder, 0))
            }
            _ => Err("E_MAIL_ACTOR_OPERATION".into()),
        }
    }
}

fn layout_array(
    module: &mut IrModule,
    graph: &FunctionGraph<'_>,
    name: &str,
    shapes: &[ActorValueLayout],
) -> Result<DataId, String> {
    let id = module
        .declare_data(name, Linkage::Local, false, false)
        .map_err(|e| e.to_string())?;
    let mut bytes = vec![0; (shapes.len() * 40).max(8)];
    for (index, shape) in shapes.iter().enumerate() {
        fill_layout(&mut bytes, index * 40, shape);
    }
    let mut desc = DataDescription::new();
    desc.set_align(8);
    desc.define(bytes.into_boxed_slice());
    for (index, shape) in shapes.iter().enumerate() {
        let layout: LayoutData = *graph.layouts.get(shape).ok_or("E_MAIL_ACTOR_LAYOUT")?;
        reloc_layout(module, &mut desc, (index * 40) as u32, layout);
    }
    module.define_data(id, &desc).map_err(|e| e.to_string())?;
    Ok(id)
}
fn export(module: &mut IrModule, name: &str, desc: &mut DataDescription) -> Result<(), String> {
    desc.set_align(8);
    let id = module
        .declare_data(name, Linkage::Export, false, false)
        .map_err(|e| e.to_string())?;
    module.define_data(id, desc).map_err(|e| e.to_string())
}

/// One contract for each descriptor, in the same order. Only a program that
/// accepts new actor code while it runs reads this table.
fn emit_contracts(module: &mut IrModule, program: &Program) -> Result<(), String> {
    let actors = &program.mail_actors;
    let mut bytes = vec![0; actors.len() * CONTRACT];
    let mut texts = Vec::new();
    for (index, actor) in actors.iter().enumerate() {
        let base = index * CONTRACT;
        put32(&mut bytes, base, 1);
        put32(&mut bytes, base + 4, CONTRACT as u32);
        let contract = &actor.contract;
        let parts = [&contract.messages, &contract.init, &contract.state];
        for (part, text) in parts.into_iter().enumerate() {
            let offset = base + 8 + part * 16;
            put64(&mut bytes, offset + 8, text.len() as u64);
            let mut content = text.as_bytes().to_vec();
            content.resize(content.len().max(1), 0);
            let id = data(
                module,
                &format!("atto_mail_contract_{index}_{part}"),
                content,
            )?;
            texts.push((offset, id));
        }
    }
    let mut table = DataDescription::new();
    table.define(bytes.into_boxed_slice());
    for (offset, id) in texts {
        let value = module.declare_data_in_data(id, &mut table);
        table.write_data_addr(offset as u32, value, 0);
    }
    export(module, "atto_source_mail_contract_table_v1", &mut table)
}

pub(super) fn emit_descriptors(
    module: &mut IrModule,
    graph: &FunctionGraph<'_>,
    program: &Program,
) -> Result<(), String> {
    let actors = &program.mail_actors;
    let mut bytes = vec![0; actors.len() * DESCRIPTOR];
    let mut addresses = Vec::new();
    let mut callbacks = Vec::new();
    for (index, actor) in actors.iter().enumerate() {
        let base = index * DESCRIPTOR;
        put32(&mut bytes, base, 1);
        put32(&mut bytes, base + 4, DESCRIPTOR as u32);
        put64(&mut bytes, base + 16, actor.name.len() as u64);
        put64(&mut bytes, base + 32, actor.messages.len() as u64);
        put64(&mut bytes, base + 48, actor.init.len() as u64);
        put64(&mut bytes, base + 64, actor.state_kinds.len() as u64);
        put64(&mut bytes, base + 72, u64::from(actor.serial));
        let name = data(
            module,
            &format!("atto_mail_name_{index}"),
            actor.name.as_bytes().to_vec(),
        )?;
        let messages = layout_array(
            module,
            graph,
            &format!("atto_mail_messages_{index}"),
            &actor.messages,
        )?;
        let init = layout_array(
            module,
            graph,
            &format!("atto_mail_init_{index}"),
            &actor.init,
        )?;
        let mut kinds: Vec<u8> = actor
            .state_kinds
            .iter()
            .flat_map(|kind| kind.to_ne_bytes())
            .collect();
        kinds.resize(kinds.len().max(8), 0);
        let state = data(module, &format!("atto_mail_state_{index}"), kinds)?;
        addresses.extend([
            (base + 8, name),
            (base + 24, messages),
            (base + 40, init),
            (base + 56, state),
        ]);
        for (offset, task) in [
            (80, Some(actor.start)),
            (112, Some(actor.receive)),
            (144, actor.tear_down),
        ] {
            let Some(task) = task else { continue };
            let prepare = *graph.task_v2_prepare.get(&task).ok_or("E_TASK_PREPARE")?;
            let (start, resume, retire) = *graph.tasks.get(&task).ok_or("E_TASK_CALLBACK")?;
            for (slot, function) in [prepare, start, resume, retire].into_iter().enumerate() {
                callbacks.push((base + offset + slot * 8, function));
            }
        }
    }
    let mut table = DataDescription::new();
    table.define(bytes.into_boxed_slice());
    for (offset, id) in addresses {
        let value = module.declare_data_in_data(id, &mut table);
        table.write_data_addr(offset as u32, value, 0);
    }
    for (offset, id) in callbacks {
        let value = module.declare_func_in_data(id, &mut table);
        table.write_function_addr(offset as u32, value);
    }
    export(module, "oreslang_source_mail_actor_table_v1", &mut table)?;
    emit_contracts(module, program)?;
    let mut count = DataDescription::new();
    count.define(
        (actors.len() as u64)
            .to_ne_bytes()
            .to_vec()
            .into_boxed_slice(),
    );
    export(module, "oreslang_source_mail_actor_count_v1", &mut count)
}
