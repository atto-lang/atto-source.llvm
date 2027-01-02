# atto-spec 29: a guard's failure block, `{ ... }` or `else ... end`, leaves the
# guard on every path by a return, or by a break or continue for a loop around it.
file(MAKE_DIRECTORY "${WORK}")

function(compile name source)
    file(WRITE "${WORK}/${name}.atto" "${source}\n")
    execute_process(COMMAND "${COMPILER}" "${WORK}/${name}.atto"
        RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE err TIMEOUT 20)
    set(rc "${rc}" PARENT_SCOPE)
    set(out "${out}" PARENT_SCOPE)
    set(err "${err}" PARENT_SCOPE)
endfunction()

function(runs name expected source)
    compile("${name}" "${source}")
    if(NOT rc STREQUAL "0")
        message(FATAL_ERROR "${name}: rejected: ${err}")
    endif()
    file(WRITE "${WORK}/${name}.ll" "${out}")
    execute_process(COMMAND "${CLANG}" -O0 -Wno-override-module "-I${INCLUDE}"
            "${WORK}/${name}.ll" ${RUNTIME} -o "${WORK}/${name}"
        RESULT_VARIABLE rc ERROR_VARIABLE err TIMEOUT 60)
    if(NOT rc STREQUAL "0")
        message(FATAL_ERROR "${name}: link failed: ${err}")
    endif()
    execute_process(COMMAND "${WORK}/${name}" RESULT_VARIABLE rc OUTPUT_VARIABLE out TIMEOUT 20)
    if(NOT rc STREQUAL "0" OR NOT out STREQUAL expected)
        message(FATAL_ERROR "${name}: exited ${rc}: ${out}")
    endif()
endfunction()

function(rejects name diagnostic source)
    compile("${name}" "${source}")
    if(NOT rc STREQUAL "1" OR NOT out STREQUAL "" OR NOT err MATCHES "${diagnostic}")
        message(FATAL_ERROR "${name}: expected ${diagnostic}: ${rc} ${out} ${err}")
    endif()
endfunction()

set(falls_through "guard failure block must terminate on every path")
set(no_loop "break/continue requires an enclosing loop")

# Every case holds for both spellings.
foreach(form brace keyword)
    if(form STREQUAL "brace")
        set(open "{")
        set(close "}")
    else()
        set(open "else")
        set(close "end")
    endif()

    runs(${form}_exits "7\n42\n3\n12\n5\n2\n" "
fnc pick(bool ready): int { guard ready ${open} return 7; ${close} return 42; }
fnc count(int limit): int {
  let int n = 0;
  loop { guard n < limit ${open} break; ${close} set n <- n + 1; }
  return n;
}
fnc skip(): int {
  let int n = 0;
  let int sum = 0;
  while n < 5 {
    set n <- n + 1;
    guard n > 2 ${open} continue; ${close}
    set sum <- sum + n;
  }
  return sum;
}
fnc either(int limit): int {
  let int n = 0;
  loop {
    set n <- n + 1;
    guard n > limit ${open} if n == 5 { break; } else { continue; } ${close}
    return 0;
  }
  return n;
}
fnc nested(bool outer): int {
  if outer then guard true ${open} return 1; ${close} else return 3; fi
  return 2;
}
pub fnc main(): int {
  stdio.println(pick(false)); stdio.println(pick(true));
  stdio.println(count(3)); stdio.println(skip()); stdio.println(either(9));
  stdio.println(nested(true));
  return 0;
}")

    rejects(${form}_no_exit "${falls_through}"
        "pub fnc main(): int { guard true ${open} let int x = 1; ${close} return 42; }")
    rejects(${form}_one_arm "${falls_through}"
        "pub fnc main(): int { loop { guard false ${open} if true { break; } ${close} return 1; } return 0; }")
    rejects(${form}_inner_break "${falls_through}"
        "pub fnc main(): int { loop { guard false ${open} loop { break; } ${close} return 1; } return 0; }")
    rejects(${form}_break_without_loop "${no_loop}"
        "pub fnc main(): int { guard false ${open} break; ${close} return 0; }")
    rejects(${form}_continue_without_loop "${no_loop}"
        "pub fnc main(): int { guard false ${open} continue; ${close} return 0; }")
endforeach()

rejects(brace_closed_by_end "." "pub fnc main(): int { guard false { return 7; end return 0; }")
rejects(keyword_closed_by_brace "expected 'end'" "pub fnc main(): int { guard false else return 7; } return 0; }")
rejects(keyword_closed_by_done "expected 'end'" "pub fnc main(): int { guard false else return 7; done return 0; }")
rejects(second_else "guard has no else or fi" "pub fnc main(): int { guard false { return 7; } else return 9; end return 0; }")
