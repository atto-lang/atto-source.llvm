//! Array handles must stay valid, and stale ones invalid, once a server has
//! opened more than 2^32 requests. These tests run the emitted LLVM IR.
use super::*;
use std::path::{Path, PathBuf};
use std::process::Command;
use std::sync::OnceLock;

#[path = "nominal_array_programs.rs"]
mod programs;
use programs::programs;

const HOST: &str = "#include <stdint.h>
extern int32_t oreslang_nominal_entry_v1(int64_t*);
int main(void) {
    int64_t value = -1;
    return oreslang_nominal_entry_v1(&value) == 0 ? (int)value : 99;
}
";
const BEGIN_HOST: &str = "#include <stdint.h>
#include <string.h>
extern int32_t begin_probe(int64_t*);
static int admitted(int64_t generation) {
    int64_t context[8192];
    memset(context, 0, sizeof context);
    context[GENERATION] = generation;
    int32_t opened = begin_probe(context);
    return opened && context[GENERATION] == generation + 1 && context[ACTIVE] == 1;
}
int main(void) {
    const int64_t limit = (INT64_C(1) << 46) - 1;
    if (!admitted(1)) return 1;
    if (!admitted(INT32_MAX - INT64_C(1)) || !admitted(INT32_MAX)) return 2;
    if (!admitted(UINT32_MAX) || !admitted(INT64_C(1) << 32)) return 3;
    if (!admitted(limit - 1)) return 4;
    if (admitted(limit) || admitted(INT64_MAX) || admitted(-1)) return 5;
    return 42;
}
";

/// Builds arrays, replaces an array field, and reads through every handle.
const GUEST: &str = "define class Pair as
  pub let Array<int> left;
  pub val mut Array<int> right;
end
pub fnc main(): int {
  val pair = new Pair(new Array<int>(), new Array<int>());
  val next = new Array<int>();
  next.add(40);
  next.add(2);
  set pair.left <- take! next;
  pair.right.add(5);
  return pair.left[0] + pair.left[1] + pair.right.size - 1;
}";

/// The real array, record and string runtime, compiled once for all tests.
fn runtime_objects() -> &'static [PathBuf] {
    static OBJECTS: OnceLock<Vec<PathBuf>> = OnceLock::new();
    OBJECTS.get_or_init(|| {
        let include = Path::new(env!("ATTO_LLVM_REPO_ROOT")).join("src/main/cpp");
        let directory =
            std::env::temp_dir().join(format!("atto-array-runtime-{}", std::process::id()));
        std::fs::create_dir_all(&directory).unwrap();
        [
            "NativeRecordRegion",
            "NativeIntArrayRegion",
            "NativeStringRegion",
            "NativeStringArrayCodec",
            "NativeRecordTextRetention",
            "NativeProcessValues",
        ]
        .iter()
        .map(|file| {
            let object = directory.join(format!("{file}.o"));
            let built = Command::new("clang")
                .args(["-O2", "-pthread", "-c", "-I"])
                .arg(&include)
                .arg(include.join(format!("oreslang/runtime/{file}.c")))
                .arg("-o")
                .arg(&object)
                .status()
                .unwrap();
            assert!(built.success(), "{file}: clang failed");
            object
        })
        .collect()
    })
}

fn run(name: &str, ir: &str, host: &str, defines: &[String], runtime: bool) -> i32 {
    let directory = std::env::temp_dir().join(format!(
        "atto-array-generation-{name}-{}",
        std::process::id()
    ));
    std::fs::create_dir_all(&directory).unwrap();
    std::fs::write(directory.join("guest.ll"), ir).unwrap();
    std::fs::write(directory.join("host.c"), host).unwrap();
    let include = Path::new(env!("ATTO_LLVM_REPO_ROOT")).join("src/main/cpp");
    let mut sources: Vec<PathBuf> = vec![directory.join("guest.ll"), directory.join("host.c")];
    if runtime {
        sources.extend_from_slice(runtime_objects());
    }
    let binary = directory.join("guest");
    let built = Command::new("clang")
        .args(["-Wno-override-module", "-O2", "-pthread", "-I"])
        .arg(&include)
        .args(defines)
        .args(&sources)
        .arg("-o")
        .arg(&binary)
        .status()
        .unwrap();
    assert!(built.success(), "{name}: clang failed");
    let status = Command::new(&binary).status().unwrap();
    std::fs::remove_dir_all(&directory).unwrap();
    status.code().unwrap_or(-1)
}

fn is_generation_pointer(line: &str) -> Option<&str> {
    let (name, rest) = line.trim().split_once(" = ")?;
    (rest.starts_with("getelementptr i8, ptr ")
        && rest.ends_with(&format!(", i64 {ARRAY_GENERATION}")))
    .then_some(name)
}

