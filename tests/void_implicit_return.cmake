# Void bodies may end without `return;`. Each accepted body must compile to the
# same IR as the body with an explicit final `return;`, so cleanup is the same.
file(MAKE_DIRECTORY "${WORK}")

set(prelude [=[
define class Cell as pub let mut int value=42; end
fnc note(int n): int { stdio.println(n); return n; }
]=])

function(compile name source)
    file(WRITE "${WORK}/${name}.atto" "${prelude}${source}\n")
    execute_process(COMMAND "${COMPILER}" "${WORK}/${name}.atto"
        RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE err TIMEOUT 20)
    set(rc "${rc}" PARENT_SCOPE)
    set(out "${out}" PARENT_SCOPE)
    set(err "${err}" PARENT_SCOPE)
endfunction()

function(same_ir name body)
    # The padding keeps source offsets equal.
    set(end "pub fnc main(): int { f(1); f(0); return 0; }")
    compile("${name}" "fnc f(int n): void { ${body}        }\n${end}")
    if(NOT rc STREQUAL "0")
        message(FATAL_ERROR "${name}: rejected: ${err}")
    endif()
    set(implicit "${out}")
    compile("${name}" "fnc f(int n): void { ${body} return;}\n${end}")
    if(NOT rc STREQUAL "0" OR NOT out STREQUAL implicit)
        message(FATAL_ERROR "${name}: IR differs from the explicit return: ${err}")
    endif()
endfunction()

function(rejects name diagnostic source)
    compile("${name}" "${source}")
    if(NOT rc STREQUAL "1" OR NOT out STREQUAL "" OR NOT err MATCHES "${diagnostic}")
        message(FATAL_ERROR "${name}: expected ${diagnostic}: ${rc} ${out} ${err}")
    endif()
endfunction()

same_ir(empty "")
same_ir(call "stdio.println(n);")
same_ir(branch "if n > 0 { stdio.println(n); }")
same_ir(early_return "if n > 0 { return; } stdio.println(n);")
same_ir(nested_return "if n > 0 { if n > 5 { return; } stdio.println(n); } note(n);")
same_ir(guard "guard n > 0 { return; } stdio.println(n);")
same_ir(loop "for (let int i = 0; i < n; set i <- i + 1) { stdio.println(i); }")
same_ir(owned_class "let Cell c = new Cell(); stdio.println(c.value);")
same_ir(owned_array "let mut Array<int> a = new Array<int>(); a.add(n); stdio.println(a.get(0));")
same_ir(deferred "let mut Cell c = new Cell(); defer c.value = note(n); if n > 0 { return; } note(9);")

# Run one program, including a body where every path returns.
compile(program [=[
fnc empty(): void { }
fnc arms(int n): void { if n > 0 { note(1); return; } else { note(2); return; } }
fnc early(int n): void { if n > 0 { note(3); return; } note(4); }
fnc down(int n): void { if n > 0 { note(n); down(n - 1); } }
pub fnc main(): int { empty(); arms(1); arms(0); early(1); early(0); down(2); return 0; }
]=])
if(NOT rc STREQUAL "0")
    message(FATAL_ERROR "program: rejected: ${err}")
endif()
file(WRITE "${WORK}/program.ll" "${out}")
execute_process(COMMAND "${CLANG}" -O0 -Wno-override-module "-I${INCLUDE}"
        "${WORK}/program.ll" ${RUNTIME} -o "${WORK}/program"
    RESULT_VARIABLE rc ERROR_VARIABLE err TIMEOUT 60)
if(NOT rc STREQUAL "0")
    message(FATAL_ERROR "program: link failed: ${err}")
endif()
execute_process(COMMAND "${WORK}/program" RESULT_VARIABLE rc OUTPUT_VARIABLE out TIMEOUT 20)
if(NOT rc STREQUAL "0" OR NOT out STREQUAL "1\n2\n3\n4\n2\n1\n")
    message(FATAL_ERROR "program: exited ${rc}: ${out}")
endif()

rejects(int_empty "missing final return" "fnc f(): int { }\npub fnc main(): int { return f(); }")
rejects(bool_falls_through "missing final return" "fnc f(): bool { note(1); }\npub fnc main(): int { return 0; }")
rejects(int_main "missing final return" "pub fnc main(): int { note(1); }")
rejects(void_as_value "void call cannot be used" "fnc f(): void { }\npub fnc main(): int { return f(); }")
rejects(guard_falls_through "guard failure block must terminate"
    "fnc f(int n): void { guard n > 0 { note(n); } }\npub fnc main(): int { return 0; }")
rejects(open_try "missing final return" "fnc f(): void { try { } finally { note(1); } }\npub fnc main(): int { return 0; }")
rejects(unclosed_body "missing final return" "fnc f(): void { note(1);")
