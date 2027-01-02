# '/' on two ints is an error in the typed-overflow profile, and
# Integer.div_trunc is whole-number division.
function(compile name quotient)
    set(source "${WORK}/typed-overflow-int-division-${name}.atto")
    file(WRITE "${source}" "fnc q(int a, int b): int { return ${quotient}; }
pub fnc main(): int {
  try { return q(7, 2); } catch (e) {
    if e is type ArithmeticOverflowError { return 9; } else { throw e; }
  } finally { }
}
")
    execute_process(COMMAND "${COMPILER}" --typed-overflow-recovery-v1 "${source}"
        RESULT_VARIABLE status OUTPUT_VARIABLE ir ERROR_VARIABLE error)
    set(status "${status}" PARENT_SCOPE)
    set(ir "${ir}" PARENT_SCOPE)
    set(error "${error}" PARENT_SCOPE)
endfunction()

compile(trunc "Integer.div_trunc(a, b)")
if(NOT status EQUAL 0 OR NOT ir MATCHES "sdiv i64")
    message(FATAL_ERROR "Integer.div_trunc was not compiled: ${error}")
endif()
compile(slash "a / b")
if(status EQUAL 0 OR NOT ir STREQUAL "" OR NOT error MATCHES "E_INT_DIVISION")
    message(FATAL_ERROR "'/' on two ints was not refused: ${error}")
endif()
