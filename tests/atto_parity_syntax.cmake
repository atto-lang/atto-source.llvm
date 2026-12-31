# Compile and execute the .atto parity-syntax fixtures with the real native
# pipeline (oreslang-llvmc -> clang -> executable) and compare stdout and exit
# status. Negative cases must fail in the compiler with a specific diagnostic.
#
# Inputs (-D): ROOT (repo), BUILD (build dir), CLANG (clang path).
cmake_minimum_required(VERSION 3.20)

set(fixtures "${ROOT}/tests/fixtures/atto_parity_syntax")
set(work "${BUILD}/atto-parity-syntax")
file(REMOVE_RECURSE "${work}")
file(MAKE_DIRECTORY "${work}")
set(ENV{ORESLANG_LLVMC} "${BUILD}/oreslang-llvmc")
set(ENV{ORES_NO_GC_IR_AUDIT} "${BUILD}/oreslang-no-gc-ir-audit")
set(ENV{CLANG} "${CLANG}")
set(failures 0)

function(fail_case message)
  message(SEND_ERROR "${message}")
  math(EXPR n "${failures} + 1")
  set(failures ${n} PARENT_SCOPE)
endfunction()

# name: case id; source: .atto entry; expected_exit: exact status or "nonzero".
function(run_case name source expected_exit)
  get_filename_component(base "${source}" NAME_WE)
  get_filename_component(dir "${source}" DIRECTORY)
  set(binary "${work}/${name}")
  execute_process(
    COMMAND bash "${ROOT}/scripts/compile-aot.sh" "${source}" "${binary}"
    RESULT_VARIABLE compiled OUTPUT_VARIABLE ignored ERROR_VARIABLE compile_err
    TIMEOUT 120)
  if(NOT compiled MATCHES "^[0-9]+$" OR NOT compiled EQUAL 0)
    fail_case("${name}: compile failed: ${compile_err}")
    set(failures ${failures} PARENT_SCOPE)
    return()
  endif()
  # Output is captured through a pipe: the native console runtime only admits
  # non-blocking pipes, sockets or terminals as stdout.
  execute_process(COMMAND "${binary}" RESULT_VARIABLE status
    OUTPUT_VARIABLE stdout ERROR_VARIABLE stderr TIMEOUT 30)
  file(READ "${dir}/${base}.expected" expected)
  set(case_failures ${failures})
  if(NOT stdout STREQUAL expected)
    fail_case("${name}: stdout mismatch\n--- expected\n${expected}--- actual\n${stdout}--- stderr\n${stderr}")
  endif()
  if(expected_exit STREQUAL "nonzero")
    # CMake returns a descriptive string for a signal, timeout or launch error.
    # Permit the expected abort or a nonzero process exit, not a hung/missing guest.
    if(status MATCHES "^[0-9]+$")
      if(status EQUAL 0)
        fail_case("${name}: expected a nonzero (panic) exit, got 0")
      endif()
    elseif(NOT status STREQUAL "Subprocess aborted")
      fail_case("${name}: expected panic termination, got ${status}")
    endif()
  elseif(NOT status STREQUAL expected_exit)
    fail_case("${name}: exit ${status}, expected ${expected_exit}; stderr: ${stderr}")
  endif()
  set(failures ${failures} PARENT_SCOPE)
  if(failures EQUAL case_failures)
    message(STATUS "PASS ${name}")
  endif()
endfunction()

# Negative case: compiler must reject `text` with a diagnostic containing `needle`.
function(reject_case name text needle)
  set(dir "${work}/${name}")
  file(MAKE_DIRECTORY "${dir}")
  file(WRITE "${dir}/main.atto" "${text}")
  file(WRITE "${dir}/lib.atto"
    "pub fnc shown(int x): int { return x; }\nfnc hidden(int x): int { return x; }\n")
  execute_process(COMMAND "${BUILD}/oreslang-llvmc" "${dir}/main.atto"
    RESULT_VARIABLE status OUTPUT_VARIABLE stdout ERROR_VARIABLE stderr
    WORKING_DIRECTORY "${dir}" TIMEOUT 20)
  if(NOT status MATCHES "^[0-9]+$" OR status EQUAL 0 OR NOT stdout STREQUAL "")
    fail_case("${name}: expected compiler rejection, got status ${status}")
  else()
    string(FIND "${stderr}" "${needle}" at)
    if(at EQUAL -1)
      fail_case("${name}: expected diagnostic containing '${needle}', got: ${stderr}")
    else()
      message(STATUS "PASS ${name}")
    endif()
  endif()
  set(failures ${failures} PARENT_SCOPE)
