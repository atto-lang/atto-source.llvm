//! Source HTTP descriptor SSA planner from atto-source.cranelift 435a83d09c7f.
use crate::nominal_llvm_ir::IrModule;
use cranelift_codegen::ir::{
    condcodes::IntCC, types, AbiParam, Block, InstBuilder, MemFlagsData, Value,
};
use cranelift_frontend::{FunctionBuilder, FunctionBuilderContext};
use cranelift_module::{DataDescription, FuncId, Linkage};
use std::collections::BTreeSet;
const I32: cranelift_codegen::ir::Type = types::I32;
const I64: cranelift_codegen::ir::Type = types::I64;

fn declare(
    module: &mut IrModule,
    name: &str,
    linkage: Linkage,
    params: &[cranelift_codegen::ir::Type],
    result: &[cranelift_codegen::ir::Type],
) -> Result<FuncId, String> {
    let mut sig = module.make_signature();
    sig.params.extend(params.iter().copied().map(AbiParam::new));
    sig.returns
        .extend(result.iter().copied().map(AbiParam::new));
    module
        .declare_function(name, linkage, &sig)
        .map_err(|e| e.to_string())
}

fn value(b: &mut FunctionBuilder<'_>, n: i64) -> Value {
    b.ins().iconst(I64, n)
}
fn guard(b: &mut FunctionBuilder<'_>, admitted: Value, failed: Block) {
    let ok = b.create_block();
    b.ins().brif(admitted, ok, &[], failed, &[]);
    b.switch_to_block(ok);
    b.seal_block(ok);
}
fn emit_metadata(
    module: &mut IrModule,
    name: &str,
    ty: cranelift_codegen::ir::Type,
    number: i64,
) -> Result<(), String> {
    let id = declare(module, name, Linkage::Export, &[], &[ty])?;
    let mut ctx = module.make_context();
    ctx.func.signature = module
        .declarations()
        .get_function_decl(id)
        .signature
        .clone();
    let mut fbctx = FunctionBuilderContext::new();
    let mut b = FunctionBuilder::new(&mut ctx.func, &mut fbctx);
    let entry = b.create_block();
    b.switch_to_block(entry);
    b.seal_block(entry);
    let result = b.ins().iconst(ty, number);
    b.ins().return_(&[result]);
    b.finalize(module.target_config());
    module
        .define_function(id, &mut ctx)
        .map_err(|e| e.to_string())
}

pub(crate) struct Descriptor<'a> {
    pub(crate) name: &'a str,
    pub(crate) heap_slots: u64,
    /// `name:type;` for every state field. An upgrade keeps the heap only if
    /// both versions have the same text.
    pub(crate) state: String,
    pub(crate) isolated: bool,
    pub(crate) unary: bool,
    pub(crate) serial: bool,
    pub(crate) terminal: bool,
    pub(crate) init: FuncId,
    pub(crate) receive: FuncId,
    pub(crate) resume: Option<FuncId>,
}

