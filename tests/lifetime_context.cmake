# Exercise the native driver, independently of the Rust bootstrap frontend.
set(root "${CMAKE_CURRENT_BINARY_DIR}/lifetime-context")
file(MAKE_DIRECTORY "${root}")
function(probe name source expected)
    set(path "${root}/${name}.atto")
    file(WRITE "${path}" "${source}\n")
    execute_process(COMMAND "${COMPILER}" --target=wasm32 "${path}"
        RESULT_VARIABLE status OUTPUT_VARIABLE ir ERROR_VARIABLE diagnostic TIMEOUT 30)
    if(expected STREQUAL "ok")
        if(NOT status STREQUAL "0" OR NOT ir MATCHES "define i64 @main\\(")
            message(FATAL_ERROR "${name}: no executable entry point: ${diagnostic}")
        endif()
    elseif(NOT status STREQUAL "1" OR NOT ir STREQUAL "" OR NOT diagnostic MATCHES "${expected}:")
        message(FATAL_ERROR "${name}: expected ${expected} with no IR: ${diagnostic}")
    endif()
endfunction()

foreach(keyword IN ITEMS lt lifetime)
    probe("${keyword}-adjacent" "pub fnc main(): int { ${keyword}!(x, result); return 42; }" E_LIFETIME_CONTEXT)
    probe("${keyword}-spaced" "pub fnc main(): int { ${keyword}! (x, result); return 42; }" E_LIFETIME_CONTEXT)
endforeach()
set(decl "define class Cell as pub let int n = 21; end
fnc add(Cell left, Cell right): int { return left.n + right.n; }")
probe(readers "${decl}
pub fnc main(): int {
    // lt!(x, result);
    let c = new Cell();
    val sum = add(c, borrow! c);
    return sum + c.n - c.n;
}" ok)
probe(consume "${decl}
pub fnc main(): int {
    val c = new Cell();
    return add(right: take! c, left: c);
}" E_BORROW)
probe(escalation "define class Cell as pub let int n = 21; end
fnc read(borrow! mut Cell c): int { return c.n; }
fnc forward(borrow! Cell c): int { return read(borrow! mut c); }
pub fnc main(): int { let Cell c = new Cell(); return forward(borrow! c); }" E_BORROW)
probe(method "define class Cell as pub let int n = 21; end
define class Reader as pub twice(Cell c): int { return c.n + c.n; } end
pub fnc main(): int {
    val r = new Reader();
    val c = new Cell();
    return r.twice(c);
}" ok)