endfunction()

# Verify target-specific fail-closed admission before LLVM IR can be emitted.
# Profile checks must not count a generic parse failure as a valid rejection:
# the emitted diagnostic must name the unsupported safety proof.
function(reject_target_case name text needle)
  set(dir "${work}/${name}")
  file(MAKE_DIRECTORY "${dir}")
  file(WRITE "${dir}/main.atto" "${text}")
  execute_process(
    COMMAND "${BUILD}/oreslang-llvmc" ${ARGN} "${dir}/main.atto"
    RESULT_VARIABLE status OUTPUT_VARIABLE stdout ERROR_VARIABLE stderr
    WORKING_DIRECTORY "${dir}" TIMEOUT 20)
  if(NOT status MATCHES "^[0-9]+$" OR status EQUAL 0 OR NOT stdout STREQUAL "")
    fail_case("${name}: expected target rejection, got status ${status}")
  else()
    string(FIND "${stderr}" "${needle}" at)
    if(at EQUAL -1)
      fail_case("${name}: expected target admission diagnostic '${needle}', got ${stderr}")
    else()
      message(STATUS "PASS ${name}")
    endif()
  endif()
  set(failures ${failures} PARENT_SCOPE)
endfunction()

run_case(end_scalar_newline "${fixtures}/end_scalar_newline.atto" 42)
run_case(end_scalar_marker "${fixtures}/end_scalar_marker.atto" 42)
run_case(if_then "${fixtures}/if_then.atto" 0)
run_case(ifnot_unless "${fixtures}/ifnot_unless.atto" 0)
run_case(stdout_write "${fixtures}/stdout_write.atto" 0)
run_case(expect_ok "${fixtures}/expect_ok.atto" 42)
run_case(expect_err "${fixtures}/expect_err.atto" nonzero)
run_case(import_fnc "${fixtures}/import_fnc/main.atto" 0)
run_case(attolang_equality "${fixtures}/attolang_equality.atto" 0)
run_case(do_ifnot_unless "${fixtures}/do_ifnot_unless.atto" 7)
# Recover the Boolean-domain coverage from historical #788 without replacing
# current-main parser logic. Both statement aliases and value aliases must
# produce the same result as ordinary if with explicit negation.
file(WRITE "${work}/negated_truth_table.atto" [=[
fnc by_ifnot(bool flag): int {
  do ifnot flag then return 1; else return 0; fi
  return 9;
}
fnc by_unless(bool flag): int {
  do unless flag then return 1; else return 0; fi
  return 9;
}
fnc by_value(bool flag): int {
  return unless flag then 1 else 0 fi;
}
fnc by_if(bool flag): int {
  do if !flag then return 1; else return 0; fi
  return 9;
}
pub fnc main(): int {
  val int nf = by_ifnot(false);
  val int nt = by_ifnot(true);
  val int uf = by_unless(false);
  val int ut = by_unless(true);
  val int vf = by_value(false);
  val int vt = by_value(true);
  val int rf = by_if(false);
  val int rt_result = by_if(true);
  do if nf != 1 then return 1; fi
  do if nt != 0 then return 2; fi
  do if uf != rf then return 3; fi
  do if ut != rt_result then return 4; fi
  do if vf != rf then return 5; fi
  do if vt != rt_result then return 6; fi
  return 42;
}
]=])
file(WRITE "${work}/negated_truth_table.expected" "")
run_case(negated_truth_table "${work}/negated_truth_table.atto" 42)
# A numeric predicate must not be accepted as truthy, including in value
# position. Require the typed LogicalNot diagnostic rather than a parse error.
foreach(alias IN ITEMS ifnot unless)
  foreach(value IN ITEMS 0 1 -1)
    reject_case("${alias}_integer_${value}"
      "pub fnc main(): int { do ${alias} ${value} then return 1; else return 0; fi return 9; }\n"
      "logical '!' requires bool, got int")
    reject_case("${alias}_value_integer_${value}"
      "pub fnc main(): int { return ${alias} ${value} then 1 else 0 fi; }\n"
      "logical '!' requires bool, got int")
  endforeach()