fn emit_state_table(
    module: &mut IrModule,
    descriptors: &[Descriptor<'_>],
) -> Result<(), String> {
    // AttoSourceHttpStateV1: a pointer and a length for each descriptor.
    const ENTRY: usize = 16;
    let mut bytes = vec![0; descriptors.len() * ENTRY];
    let mut texts = Vec::new();
    for (index, descriptor) in descriptors.iter().enumerate() {
        let base = index * ENTRY;
        let mut text = descriptor.state.as_bytes().to_vec();
        bytes[base + 8..base + 16].copy_from_slice(&(text.len() as u64).to_le_bytes());
        text.resize(text.len().max(1), 0);
        let id = module
            .declare_data(
                &format!("atto_http_state_{index}"),
                Linkage::Local,
                false,
                false,
            )
            .map_err(|e| e.to_string())?;
        let mut data = DataDescription::new();
        data.define(text.into_boxed_slice());
        module.define_data(id, &data).map_err(|e| e.to_string())?;
        texts.push((base, id));
    }
    let mut table = DataDescription::new();
    table.define(bytes.into_boxed_slice());
    table.set_align(8);
    for (offset, id) in texts {
        let text = module.declare_data_in_data(id, &mut table);
        table.write_data_addr(offset as u32, text, 0);
    }
    let id = module
        .declare_data(
            "atto_source_http_state_table_v1",
            Linkage::Export,
            false,
            false,
        )
        .map_err(|e| e.to_string())?;
    module.define_data(id, &table).map_err(|e| e.to_string())
}

pub(crate) fn emit_descriptor_table(
    module: &mut IrModule,
    descriptors: &[Descriptor<'_>],
) -> Result<(), String> {
    // Exactly the shared runtime-private OresSourceHttpActorDescriptorV1
    // C layout: 72 bytes, a 64-bit native host, version 1.
    const SIZE: i64 = 72;
    if descriptors.is_empty() || descriptors.len() > 256 {
        return Err("HTTP actor descriptor count limit".into());
    }
    emit_metadata(
        module,
        "oreslang_source_http_actor_count",
        I64,
        descriptors.len() as i64,
    )?;
    let id = declare(
        module,
        "oreslang_source_http_actor_descriptor",
        Linkage::Export,
        &[I64; 3],
        &[I32],
    )?;
    let mut ctx = module.make_context();
    ctx.func.signature = module
        .declarations()
        .get_function_decl(id)
        .signature
        .clone();
    emit_state_table(module, descriptors)?;
    let mut metadata = Vec::new();
    let mut names = BTreeSet::new();
    for (index, descriptor) in descriptors.iter().enumerate() {
        if descriptor.name.is_empty()
            || descriptor.name.len() > 256
            || !names.insert(descriptor.name)
        {
            return Err("invalid or duplicate HTTP actor descriptor name".into());
        }
        let data_id = module
            .declare_data(
                &format!("atto_http_descriptor_name_{index}"),
                Linkage::Local,
                false,
                false,
            )
            .map_err(|e| e.to_string())?;
        let mut data = DataDescription::new();
        data.define(descriptor.name.as_bytes().to_vec().into_boxed_slice());
        module
            .define_data(data_id, &data)
            .map_err(|e| e.to_string())?;
        let name = module.declare_data_in_func(data_id, &mut ctx.func);
        let init = module.declare_func_in_func(descriptor.init, &mut ctx.func);
        let receive = module.declare_func_in_func(descriptor.receive, &mut ctx.func);
        let resume = descriptor
            .resume
            .map(|id| module.declare_func_in_func(id, &mut ctx.func));
        metadata.push((name, init, receive, resume));
    }
    let mut fbctx = FunctionBuilderContext::new();
    let mut b = FunctionBuilder::new(&mut ctx.func, &mut fbctx);
    let entry = b.create_block();
    let fail = b.create_block();
    b.append_block_params_for_function_params(entry);
    b.switch_to_block(entry);
    b.seal_block(entry);
    let args = b.block_params(entry).to_vec();
    let valid_size = b.ins().icmp_imm_s(IntCC::Equal, args[1], SIZE);
    let valid_out = b.ins().icmp_imm_s(IntCC::NotEqual, args[2], 0);
    let valid = b.ins().band(valid_size, valid_out);
    guard(&mut b, valid, fail);
    for (index, (descriptor, (name, init, receive, resume))) in
        descriptors.iter().zip(metadata).enumerate()
    {
        let selected = b.ins().icmp_imm_s(IntCC::Equal, args[0], index as i64);
        let write = b.create_block();
        let next = b.create_block();
        b.ins().brif(selected, write, &[], next, &[]);
        b.switch_to_block(write);
        b.seal_block(write);
        for (offset, n) in [
            (0, 1),
            (4, SIZE),
            (56, i64::from(descriptor.isolated)),
            (60, i64::from(descriptor.unary)),
            (64, i64::from(descriptor.serial)),
            (68, i64::from(descriptor.terminal)),
        ] {
            let n = b.ins().iconst(I32, n);
            b.ins().store(MemFlagsData::new(), n, args[2], offset);
        }
        let name = b.ins().symbol_value(I64, name);
        let len = value(&mut b, descriptor.name.len() as i64);
        let init = b.ins().func_addr(I64, init);
        let receive = b.ins().func_addr(I64, receive);
        let resume = match resume {
            Some(reference) => b.ins().func_addr(I64, reference),
            None => value(&mut b, 0),
        };
        let slots = value(&mut b, descriptor.heap_slots as i64);
        for (offset, n) in [
            (8, name),
            (16, len),
            (24, init),
            (32, receive),
            (40, resume),
            (48, slots),
        ] {
            b.ins().store(MemFlagsData::new(), n, args[2], offset);
        }
        let success = b.ins().iconst(I32, 1);
        b.ins().return_(&[success]);
        b.switch_to_block(next);
        b.seal_block(next);
    }
    b.ins().jump(fail, &[]);
    b.switch_to_block(fail);
    b.seal_block(fail);
    let rejected = b.ins().iconst(I32, 0);
    b.ins().return_(&[rejected]);
    b.finalize(module.target_config());
    module
        .define_function(id, &mut ctx)
        .map_err(|e| e.to_string())
}
