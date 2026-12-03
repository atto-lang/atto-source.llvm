# Compile the real AttoLang trap-int guest via the production oreslang-llvmc
# and source-owned audited AOT driver, then execute at Clang O0 and O2.
# This proves ONLY the restricted, nonthrowing Result<int, Error> guest slice.
cmake_minimum_required(VERSION 3.20)
foreach(var ORES_TRAP_LLVM_CLI ORES_TRAP_SOURCE ORES_TRAP_AOT_SCRIPT ORES_TRAP_AUDITOR)
    if(NOT DEFINED ${var} OR NOT EXISTS "${${var}}")
        message(FATAL_ERROR "missing required real-native test input: ${var}")
    endif()
endforeach()
if(NOT DEFINED ORES_TRAP_CLANG OR ORES_TRAP_CLANG STREQUAL "")
    message(FATAL_ERROR "missing Clang for actual native guest execution")
endif()

# Each CTest case owns its artifact directory; parallel jobs cannot
# accidentally execute an executable from a different fixture.
if(NOT DEFINED ORES_TRAP_CASE)
    set(ORES_TRAP_CASE "scalar")
endif()
if(NOT ORES_TRAP_CASE MATCHES "^(scalar|ok|err|nested|whitespace|arithmetic_add|arithmetic_sub|arithmetic_mul|arithmetic_neg|arithmetic_nested_overflow|arithmetic_rem_zero|arithmetic_mod_zero|arithmetic_rem_signed|arithmetic_mod_signed|arithmetic_rem_min|arithmetic_mod_min|arithmetic_div_zero|arithmetic_div_overflow|arithmetic_div_signed|arithmetic_div_precedence|numeric_error_identity|option_projection)$")
    message(FATAL_ERROR "unknown native trap test case")
endif()
# Check the actual compiler output for the stable nominal arithmetic ID.
# Guest exit checks independently establish the taken Err path at O0/O2.
if(ORES_TRAP_CASE MATCHES "^arithmetic_")
    execute_process(COMMAND "${ORES_TRAP_LLVM_CLI}" "${ORES_TRAP_SOURCE}"
        RESULT_VARIABLE ir_status OUTPUT_VARIABLE arithmetic_ir ERROR_VARIABLE ir_error
        TIMEOUT 30)
    if(NOT "${ir_status}" STREQUAL "0" OR
            NOT arithmetic_ir MATCHES "trap.arithmetic.err" OR
            NOT arithmetic_ir MATCHES "65537")
        message(FATAL_ERROR "missing real native arithmetic error edge/ID: ${ir_error}")
    endif()
endif()
# Require the actual zero-divisor predecessor and matching ID in the
# emitted Result error phi. This complements, not replaces, guest execution.
if(ORES_TRAP_CASE MATCHES "^arithmetic_(rem|mod|div)_")
    if(NOT arithmetic_ir MATCHES "br i1[^\n]*trap.division.zero.err" OR
            NOT arithmetic_ir MATCHES "65538, %trap.division.zero.err")
        message(FATAL_ERROR "missing checked divisor branch or nominal error ID 65538")
    endif()
endif()
# The status-only projection must not materialize the intermediate Result.
if(ORES_TRAP_CASE STREQUAL "option_projection")
    execute_process(COMMAND "${ORES_TRAP_LLVM_CLI}" "${ORES_TRAP_SOURCE}"
        RESULT_VARIABLE projection_status OUTPUT_VARIABLE projection_ir ERROR_VARIABLE projection_error
        TIMEOUT 30)
    if(NOT "${projection_status}" STREQUAL "0" OR
            NOT projection_ir MATCHES "sum.tag.valid")
        message(FATAL_ERROR "missing checked Option projection IR: ${projection_error}")
    endif()
    # Two Option constructors are the only record_new calls expected in this fixture.
    string(REGEX MATCHALL "call[^\n]*@ores_[A-Za-z0-9_]*record_new[^(]*\\(" record_calls "${projection_ir}")
    list(LENGTH record_calls record_count)
    if(NOT record_count EQUAL 2)
        message(FATAL_ERROR "expected exactly two original Option allocations, found ${record_count}")
    endif()
endif()
set(work "${CMAKE_CURRENT_BINARY_DIR}/native_trap_int_aot_exec_${ORES_TRAP_CASE}")
file(REMOVE_RECURSE "${work}")
file(MAKE_DIRECTORY "${work}")
foreach(level IN ITEMS 0 2)
    set(out "${work}/trap_guest_O${level}")
    execute_process(
        COMMAND "${CMAKE_COMMAND}" -E env
            "ORESLANG_LLVMC=${ORES_TRAP_LLVM_CLI}"
            "ORES_NO_GC_IR_AUDIT=${ORES_TRAP_AUDITOR}"
            "ORESLANG_LLVM_AOT_OPT_LEVEL=${level}"
            "CLANG=${ORES_TRAP_CLANG}"
            bash "${ORES_TRAP_AOT_SCRIPT}" "${ORES_TRAP_SOURCE}" "${out}"
        RESULT_VARIABLE status OUTPUT_VARIABLE stdout ERROR_VARIABLE stderr
        TIMEOUT 120)
    if(NOT "${status}" STREQUAL "0" OR NOT EXISTS "${out}")
        message(FATAL_ERROR "real native trap guest AOT O${level} failed: ${status} ${stderr}")
    endif()
    # Oreslang main(): int returns the native process's actual exit status.
    # A fake host evaluator, absent binary or scalar-only compiler will fail.
    execute_process(
        COMMAND "${out}"
        RESULT_VARIABLE guest_exit OUTPUT_VARIABLE guest_stdout
        ERROR_VARIABLE guest_stderr TIMEOUT 15)
    if(NOT "${guest_exit}" STREQUAL "42")
        message(FATAL_ERROR
            "compiled native trap guest O${level} expected exit 42, got '${guest_exit}' stdout='${guest_stdout}' stderr='${guest_stderr}'")
    endif()
endforeach()
message(STATUS "LLVM_TRAP_NATIVE_GUEST_O0_O2_PASS case=${ORES_TRAP_CASE} (NOT nested payload/throw parity)")