endforeach()
run_case(do_ifnot_loop_break "${fixtures}/do_ifnot_loop_break.atto" 3)
run_case(do_unless_loop_break "${fixtures}/do_unless_loop_break.atto" 4)
run_case(do_ifnot_nested_loops "${fixtures}/do_ifnot_nested_loops.atto" 2)
run_case(loop_bodies "${fixtures}/loop_bodies.atto" 42)
run_case(general_loops "${fixtures}/general_loops.atto" 42)
run_case(loop_owners "${fixtures}/loop_owners.atto" 42)
run_case(inline_modules "${fixtures}/inline_modules.atto" 42)
run_case(sum_match "${fixtures}/sum_match.atto" 42)
run_case(sum_match_once "${fixtures}/sum_match_once.atto" 42)
# Real compiler + LLVM IR + clang + process exit status, not parser-only fixtures.
run_case(comma_body_fnc_routine "${fixtures}/comma_body_fncs.atto" 42)
run_case(comma_body_mtd "${fixtures}/comma_body_methods.atto" 42)
run_case(comma_body_named_pipe "${fixtures}/comma_body_named_pipe.atto" 42)


# Strict native scalar equality enforces identical operand types. The
# accepted aliases are all lowered to static comparison instructions.
reject_case(comma_body_trailing
  "fnc main() -> int :: int x = 5, end\n"
  "requires item after ','")
reject_case(comma_body_empty
  "fnc main() -> int :: int x = 5,, x end\n"
  "empty item")

# The native scalar compiler has no checked lambda closure/tuple stage ABI.
# Require the specific typed lowering rejection, not arbitrary syntax failure.
reject_case(comma_lambda_not_lowered
  "fnc main() -> int :: val int x = 5, x |> |n| => int -> n + 1 end\n"
  "NATIVE_INLINE_LAMBDA_UNSUPPORTED")
reject_case(typed_inline_lambda_not_lowered
  "fnc main(): int { val int f = || => int -> 42; return f(); }\n"
  "NATIVE_LAMBDA_CLOSURE_UNSUPPORTED")

reject_case(equality_alias_mixed_bool_int
  "fnc main(): int { if 7 !eq true then return 1; else return 0; fi }\n"
  "equality operands require the same scalar type")
reject_case(equality_keyword_mixed_bool_int
  "fnc main(): int { if 7 neq true then return 1; else return 0; fi }\n"
  "equality operands require the same scalar type")
reject_case(equality_alias_split
  "fnc main(): int { if 7 ! eq 8 then return 1; else return 0; fi }\n"
  "expected")

reject_case(end_scalar_compact_missing_delimiter
  "fnc add_one(int x) -> int return x + 1; end\nfnc main(): int { return add_one(41); }\n"
  "native compact end-delimited callable requires '::'")
reject_case(end_scalar_reject_unlowered_if
  "fnc add_one(int x) -> int :: if x > 0 then return x + 1; fi end\nfnc main(): int { return add_one(41); }\n"
  "value if/ifnot/unless branch must produce a value")
reject_case(end_scalar_reject_missing_end
  "fnc add_one(int x) -> int :: return x + 1;\n"
  "native comma expression body requires a single terminal result")
reject_case(import_private_fnc
  "import fnc hidden from \"./lib\";\nfnc main(): int { return hidden(1); }\n"
  "unknown or private imported function 'hidden'")
reject_case(import_unknown_fnc
  "import fnc missing from \"./lib\";\nfnc main(): int { return missing(1); }\n"
  "unknown or private imported function 'missing'")
reject_case(import_fnc_local_conflict
  "import fnc shown from \"./lib\";\nfnc shown(int x): int { return x; }\nfnc main(): int { return shown(1); }\n"
  "imported function conflicts with local function 'shown'")
reject_case(import_fnc_duplicate
  "import fnc shown from \"./lib\";\nimport fnc shown from \"./lib\";\nfnc main(): int { return shown(1); }\n"
  "duplicate imported function binding 'shown'")
reject_case(import_fnc_list_alias
  "import fnc shown, hidden as both from \"./lib\";\nfnc main(): int { return 0; }\n"
  "named import aliases require exactly one selected name")