/// Record each array under a generation 2^32 later than its handle carries.
fn with_later_owner(ir: &str) -> String {
    let mut pointer: Option<String> = None;
    let mut loaded: Option<String> = None;
    let mut changed = 0;
    let mut output = String::new();
    for line in ir.lines() {
        let store = loaded
            .as_ref()
            .filter(|value| line.trim().starts_with(&format!("store i64 {value}, ptr ")));
        if let Some(value) = store {
            let later = format!("%later_generation_{changed}");
            output.push_str(&format!("  {later} = add i64 {value}, 4294967296\n"));
            output.push_str(&line.replace(&format!("i64 {value},"), &format!("i64 {later},")));
            changed += 1;
            loaded = None;
        } else {
            output.push_str(line);
        }
        output.push('\n');
        if let (Some(name), Some((value, rest))) = (&pointer, line.trim().split_once(" = ")) {
            if rest.starts_with(&format!("load i64, ptr {name},")) {
                loaded = Some(value.to_owned());
            }
        }
        if let Some(name) = is_generation_pointer(line) {
            pointer = Some(name.to_owned());
        }
    }
    assert!(changed > 0, "array allocation records its generation");
    output
}

#[test]
fn array_handles_work_past_the_32_bit_generation_range() {
    let program = crate::nominal_frontend::parse(GUEST, &[]).expect("checked array guest");
    for (name, generation) in [
        ("first", 1),
        ("i31", 1 << 31),
        ("u32", u32::MAX as i64),
        ("past-u32", (1 << 32) + 1),
        ("last", ARRAY_GENERATION_LIMIT),
    ] {
        FIRST_ARRAY_GENERATION.set(generation);
        let ir = emit(&program).expect("array guest IR");
        FIRST_ARRAY_GENERATION.set(1);
        assert_eq!(run(name, &ir, HOST, &[], true), 42, "generation {generation}");
    }
}

#[test]
fn array_handle_from_2_pow_32_generations_ago_is_rejected() {
    let program = crate::nominal_frontend::parse(GUEST, &[]).expect("checked array guest");
    let ir = emit(&program).expect("array guest IR");
    assert_eq!(run("stale", &with_later_owner(&ir), HOST, &[], true), 99);
}

#[test]
fn request_scratch_opens_past_the_32_bit_generation_range() {
    let mut module = IrModule::new();
    let probe = declare(&mut module, "begin_probe", Linkage::Export, 1, &[I32]).unwrap();
    let mut context = module.make_context();
    context.func.signature = module.make_signature();
    context.func.signature.params.push(AbiParam::new(I64));
    context.func.signature.returns.push(AbiParam::new(I32));
    let mut builder_context = FunctionBuilderContext::new();
    let mut builder = FunctionBuilder::new(&mut context.func, &mut builder_context);
    let entry = builder.create_block();
    let fail = builder.create_block();
    builder.append_block_params_for_function_params(entry);
    builder.switch_to_block(entry);
    builder.seal_block(entry);
    let arrays = builder.block_params(entry)[0];
    http_program::begin_array_scratch(&mut builder, arrays, fail);
    let opened = builder.ins().iconst(I32, 1);
    builder.ins().return_(&[opened]);
    builder.switch_to_block(fail);
    builder.seal_block(fail);
    let refused = builder.ins().iconst(I32, 0);
    builder.ins().return_(&[refused]);
    builder.finalize(module.target_config());
    module.define_function(probe, &mut context).unwrap();
    let ir = module.finish_llvm(false).unwrap();
    let defines = [
        format!("-DGENERATION={}", ARRAY_GENERATION / 8),
        format!("-DACTIVE={}", ARRAY_SCRATCH_ACTIVE / 8),
    ];
    assert_eq!(run("begin", &ir, BEGIN_HOST, &defines, false), 42);
}

/// More arrays than one invocation has slots, on the real runtime.
#[test]
fn dropped_arrays_give_their_slots_back() {
    let mut wrong = Vec::new();
    for (index, (what, source)) in programs().enumerate() {
        let program = crate::nominal_frontend::parse(source, &[])
            .unwrap_or_else(|error| panic!("{what}: {error}"));
        let ir = emit(&program).unwrap_or_else(|error| panic!("{what}: {error}"));
        let code = run(&format!("reuse-{index}"), &ir, HOST, &[], true);
        if code != 42 {
            wrong.push(format!("{what}: {code}"));
        }
    }
    assert!(wrong.is_empty(), "{wrong:#?}");
}
