#[cfg(unix)]
use super::{require, run, stderr, stdout, TempDir};
use std::path::Path;

#[cfg(unix)]
fn expected_llvm_trap_signal() -> Result<i32, String> {
    // LLVM lowers llvm.trap to UD2/SIGILL on x86 and BRK/SIGTRAP on AArch64.
    // Keep this mapping explicit and fail closed on architectures we have not
    // qualified instead of accepting an unrelated fatal signal.
    #[cfg(any(target_arch = "x86", target_arch = "x86_64"))]
    {
        return Ok(4);
    }
    #[cfg(target_arch = "aarch64")]
    {
        return Ok(5);
    }
    #[allow(unreachable_code)]
    Err(format!(
        "checked-i64 LLVM trap signal is not pinned for architecture {}",
        std::env::consts::ARCH
    ))
}

/// Execute compiler-produced native code, including genuine signal traps.
/// This is not a host arithmetic simulation or a typed actor-error contract.
#[cfg(unix)]
pub fn run_cases(compiler: &Path, clang: &Path) -> Result<(), String> {
    const SHARED_MATH_OK: &str =
        include_str!("../../fixtures/numeric-v1/math-i64-ok.ores");
    const SHARED_MATH_ABS_MIN: &str =
        include_str!("../../fixtures/numeric-v1/math-i64-abs-min.ores");
    const SHARED_MATH_NEG_MIN: &str =
        include_str!("../../fixtures/numeric-v1/math-i64-neg-min.ores");
    const OVERFLOW_CATCH: &str =
        include_str!("../../fixtures/numeric-v1/i64-overflow-catch.ores");
    const OVERFLOW_CROSS_FRAME_CATCH: &str =
        include_str!("../../fixtures/numeric-v1/i64-overflow-cross-frame-catch.ores");
    const OVERFLOW_TYPED_CATCH: &str =
        include_str!("../../fixtures/numeric-v1/i64-overflow-typed-catch.ores");
    const OVERFLOW_UNCAUGHT: &str =
        include_str!("../../fixtures/numeric-v1/i64-overflow-root-panic.ores");
    use std::{ffi::OsStr, fs, os::unix::process::ExitStatusExt, process::Command};
    let temp = TempDir::new("ores-checked-i64-").map_err(|e| e.to_string())?;
    fs::write(temp.path.join("math-shadow.ores"),
        "define module Math as pub fnc abs(int value):int{return 7;} end\n")
        .map_err(|e| e.to_string())?;
    let positives = [
        ("precedence", "pub fnc main():int{return 2+3*4;}", 14),
        ("parentheses", "pub fnc main():int{return (2+3)*4;}", 20),
        ("signed", "pub fnc main():int{return -7*-6;}", 42),
        ("near-max", "pub fnc main():int{return 9223372036854775807-9223372036854775806;}", 1),
        ("near-min", "pub fnc main():int{return (-9223372036854775808+1)-(-9223372036854775808);}", 1),
        ("negate", "pub fnc main():int{return -(-42);}", 42),
        ("portable-math-i64-ok", SHARED_MATH_OK, 84),
        ("math-abs", "pub fnc main():int{return Math.abs(-42);}", 42),
        ("math-neg", "pub fnc main():int{return Math.neg(-42);}", 42),
        ("dynamic-math-abs", "fnc magnitude(int a):int{return Math.abs(a);} pub fnc main():int{return magnitude(-42);}", 42),
        // A composition must not lose the checked nested Math call or
        // perform eager trap-producing arithmetic in a skipped branch.
        ("math-abs-nested", "pub fnc main():int{return Math.abs(Math.neg(-42));}", 42),
        ("math-neg-of-abs", "pub fnc main():int{return Math.neg(Math.abs(-42))+84;}", 42),
        ("math-abs-min-plus-one", "pub fnc main():int{return Math.abs(-9223372036854775807)-9223372036854775807+42;}", 42),
        ("math-abs-skipped-ternary", "pub fnc main():int{return false ? Math.abs(-9223372036854775808) : 42;}", 42),
        ("math-abs-skipped-and", "pub fnc main():int{return (false && Math.abs(-9223372036854775808)>0) ? 0 : 42;}", 42),
        ("math-abs-skipped-or", "pub fnc main():int{return (true || Math.abs(-9223372036854775808)>0) ? 42 : 0;}", 42),
        // Boundary controls must return normally; checked negation in abs
        // may not spuriously trap on zero or the largest positive signed i64.
        ("math-abs-zero", "pub fnc main():int{return Math.abs(0)+42;}", 42),
        ("math-abs-max", "pub fnc main():int{return Math.abs(9223372036854775807)-9223372036854775807+42;}", 42),
        ("math-neg-zero", "pub fnc main():int{return Math.neg(0)+42;}", 42),
        ("math-neg-max", "pub fnc main():int{return Math.neg(9223372036854775807)+9223372036854775807+42;}", 42),
        ("imported-math-shadows-intrinsic",
         "import module Math from \"./math-shadow.ores\"; pub fnc main():int{return Math.abs(-42);}", 7),
        ("lazy-ternary", "pub fnc main():int{return false ? (9223372036854775807+1) : 42;}", 42),
        ("lazy-and", "pub fnc main():int{return (false && (9223372036854775807+1>0)) ? 0 : 42;}", 42),
        ("lazy-or", "pub fnc main():int{return (true || (9223372036854775807+1>0)) ? 42 : 0;}", 42),
        ("dynamic", "fnc add(int a,int b):int{return a+b;} pub fnc main():int{return add(40,2);}", 42),
        ("atto-braced-if-return", "pub fnc main():int{if true{return 42;}else{return 1;}}", 42),
        ("atto-braced-if-elif", "pub fnc main():int{if false{return 1;}elif true{return 42;}else{return 0;}}", 42),
        ("atto-braced-nested-keyword", "pub fnc main():int{if true{if true then return 42; else return 1; fi}else{return 0;}}", 42),
        // Oreslana bounded ledger arithmetic canaries: genuine LLVM IR,
        // Clang native executable and exact process exit in BOTH O1/O2.
        ("oreslana-zero", "pub fnc main():int{return (4096-64)+(32*2)-4096;}", 0),
        ("oreslana-nonzero", "pub fnc main():int{return 73;}", 73),
        ("oreslana-max-bounded", "pub fnc main():int{return (9223372036854775807-9223372036854775800)*6;}", 42),
        ("overflow-catch", OVERFLOW_CATCH, 42),
        ("overflow-cross-frame-catch", OVERFLOW_CROSS_FRAME_CATCH, 42),
        ("overflow-catch-abs", "pub fnc main():int{try{return Math.abs(-9223372036854775808);}catch(err){return 42;}finally{}}", 42),
        ("overflow-catch-not-taken", "fnc sum(int a,int b):int{return a+b;} pub fnc main():int{try{return sum(a:40,b:2);}catch(ArithmeticOverflowError e){return 7;}finally{}}", 42),
        ("overflow-catch-nested-call", "fnc sum(int a,int b):int{return a+b;} pub fnc main():int{val int k=42;try{return 1+sum(b:9223372036854775807,a:2)*3;}catch(Error e){return k;}finally{}}", 42),
        // Constants at the limits of int are valid.
        ("const-max", "pub fnc main():int{const a=9223372036854775806+1;return a-9223372036854775765;}", 42),
        ("const-min", "pub fnc main():int{const a=-9223372036854775807-1;return a+9223372036854775807+43;}", 42),
        ("const-negate-max", "pub fnc main():int{const a=-(9223372036854775807);return a+9223372036854775807+42;}", 42),
        ("const-chain", "pub fnc main():int{const a=40;const b=a+1;const c=(b+1) as int;return c;}", 42),
        ("const-branch-chain", "pub fnc main():int{const a=40;if true do const b=a+2;return b;fi return 0;}", 42),
        ("const-skipped-conditional", "pub fnc main():int{const a=true?42:9223372036854775807+1;return a;}", 42),
        // An intermediate overflow is caught even when the final value would fit.
        ("overflow-catch-intermediate", "fnc f(int n):int{try{return (9223372036854775807-n+5)-10;}catch(e){return 42;}finally{}} pub fnc main():int{return f(0);}", 42),
    ];
    let rejects = [
        ("bigint-type", "pub fnc main(bigint x):int{return 0;}"),
        ("decimal-type", "pub fnc main(decimal x):int{return 0;}"),
        ("f32-type", "pub fnc main(f32 x):int{return 0;}"),
        ("f64-type", "pub fnc main(f64 x):int{return 0;}"),
        ("float-type", "pub fnc main(float x):int{return 0;}"),
        // Intrinsic admission must fail closed on wrong types, arity and
        // unknown names, without emitting even partial native LLVM IR.
        ("math-abs-bool", "pub fnc main():int{return Math.abs(true);}"),
        ("math-neg-bool", "pub fnc main():int{return Math.neg(false);}"),
        ("math-abs-no-arg", "pub fnc main():int{return Math.abs();}"),
        ("math-neg-no-arg", "pub fnc main():int{return Math.neg();}"),
        ("math-abs-two-args", "pub fnc main():int{return Math.abs(1,2);}"),
        ("math-neg-two-args", "pub fnc main():int{return Math.neg(1,2);}"),
        ("math-unknown-intrinsic", "pub fnc main():int{return Math.pow(2);}"),
        // A callee the handler cannot cover is refused; it must never trap instead.
        ("overflow-catch-recursive", "fnc f(int n):int{return f(n)+1;} pub fnc main():int{try{return f(1);}catch(e){return 42;}finally{}}"),
        ("overflow-catch-local-in-callee", "fnc f(int n):int{val int m=n+1;return m;} pub fnc main():int{try{return f(1);}catch(e){return 42;}finally{}}"),
        ("overflow-catch-division", "fnc f(int n):int{return Integer.div_trunc(n,0);} pub fnc main():int{try{return f(1)+1;}catch(e){return 42;}finally{}}"),
        ("overflow-catch-other-error", "pub fnc main():int{try{return 9223372036854775807+1;}catch(DivisionByZeroError e){return 4;}finally{}}"),
        ("overflow-catch-reads-error", "pub fnc main():int{try{return 9223372036854775807+1;}catch(e){return e;}finally{}}"),
        ("overflow-catch-type-test", OVERFLOW_TYPED_CATCH),
    ];
    for (name, source) in rejects {
        let input = temp.path.join(format!("{name}-reject.ores"));
        fs::write(&input, source).map_err(|e| e.to_string())?;
        let compiled = run(compiler, [input.as_os_str()])?;
        require(!compiled.status.success(), format!("{name}: unsupported numeric type compiled"))?;
        require(compiled.stdout.is_empty(), format!("{name}: rejected source emitted LLVM IR"))?;
        require(!stderr(&compiled).trim().is_empty(),
            format!("{name}: unsupported numeric type failed without a diagnostic"))?;
    }

    let negatives = [
        ("add", "pub fnc main():int{return 9223372036854775807+1;}", "llvm.sadd.with.overflow.i64"),
        ("subtract", "pub fnc main():int{return -9223372036854775808-1;}", "llvm.ssub.with.overflow.i64"),
        ("multiply", "pub fnc main():int{return 3037000500*3037000500;}", "llvm.smul.with.overflow.i64"),
        ("negate-min", "pub fnc main():int{return -(-9223372036854775808);}", "llvm.ssub.with.overflow.i64"),
        ("portable-math-abs-min", SHARED_MATH_ABS_MIN, "llvm.ssub.with.overflow.i64"),
        ("portable-math-neg-min", SHARED_MATH_NEG_MIN, "llvm.ssub.with.overflow.i64"),
        ("math-abs-min", "pub fnc main():int{return Math.abs(-9223372036854775808);}", "llvm.ssub.with.overflow.i64"),
        ("math-neg-min", "pub fnc main():int{return Math.neg(-9223372036854775808);}", "llvm.ssub.with.overflow.i64"),
        ("dynamic-math-abs-min", "fnc magnitude(int a):int{return Math.abs(a);} pub fnc main():int{return magnitude(-9223372036854775808);}", "llvm.ssub.with.overflow.i64"),
        ("dynamic-math-neg-min", "fnc negate(int a):int{return Math.neg(a);} pub fnc main():int{return negate(-9223372036854775808);}", "llvm.ssub.with.overflow.i64"),
        ("math-nested-abs-min", "pub fnc main():int{return Math.neg(Math.abs(-9223372036854775808));}", "llvm.ssub.with.overflow.i64"),
        ("dynamic-add", "fnc add(int a,int b):int{return a+b;} pub fnc main():int{return add(9223372036854775807,1);}", "llvm.sadd.with.overflow.i64"),
        ("dynamic-subtract", "fnc sub(int a,int b):int{return a-b;} pub fnc main():int{return sub(-9223372036854775808,1);}", "llvm.ssub.with.overflow.i64"),
        ("dynamic-multiply", "fnc mul(int a,int b):int{return a*b;} pub fnc main():int{return mul(3037000500,3037000500);}", "llvm.smul.with.overflow.i64"),
        ("dynamic-negate", "fnc neg(int a):int{return -a;} pub fnc main():int{return neg(-9223372036854775808);}", "llvm.ssub.with.overflow.i64"),
        // Intermediate overflow is not redeemed by a later zero multiply.
        ("oreslana-overflow-before-zero", "pub fnc main():int{return (9223372036854775807+1)*0;}", "llvm.sadd.with.overflow.i64"),
        ("overflow-uncaught-in-callee", OVERFLOW_UNCAUGHT, "llvm.sadd.with.overflow.i64"),
        // A `const` whose value is not known when compiling still runs its
        // initializer once, even when nothing reads it.
        ("const-unused-eager", "fnc top():int{return 9223372036854775807;} pub fnc main():int{const unused=top()+1;return 7;}", "llvm.sadd.with.overflow.i64"),
        // Only a `const` is evaluated by the compiler. These keep the run-time check.
        ("val-literal-overflow", "pub fnc main():int{val x=9223372036854775807+1;return 7;}", "llvm.sadd.with.overflow.i64"),
        ("let-literal-overflow", "pub fnc main():int{let x=9223372036854775807+1;return 7;}", "llvm.sadd.with.overflow.i64"),
        ("const-from-val-overflow", "pub fnc main():int{val a=9223372036854775807;const b=a+1;return 7;}", "llvm.sadd.with.overflow.i64"),
    ];
    // atto-spec compile-time-constants-v1: overflow in a constant initializer
    // is a compile error, with or without a written type, used or not.
    let constant_overflows = [
        ("inferred-add", "pub fnc main():int{const x=9223372036854775807+1;return 7;}"),
        ("inferred-subtract", "pub fnc main():int{const x=-9223372036854775808-1;return 7;}"),
        ("inferred-multiply", "pub fnc main():int{const x=3037000500*3037000500;return 7;}"),
        ("inferred-negate-min", "pub fnc main():int{const x=-(-9223372036854775807-1);return 7;}"),
        ("inferred-intermediate", "pub fnc main():int{const x=(9223372036854775807+1)*0;return 7;}"),
        ("inferred-cast", "pub fnc main():int{const x=(9223372036854775807+1) as int;return 7;}"),
        ("inferred-comparison", "pub fnc main():int{const x=9223372036854775807+1>0;return 7;}"),
        ("through-const", "pub fnc main():int{const a=9223372036854775807;const b=a+1;return 7;}"),
        ("typed-first", "pub fnc main():int{const int x=9223372036854775807+1;return 7;}"),
        ("typed-after", "pub fnc main():int{const x:int=9223372036854775807+1;return 7;}"),
        ("bare-type", "pub fnc main():int{int x=9223372036854775807+1;return 7;}"),
        ("branch-inferred", "pub fnc main():int{if false do const x=9223372036854775807+1;return x;fi return 7;}"),
        ("branch-typed", "pub fnc main():int{if false do const int x=9223372036854775807+1;return x;fi return 7;}"),
        ("branch-through-outer-const", "pub fnc main():int{const a=9223372036854775807;if false do const b=a+1;return b;fi return 7;}"),
        ("helper-function", "fnc f():int{const x=9223372036854775807+1;return x;} pub fnc main():int{return 7;}"),
    ];
    for (name, source) in constant_overflows {
        let input = temp.path.join(format!("const-overflow-{name}.atto"));
        fs::write(&input, source).map_err(|e| e.to_string())?;
        let refused = run(compiler, [input.as_os_str()])?;
        require(!refused.status.success(), format!("{name}: compiled a constant that overflows"))?;
        require(refused.stdout.is_empty(), format!("{name}: emitted LLVM IR for a refused program"))?;
        require(stderr(&refused).contains("E_CONST_OVERFLOW"), format!("{name}: {}", stderr(&refused)))?;
    }
    let mut executions = 0;
    for optimization in ["-O1", "-O2"] {
        for (name, source, expected, intrinsic) in positives.iter().map(|(n,s,e)| (*n,*s,Some(*e),None))
            .chain(negatives.iter().map(|(n,s,i)| (*n,*s,None,Some(*i)))) {
            let extension = if name.starts_with("atto-") { "atto" } else { "ores" };
            let input = temp.path.join(format!("{name}.{extension}"));
            let ir = temp.path.join(format!("{name}.ll"));
            let binary = temp.path.join(format!("{name}-{}", &optimization[1..]));
            fs::write(&input, source).map_err(|e| e.to_string())?;
            let compiled = run(compiler, [input.as_os_str()])?;
            require(compiled.status.success(), format!("{name}: {}", stderr(&compiled)))?;
            if let Some(intrinsic) = intrinsic {
                require(stdout(&compiled).contains(intrinsic), format!("{name}: missing checked intrinsic"))?;
            }
            fs::write(&ir, &compiled.stdout).map_err(|e| e.to_string())?;
            let linked = run(clang, [OsStr::new("-x"), OsStr::new("ir"), OsStr::new(optimization),
                ir.as_os_str(), OsStr::new("-o"), binary.as_os_str()])?;
            require(linked.status.success(), format!("{name}: {}", stderr(&linked)))?;
            let observed = Command::new(&binary).current_dir(&temp.path).output()
                .map_err(|e| e.to_string())?;
            if let Some(expected) = expected {
                require(observed.status.code() == Some(expected),
                    format!("{name} {optimization}: expected {expected}, got {:?}", observed.status))?;
            } else {
                // Match the target's precise LLVM trap signal; normal exits,
                // unrelated fatal signals, and unqualified architectures fail.
                let signal = expected_llvm_trap_signal()?;
                require(observed.status.signal() == Some(signal),
                    format!("{name} {optimization}: expected trap signal {signal}, got {:?}", observed.status))?;
            }
            executions += 1;
        }
    }
    println!("PASS {executions} actual native checked-i64 executions, O1/O2; no typed actor-error claim");
    Ok(())
}

#[cfg(not(unix))]
pub fn run_cases(_compiler: &Path, _clang: &Path) -> Result<(), String> {
    Err("checked-i64 signal regression requires Unix".into())
}