reject_case(expect_non_literal
  "fnc main(): int {\n  val Result<int, String> r = Ok(1);\n  val String m = \"x\";\n  return r.expect(m);\n}\n"
  "expect requires a string literal message")
reject_case(stdout_write_two_args
  "fnc main(): void {\n  stdio.stdout.write(\"a\", \"b\");\n  return;\n}\n"
  "stdio.stdout.write takes exactly one argument")
reject_case(stdout_unknown_member
  "fnc main(): void {\n  stdio.stdout.flush(\"a\");\n  return;\n}\n"
  "unsupported native stdio.stdout operation")
reject_case(loop_local_ends_with_body
  "pub fnc main(): int { loop { let int inner = 1; break; } return inner; }\n"
  "unknown parameter 'inner'")
reject_case(loop_local_shadows_outer
  "pub fnc main(): int { let int n = 0; loop { let int n = 1; break; } return n; }\n"
  "duplicate branch-local name 'n'")
# A break or continue must not carry a move of an outer value out of the loop.
reject_case(loop_break_after_outer_move
  "pub fnc main(): int { let int score = 42; let int got = 0; loop { got = rt take score; break; } return got; }\n"
  "break/continue must preserve outer owners and loans")
reject_case(loop_continue_after_outer_move
  "pub fnc main(): int { let int score = 42; let int got = 0; for (let int i = 0; i < 2; set i <- i + 1) { got = rt take score; continue; } return got; }\n"
  "break/continue must preserve outer owners and loans")
reject_case(for_of_writes_borrowed_array
  "pub fnc main(): int { let mut Array<int> v = new Array<int>(); v.add(1); for (const x of v) { v.add(x); break; } return 0; }\n"
  "conflicts with active class loan")
# match on Option/Result: both variants, each once, and only payloads we can hold.
reject_case(sum_match_missing_variant
  "fnc f(Option<int> x): int { match x over on Some(v) -> { return v; } end return 0; }\nfnc main(): int { return f(None); }\n"
  "must cover both variants")
reject_case(sum_match_duplicate_variant
  "fnc f(Option<int> x): int { match x over on Some(v) -> { return v; } on Some(w) -> { return w; } on None -> { return 0; } end }\nfnc main(): int { return f(None); }\n"
  "duplicate native match pattern 'Some'")
reject_case(sum_match_mixed_families
  "fnc f(Option<int> x): int { match x over on Some(v) -> { return v; } on Err(e) -> { return e; } end }\nfnc main(): int { return f(None); }\n"
  "cannot mix Option and Result patterns")
reject_case(sum_match_wrong_family
  "fnc f(Option<int> x): int { match x over on Ok(v) -> { return v; } on Err(e) -> { return e; } end }\nfnc main(): int { return f(None); }\n"
  "unsupported native sum method or arity")
reject_case(sum_match_wildcard_first
  "fnc f(Option<int> x): int { match x over on Some(v) -> { return v; } on _ -> { return 0; } on None -> { return 1; } end }\nfnc main(): int { return f(None); }\n"
  "wildcard arm must be last")
reject_case(sum_match_guard
  "fnc f(Option<int> x): int { match x over on Some(v) when v > 1 -> { return v; } on _ -> { return 0; } end }\nfnc main(): int { return f(None); }\n"
  "guards, aliases and typed arms are unsupported")
reject_case(sum_match_nested_pattern
  "fnc f(Option<int> x): int { match x over on Some(Some(v)) -> { return v; } on _ -> { return 0; } end }\nfnc main(): int { return f(None); }\n"
  "expected non-keyword identifier")
reject_case(sum_match_payload_escapes
  "fnc f(Option<int> x): int { match x over on Some(v) -> { } on None -> { } end return v; }\nfnc main(): int { return f(None); }\n"
  "unknown parameter 'v'")
reject_case(sum_match_one_arm_falls_through
  "fnc f(Option<int> x): int { match x over on Some(v) -> { return v; } on None -> { } end }\nfnc main(): int { return f(None); }\n"
  "RETURN_EXPLICIT_REQUIRED")
reject_case(sum_match_scalar_subject
  "fnc f(int x): int { match x over on Some(v) -> { return v; } on None -> { return 0; } end }\nfnc main(): int { return f(1); }\n"
  "native match needs an Option or Result subject")
