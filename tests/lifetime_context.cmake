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
    probe("${keyword}-ordinary" "fnc ${keyword}(int x): int { return x; }
pub fnc main(): int { return ${keyword}(42); }" ok)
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
fnc read(mut Cell c): int { return c.n; }
fnc forward(Cell c): int { return read(borrow! mut c); }
pub fnc main(): int { let Cell c = new Cell(); return forward(borrow! c); }" E_BORROW)
probe(method "define class Cell as pub let int n = 21; end
define class Reader as pub twice(Cell c): int { return c.n + c.n; } end
pub fnc main(): int {
    val r = new Reader();
    val c = new Cell();
    return r.twice(c);
}" ok)

set(items "define class Item as pub let int value = 21; end")
set(reader "pub fnc main(): int {
    val x = new Item();
    val n = read(x);
    return n + n;
}")
foreach(keyword IN ITEMS lt lifetime)
    probe("${keyword}-reader" "${items}
fnc read<${keyword}! a>(Borrow<Item, lt=a> item): int { return item.value; }
${reader}" ok)
    probe("${keyword}-field-view" "${items}
fnc read<${keyword}! a>(item: Borrow<Item, lt=a>): Borrow<int, lt=a> { return item.value; }
${reader}" ok)
    probe("${keyword}-spaced-comment" "${items}
fnc read<${keyword}! /* comment */a>(Borrow<Item, lt=a> item): int { return item.value; }
${reader}" ok)
    probe("${keyword}-comment-only" "${items}
fnc read<${keyword}!/* comment */a>(Borrow<Item, lt=a> item): int { return item.value; }
${reader}" E_BANG_KEYWORD_WHITESPACE)
    probe("${keyword}-duplicate" "${items}
fnc read<${keyword}! a, lt! a>(Item item): int { return item.value; }
${reader}" E_LIFETIME)
endforeach()
probe(inferred-field-view "${items}
fnc read(Item item): Borrow<int> { return item.value; }
${reader}" ok)
probe(unbound "${items}
fnc read<lt! a>(Borrow<Item, lt=b> item): int { return item.value; }
${reader}" E_LIFETIME)
probe(positional "${items}
fnc read<lt! a>(Borrow<Item, a> item): int { return item.value; }
${reader}" E_SYNTAX)
probe(wrong-origin "${items}
fnc read<lt! a, lt! b>(Borrow<Item, lt=a> x, Borrow<Item, lt=b> y): Borrow<int, lt=a> { return y.value; }
pub fnc main(): int { return 42; }" E_LIFETIME)
probe(ambiguous "${items}
fnc read(Item x, Item y): Borrow<int> { return y.value; }
pub fnc main(): int { return 42; }" E_LIFETIME)
probe(local-escape "${items}
fnc read(): Borrow<int> { val x = new Item(); return x.value; }
pub fnc main(): int { return 42; }" E_LIFETIME)
set(view "${items}
fnc read<lt! a>(Borrow<Item, lt=a> item): Borrow<int, lt=a> { return item.value; }")
probe(live-write "${view}
pub fnc main(): int {
    let mut x = new Item();
    val n = read(x);
    set x.value <- 22;
    return n + x.value;
}" E_BORROW)
probe(last-use "${view}
pub fnc main(): int {
    let mut x = new Item();
    val n = read(x);
    val old = n + 0;
    set x.value <- 22;
    return old + x.value - 1;
}" ok)
probe(unsupported-direct-use "${view}
pub fnc main(): int { val x = new Item(); return read(x); }" E_BORROW)

set(identity "${items}
fnc view(Item x): Borrow<Item> { return x; }")
set(forward "${identity}
fnc pass_view<lt! a>(Borrow<Item, lt=a> x): Borrow<Item, lt=a> { return view(x); }")
probe(view-direct "${identity}
pub fnc main(): int { val x = new Item(); val v = view(x); return v.value + x.value; }" ok)
probe(forward-last-use "${forward}
pub fnc main(): int {
    let mut x = new Item();
    val v = pass_view(x);
    val old = v.value;
    set x.value <- 22;
    return old + x.value - 1;
}" ok)
probe(forward-write "${forward}
pub fnc main(): int {
    let mut x = new Item();
    val v = pass_view(x);
    set x.value <- 22;
    return v.value;
}" E_BORROW)
probe(forward-drop "${forward}
pub fnc main(): int {
    let mut x = new Item();
    val v = pass_view(x);
    drop! x;
    return v.value;
}" E_BORROW)
probe(drop-after-read "${forward}
pub fnc main(): int {
    val x = new Item();
    val v = pass_view(x);
    val old = v.value;
    drop! x;
    return old + 21;
}" ok)
probe(cyclic-view "${items}
fnc a(Item x): Borrow<Item> { return b(x); }
fnc b(Item x): Borrow<Item> { return a(x); }
pub fnc main(): int { return 42; }" E_LIFETIME)
probe(unverified-forward "${items}
fnc a(Item x): Borrow<Item> { return b(x); }
fnc b(Item x): int { return x.value; }
pub fnc main(): int { return 42; }" E_LIFETIME)
probe(wrong-view-local "${identity}
define class Other as pub let int value = 42; end
pub fnc main(): int { val x = new Other(); val v = view(x); return v.value; }" E_BORROW)