reject_case(sum_match_payload_type
  "fnc f(Option<bool> x): int { match x over on Some(v) -> { return v; } on None -> { return 0; } end }\nfnc main(): int { return f(None); }\n"
  "structured return requires int, got bool")

# A module that shares its file keeps its members private and its name unique.
reject_case(inline_module_private_member
  "define module A as\n  fnc secret(): int { return 1; }\nend\nfnc main(): int { return A.secret(); }\n"
  "imported function is private: 'A.secret'")
reject_case(inline_module_unqualified_member
  "define module A as\n  pub fnc one(): int { return 1; }\nend\nfnc main(): int { return one(); }\n"
  "unknown function")
reject_case(inline_module_cannot_see_file_functions
  "define module A as\n  pub fnc one(): int { return helper(); }\nend\nfnc helper(): int { return 1; }\nfnc main(): int { return A.one(); }\n"
  "unknown function")
reject_case(inline_module_duplicate
  "define module A as\n  pub fnc one(): int { return 1; }\nend\ndefine module A as\n  pub fnc two(): int { return 2; }\nend\nfnc main(): int { return A.one(); }\n"
  "duplicate module 'A'")
reject_case(inline_module_name_shadowed
  "define module A as\n  pub fnc one(): int { return 1; }\nend\nfnc main(): int { val int A = 2; return A; }\n"
  "cannot be shadowed: 'A'")
# The error is on the last line; its byte offset must count the module's text.
reject_case(inline_module_error_offset
  "define module A as\n  pub fnc one(): int { return 1; }\nend\nfnc main(): int { return ]; }\n"
  "at byte 83")

# Loop bodies (atto-spec 27): one closing word, no empty condition, no post-test
# suffix read as a second loop, and the same purity rule for every spelling.
reject_case(loop_body_missing_close
  "pub fnc main(): int { let int i = 0; while i < 3 do i = i + 1; return i; }\n"
  "expected 'end'")
reject_case(loop_body_two_closes
  "pub fnc main(): int { loop do { break; } end return 0; }\n"
  "expected")
reject_case(while_empty_condition
  "pub fnc main(): int { while () { } return 0; }\n"
  "while requires a condition")
reject_case(while_integer_condition
  "pub fnc main(): int { let int i = 0; while 1 do i = i + 1; done return i; }\n"
  "native if condition")
reject_case(while_writes_parameter
  "fnc f(int n): int { while n > 0 do n = n - 1; done return n; }\npub fnc main(): int { return f(3); }\n"
  "E_IMMUTABLE_REBIND")
reject_case(loop_post_test_suffix
  "pub fnc main(): int { let int i = 0; loop { i = i + 1; break; } while (i < 3); return i; }\n"
  "native post-test loop is unsupported")
reject_case(break_needs_loop
  "pub fnc main(): int { let int n = 0; for (let int i = 0; i < 3; set i <- i + 1) do set n <- i; done if true do break; fi return n; }\n"
  "break/continue requires an enclosing loop")
reject_target_case(while_denied_hard_rt
  "pub fnc main(): int { let int i = 0; while i < 3 do i = i + 1; done return i; }\n"
  "requires WCET/termination" "--profile=native-hard-rt")
reject_target_case(while_denied_wasm32
  "pub fnc main(): int { let int i = 0; while i < 3 do i = i + 1; done return i; }\n"
  "requires WCET/termination" "--target=wasm32")
reject_target_case(while_denied_cortex_m
  "pub fnc main(): int { let int i = 0; while i < 3 do i = i + 1; done return i; }\n"
  "requires WCET/termination" "--target=thumbv7m-none-eabi")
reject_case(scalar_loop_rejects_unscoped_continue
  "pub fnc main(): int { do ifnot false then continue; fi return 0; }\n"
  "break/continue requires an enclosing loop")
reject_target_case(scalar_loop_denied_hard_rt
  "pub fnc main(): int { loop { break; } return 0; }\n"
  "requires WCET/termination" "--profile=native-hard-rt")
reject_target_case(scalar_loop_denied_wasm32
  "pub fnc main(): int { loop { break; } return 0; }\n"
  "requires WCET/termination" "--target=wasm32")
reject_target_case(scalar_loop_denied_cortex_m
  "pub fnc main(): int { loop { break; } return 0; }\n"
  "requires WCET/termination" "--target=thumbv7m-none-eabi")

reject_case(ifnot_break_requires_native_continuation
  "pub fnc main(): int { do ifnot false then break; fi return 0; }\n"
  "break/continue requires an enclosing loop")
reject_case(unless_value_break_not_an_expression
  "pub fnc main(): int { return unless true then break else 7 fi; }\n"
  "value if/ifnot/unless branch must produce a value")
reject_case(ifnot_missing_else_value
  "pub fnc main(): int { return ifnot false then 7 fi; }\n"
  "expected 'else'")

reject_case(if_semicolon_requires_then
  "fnc main(): int {\n  if 1 == 1; return 1; fi\n  return 0;\n}\n"
  "expected 'then'")
reject_case(ifnot_reject_integer
  "fnc main(): int { ifnot 1 then return 1; else return 0; fi }\n"
  "logical '!' requires bool")
reject_case(unless_reject_integer
  "fnc main(): int { unless 1 then return 1; else return 0; fi }\n"
  "logical '!' requires bool")

# Canonical suffix-do statements must retain strict Boolean admission.
reject_case(if_suffix_do_reject_integer
  "fnc main(): int { if 1 do return 1; else return 0; fi }\n"
  "native if condition")
reject_case(ifnot_suffix_do_reject_integer
  "fnc main(): int { ifnot 1 do return 1; else return 0; fi }\n"
  "logical '!' requires bool")
reject_case(unless_suffix_do_reject_integer
  "fnc main(): int { unless 1 do return 1; else return 0; fi }\n"
  "logical '!' requires bool")


# Strict closed-world AOT regression lane. These are real oreslang-llvmc
# compiler rejections, not a source-text grep or host-only reference model.
# The JS/GraalVM/NativeAOT runtime profiles are validated separately.
# Use broad diagnostic-presence here: exact message strings may legitimately
# differ as the typed frontend becomes more precise, but the compiler must
# NEVER emit executable LLVM IR or silently accept runtime code generation.
function(reject_closed_world_case name text)
  set(dir "${work}/closed-world-${name}")
  file(MAKE_DIRECTORY "${dir}")
  file(WRITE "${dir}/main.atto" "${text}")
  execute_process(
    COMMAND "${BUILD}/oreslang-llvmc" "${dir}/main.atto"
    RESULT_VARIABLE status
    OUTPUT_VARIABLE stdout
    ERROR_VARIABLE stderr
    WORKING_DIRECTORY "${dir}"
    TIMEOUT 20)
  if(NOT status MATCHES "^[0-9]+$" OR status EQUAL 0)
    fail_case("${name}: closed-world rejection missing (compiler status ${status})")
  elseif(NOT stdout STREQUAL "")
    fail_case("${name}: invalid dynamic source emitted LLVM IR on stdout")
  elseif(stderr STREQUAL "")
    fail_case("${name}: rejection had no diagnostic on stderr")
  else()
    # Any accidental emitted LLVM/native sidecar must be inside the isolated
    # working directory and must cause a negative compilation test failure.
    file(GLOB emitted "${dir}/*.ll" "${dir}/*.bc" "${dir}/*.o"
      "${dir}/*.obj" "${dir}/*.s" "${dir}/*.exe")
    if(emitted)
      fail_case("${name}: invalid source emitted a code artifact: ${emitted}")
    else()
      message(STATUS "PASS closed-world ${name}")
    endif()
  endif()
  set(failures ${failures} PARENT_SCOPE)
endfunction()

reject_closed_world_case(runtime_eval
  "fnc main(): int { return eval(42); }\n")
reject_closed_world_case(runtime_function_factory
  "fnc main(): int { return Function(42); }\n")
reject_closed_world_case(unknown_runtime_class
  "fnc main(): int { return new RuntimeProxy(); }\n")
reject_closed_world_case(unregistered_reflection
  "fnc main(): int { return Reflect.get(1); }\n")
reject_closed_world_case(runtime_nested_class
  "fnc main(): int { define class Mutable as end; return 0; }\n")

if(failures GREATER 0)
  message(FATAL_ERROR "atto parity syntax: ${failures} failure(s)")
endif()
message(STATUS "atto parity syntax: all cases passed")
