# Extension methods on int, bool, string, and imported classes and structs: real compile, link and run.
# The shared cases live in atto-platform-conformance/fixtures/extension-methods-v1.
# This file covers what is specific to this compiler. Run via CTest.
if(NOT EXISTS "${COMPILER}" OR NOT DEFINED WORK OR NOT CLANG OR NOT DEFINED RUNTIME OR NOT DEFINED INCLUDE)
    message(FATAL_ERROR "COMPILER, CLANG, RUNTIME, INCLUDE and an isolated WORK directory required")
endif()
file(REMOVE_RECURSE "${WORK}")
file(MAKE_DIRECTORY "${WORK}")

set(objects "")
foreach(source IN LISTS RUNTIME)
    get_filename_component(object "${source}" NAME_WE)
    set(object "${WORK}/${object}.o")
    execute_process(COMMAND "${CLANG}" -c "-I${INCLUDE}" "${source}" -o "${object}"
        RESULT_VARIABLE rc ERROR_VARIABLE err TIMEOUT 60)
    if(NOT rc STREQUAL "0")
        message(FATAL_ERROR "runtime compile failed: ${err}")
    endif()
    list(APPEND objects "${object}")
endforeach()

set(prelude [=[
extension mtd (int self) inc(): int { return self + 1; }
extension mtd (int self) plus(int a, int b): int { return self + a * 10 + b; }
extension mtd (int self) even(): bool { return Integer.div_trunc(self, 2) * 2 == self; }
extension mtd (int self) add(int k): int { return self + k; }
extension mtd (int self) get(int k): int { return self - k; }
extension mtd (bool self) num(): int { if self { return 1; } return 0; }
]=])

function(compile name declarations body)
    file(WRITE "${WORK}/${name}.atto"
        "${prelude}${declarations}\npub fnc main(): int {\n${body}\n}\n")
    execute_process(COMMAND "${COMPILER}" "${WORK}/${name}.atto"
        RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE err TIMEOUT 20)
    set(rc "${rc}" PARENT_SCOPE)
    set(out "${out}" PARENT_SCOPE)
    set(err "${err}" PARENT_SCOPE)
    set_property(GLOBAL APPEND PROPERTY programs "${name}")
endfunction()

function(runs name expected declarations body)
    compile("${name}" "${declarations}" "${body}")
    if(NOT rc STREQUAL "0")
        message(FATAL_ERROR "${name}: rejected: ${err}")
    endif()
    file(WRITE "${WORK}/${name}.ll" "${out}")
    execute_process(COMMAND "${CLANG}" -O0 -Wno-override-module "${WORK}/${name}.ll"
            ${objects} -o "${WORK}/${name}"
        RESULT_VARIABLE rc ERROR_VARIABLE err TIMEOUT 60)
    if(NOT rc STREQUAL "0")
        message(FATAL_ERROR "${name}: link failed: ${err}")
    endif()
    execute_process(COMMAND "${WORK}/${name}" RESULT_VARIABLE rc OUTPUT_VARIABLE out TIMEOUT 20)
    if(NOT rc STREQUAL "${expected}")
        message(FATAL_ERROR "${name}: exited ${rc}, expected ${expected}: ${out}")
    endif()
    # An optional fifth argument is the exact output.
    if(ARGC GREATER 4 AND NOT out STREQUAL "${ARGV4}")
        message(FATAL_ERROR "${name}: printed [${out}], expected [${ARGV4}]")
    endif()
endfunction()

function(rejects name diagnostic declarations body)
    compile("${name}" "${declarations}" "${body}")
    if(NOT rc STREQUAL "1" OR NOT out STREQUAL "" OR NOT err MATCHES "${diagnostic}")
        message(FATAL_ERROR "${name}: expected ${diagnostic}: ${rc} ${out} ${err}")
    endif()
endfunction()

# One program, so one executable. It prints the number of each wrong check.
runs(accepted 0 [=[
declare type Code = int;
extension mtd (Code self) twice(): int { return self + self; }
define mtd half on Code(): int { return Integer.div_trunc(self, 2); }
extension mtd (int self) ev(): bool { if self == 0 { return true; } return (self - 1).od(); }
extension mtd (int self) od(): bool { if self == 0 { return false; } return (self - 1).ev(); }
extension mtd (int self) nothing(): void { return; }
extension mtd (int self) label(): string { if self == 5 { return "five"; } return "other"; }
fnc check(int id, bool ok): int { if ok { return 0; } else { stdio.println(id); return 1; } }
fnc id(int a): int { return a; }
fnc payload(Option<int> o): int { return o.unwrap().inc(); }
fnc branch(int n): int { if n.even() { return 1.inc(); } else { return n.plus(0, 6); } }
fnc loops(): int {
    let s = 0;
    for (let int i = 0; i < 3; set i <- i.inc()) { set s <- s.plus(0, i.inc()); }
    return s;
}
fnc arrays(): int {
    let mut Array<int> v = new Array<int>();
    v.add(4.inc());
    v.add(40.add(0));
    return v.get(0.add(0)).add(v.get(1)).add(v.size);
}
define class Cell as pub let int value=42; pub next(): int { return self.value.inc(); } end
fnc fields(): int { let Cell c = new Cell(); return c.value.inc() + c.next().inc(); }
]=] [=[
val n = 4;
val a = n.inc();
val c: Code = 7;
val inc = 2;
n.inc();
(n + 1).nothing();
5.nothing();
return check(1, a.inc() == 6)
    + check(2, 20 + -5.inc() + (-1).inc() == 14)
    + check(3, (n > 3).num() == 1)
    + check(4, (n.even() ? 10 : 20).inc() == 11)
    + check(5, id(5).inc() == 6)
    + check(6, c.inc() == 8)
    + check(7, 7.twice().inc() == 15)
    + check(8, c.half().inc() == 4)
    + check(9, payload(Some(5)) == 6)
    + check(10, fields() == 87)
    + check(11, arrays() == 47)
    + check(12, 5.plus(b: 9, a: 14) == 154)
    + check(13, branch(3) == 9)
    + check(14, loops() == 6)
    + check(15, 10.ev())
    + check(16, inc.inc() == 3)
    + check(17, 4.inc().label() == "five");]=])

# Members keep their meaning beside extensions, and both can be chained.
runs(strings 42 [=[
extension mtd (string self) wrap(string mark): string { return mark + self + mark; }
extension mtd (self: string) is_yes(): bool { return self == "yes"; }
extension mtd (string self) count(): int { return self.length; }
extension mtd (string self) me(): string { return self; }
extension mtd (String self) show(): void { stdio.println(self); return; }
extension mtd (string self) pick(bool mine, string other): string { if mine { return self; } return other; }
extension mtd (int self) starts_with(int k): bool { return self > k; }
define class Cell as pub let string name="bob"; pub label(): string { return self.name.wrap("<"); } end
fnc payload(Option<string> o): string { return o.unwrap().wrap("o"); }
fnc items(Array<int> a): int { return a.get(0).inc() + a.size; }
fnc grow(string s): string {
    let string out = "";
    for (let int i = 0; i < 300; set i <- i.inc()) { set out <- out.me() + s.wrap("-").me(); }
    return out;
}
]=] [=[
val n = 5;
val c = new Cell();
if "no".is_yes() { return 1; }
if !"yes".is_yes() { return 2; }
n.to_string().show();
5.to_string().wrap("#").show();
(1 + 2).to_string().show();
to_string(7).wrap("/").show();
("a" + "b").wrap("*").show();
`x${"q".wrap("'")}y`.wrap(".").show();
c.name.wrap("c").show();
c.label().show();
payload(Some("p")).show();
"abc".replace_literal("b", "X").wrap("r").show();
"abc".pick(other: "q", mine: false).show();
(n.even() ? "t" : "f").wrap("?").show();
grow("ab").count().to_string().show();
if "hé".wrap("é").count() != 4 { return 3; }
if !"ab".me().starts_with("a") { return 4; }
if !9.starts_with(8) { return 5; }
if !"ab".wrap("c").contains_literal("bc") { return 6; }
return items([3, 4]) + 36;]=] "5
#5#
3
/7/
*ab*
.x'q'y.
cbobc
<bob<
opo
raXcr
q
?f?
1200
")
# Statements after a braced return guard run in source order.
runs(after_guard 6 [=[
fnc three(int n): bool { stdio.println(n); return n == 3; }
]=] [=[
if three(5) { return 1; }
stdio.println("a");
if three(6) { return 2; }
let int k = 4;
if k == 5 { return 3; }
set k <- k + 1;
stdio.println("b");
if k == 5 { return 6; }
return 7;]=] "5
a
6
b
")
foreach(member trim starts_with ends_with contains_literal replace_literal split_literal is_identifier
        is_route_segment size utf8_bytes codepoints length to_string)
    rejects(string_member_${member} "E_EXTENSION_SHADOWS_MEMBER: string already has a member"
        "extension mtd (string self) ${member}(int a, int b): int { return 1; }" "return 0;")
endforeach()
rejects(int_to_string "E_EXTENSION_SHADOWS_MEMBER: int already has" "extension mtd (int self) to_string(): int { return 1; }" "return 0;")
rejects(bool_to_string "E_EXTENSION_SHADOWS_MEMBER: bool already has" "extension mtd (bool self) to_string(): int { return 1; }" "return 0;")
rejects(mutable_string "E_EXTENSION_RECEIVER" "extension mtd (mut self: string) bad(): int { return 1; }" "return 0;")
rejects(unknown_on_string "E_TYPE: unknown member 'nope' on string" "" "val s = \"a\"; return s.nope();")
rejects(uncalled_member "E_UNSUPPORTED: 'starts_with' is a method" "" "val f = \"a\".starts_with; return 0;")
rejects(unlowered_member "array receiver|supports only" "" "val s = \"a\"; stdio.println(s.trim()); return 0;")
# A failed member call never falls back to an extension of another receiver.
rejects(failed_member "requires a String needle" "extension mtd (int self) starts_with(int k): bool { return true; }"
    "if \"a\".starts_with(1) { return 1; } return 0;")
rejects(template_hole "E_TYPE: unknown member 'nope' on int" "" [=[stdio.println(`${5.nope()}`); return 0;]=])
rejects(string_receiver "E_TYPE: extension method 'inc' is declared for int, not string" "" "val s = \"a\"; return s.inc();")
rejects(option_receiver "unsupported native sum method" "fnc f(Option<int> o): int { return o.inc(); }" "return f(Some(5));")
rejects(void_receiver "E_TYPE: 'inc' needs a receiver" "extension mtd (int self) show(): void { return; }" "return 5.show().inc();")
rejects(unknown_on_local "E_TYPE: unknown member 'nope' on bool" "" "val n = true; return n.nope();")
rejects(unknown_on_literal "E_TYPE: unknown member 'nope' on int" "" "return 5.nope();")
rejects(field_on_literal "E_TYPE: unknown member 'size' on int" "" "return (5).size;")
rejects(uncalled_literal "E_UNSUPPORTED: 'inc' is an extension method" "" "val f = 5.inc; return 0;")
rejects(shift_assign_self "E_IMMUTABLE_REBIND" "extension mtd (int self) bad(): int { self <<<= 1; return self; }" "return 0;")
rejects(second_self "EXTENSION_SELF_SHADOW" "extension mtd (int self) bad(int self): int { return self; }" "return 0;")
rejects(self_outside_method "expected int expression" "" "return self;")
rejects(alias_extension_first "E_DUPLICATE" "declare type Code = int;
define mtd two on Code(): int { return self; }
extension mtd (int self) two(): int { return self; }" "return 0;")
rejects(alias_extension_second "E_DUPLICATE" "declare type Code = int;
define mtd inc on Code(): int { return self; }" "return 0;")
rejects(own_class "E_EXTENSION_OWNED" "extension mtd (Cell self) bad(): int { return 1; }
define class Cell as pub let int value=42; end" "return 0;")
rejects(other_scalar "E_UNSUPPORTED" "extension mtd (double self) bad(): int { return 1; }" "return 0;")
rejects(generic_extension "E_UNSUPPORTED" "extension mtd (int self) bad<T>(): int { return 1; }" "return 0;")
rejects(generated_name "unsupported" "" "return $extension$inc(1);")

# Imports. Every program below can use these files.
file(WRITE "${WORK}/ints.atto" [=[
use namespace ints;
import extension twice from "./middle.atto";
pub extension mtd (int self) inc(): int { return self.one() + self; }
pub extension mtd (int self) plus(int a, int b): int { return self.twice() + a * 10 + b; }
extension mtd (int self) one(): int { return 1; }
pub fnc double(int n): int { return n * 2; }
fnc hidden(int n): int { return n; }
]=])
file(WRITE "${WORK}/words.atto" [=[
pub extension mtd (string self) inc(): string { return self + self.mark(); }
pub extension mtd (string self) is_yes(): bool { return self == "yes"; }
extension mtd (string self) mark(): string { return "!"; }
]=])
# An import cycle, and a private one() that differs from the one in ints.atto.
file(WRITE "${WORK}/middle.atto" [=[
import extension inc from "./ints.atto";
pub extension mtd (int self) twice(): int { return self.inc() * 2 - self.one(); }
extension mtd (int self) one(): int { return 2; }
]=])
file(WRITE "${WORK}/bools.atto" [=[
pub extension mtd (bool self) inc(): int { if self { return 1; } return 0; }
pub extension mtd (bool self) flip(): bool { return !self; }
pub fnc yes(): bool { return true; }
pub fnc some(int n): Option<int> { return Some(n); }
]=])
file(WRITE "${WORK}/shapes.atto" [=[
define module Shapes as
pub define class Cell as pub let int value=42; pub next(): int { return self.value + 1; } end
pub extension mtd (int self) area(): int { return self * self; }
extension mtd (int self) secret(): int { return self; }
end
]=])
file(WRITE "${WORK}/bad.atto" [=[
import extension inc from "./ints.atto";
pub extension mtd (int self) worse(): int { return true.inc(); }
]=])

set(prelude [=[
import fnc double as inc, extension inc from "./ints.atto";
import extension [plus, inc as up] from "./ints.atto";
import extension (inc, flip), fnc some from "./bools.atto";
import fnc yes from "./bools.atto";
import module Shapes from "./shapes.atto";
extension mtd (int self) one(): int { return 9; }
fnc check(int id, bool ok): int { if ok { return 0; } else { stdio.println(id); return 1; } }
]=])
runs(imported 0 "" [=[
val n = 4;
let Shapes.Cell c = new Shapes.Cell();
return check(1, n.inc() == 5)
    + check(2, inc(4) == 8)
    + check(3, inc(4).up().inc() == 10)
    + check(4, yes().flip().inc() == 0)
    + check(5, 3.plus(b: 1, a: 2) == 27)
    + check(6, some(5).unwrap().inc() == 6)
    + check(7, n.one() == 9)
    + check(8, c.value.inc() + c.next().inc() == 87)
    + check(9, Shapes.area(7).inc() == 50);]=])

set(prelude "import extension inc from \"./ints.atto\";\nimport extension inc, is_yes as agrees from \"./words.atto\";\n")
runs(imported_strings 42 "" [=[
if "no".agrees() { return 1; }
if !"yes".agrees() { return 2; }
stdio.println("a".inc().inc());
return 41.inc();]=] "a!!\n")

# A namespace import calls extensions by qualified name and activates none.
file(WRITE "${WORK}/plain.atto" [=[
import namespace ints from "./ints.atto";
pub define class Cell as pub let int value=4; pub next(): int { return ints.inc(self.value); } end
pub extension mtd (int self) inc(): int { return self + 100; }
pub fnc one(): int { return 1; }
]=])
set(prelude [=[
use namespace app.main;
import namespace ints from "./ints.atto";
import namespace words as w from "./words.atto";
import namespace plain as p, fnc one as uno from "./plain.atto";
import [extension (inc, plus as add), fnc double] from "./ints.atto";
extension mtd (int self) neg(): int { return 0 - self; }
fnc trace(int n): int { stdio.println(n); return n; }
]=])
runs(namespace_files 42 "" [=[
val n = 4;
let p.Cell c = new p.Cell();
if ints.inc(n) != n.inc() { return 1; }
if p.inc(n) != 104 { return 2; }
if ints.plus(trace(3), b: trace(1), a: trace(2)).inc() != 28 { return 3; }
if c.next() + uno() + p.one() + double(1) + 1.neg() != 8 { return 4; }
if !w.is_yes("yes") { return 5; }
stdio.println(`<${w.inc(w.inc("a"))}>`);
return ints.double(21);]=] "3\n1\n2\n<a!!>\n")
set(prelude "use namespace numbers;\nextension mtd (int self) twice(): int { return self * 2; }\nfnc three(): int { return 3; }\n")
runs(namespaced_entry 6 "" "return three().twice();")

# Class receivers. Files without a header share the namespace of this folder, so
# a file whose types are extended here has one. geo.atto names a private helper after a private member.
file(WRITE "${WORK}/types.atto" [=[
use namespace forms;
pub define class Point as
  pub let int x=3; pub let int y=4; let int secret=9; pub let string name="pt";
  pub next(): int { return self.x + 1; }
  hide(): int { return self.secret; }
  pub bump(mut self, int k): void { self.x = self.x + k; return; }
end
pub define class Leaf as pub final int v; end
pub fnc make_point(): Point { let Point p = new Point(); return take! p; }
]=])
file(WRITE "${WORK}/geo.atto" [=[
import class Point from "./types.atto";
import class Leaf as Node from "./types.atto";
pub extension mtd (Point self) area(): int { return self.x * self.y; }
pub extension mtd (mut self: Point) grow(int k): int { self.x = self.x + k; self.bump(1); return self.area(); }
pub extension mtd (self: Point) label(string a): string { return a + self.name + "]"; }
pub extension mtd (Node self) twice(): int { return self.v * 2; }
extension mtd (Point self) quiet(): int { return 1; }
]=])
file(WRITE "${WORK}/other.atto" "use namespace other;\npub define class Point as pub let int x=100; end\n")
file(WRITE "${WORK}/more.atto" [=[
import class Point from "./other.atto";
pub extension mtd (Point self) area(): int { return self.x + 1; }
]=])
# This class uses an extension on itself, through an import cycle.
file(WRITE "${WORK}/self_a.atto" [=[
use namespace values;
import extension dbl from "./self_b.atto";
pub define class Value as pub let int x=5; let int sec=1; pub two(): int { return self.dbl(); } end
pub fnc go(): int { let Value v = new Value(); return v.dbl() + v.two(); }
]=])
file(WRITE "${WORK}/self_b.atto" [=[
import class Value from "./self_a.atto";
pub extension mtd (Value self) dbl(): int { return self.x * 2; }
pub extension mtd (Value self) sec(): int { return 1; }
]=])
set(prelude [=[
import class Point from "./types.atto";
import class Leaf from "./types.atto";
import class Point as Other from "./other.atto";
import fnc make_point from "./types.atto";
import fnc go from "./self_a.atto";
import extension area, grow, label, twice from "./geo.atto";
import extension area from "./more.atto";
import extension inc from "./words.atto";
import namespace geo from "./geo.atto";
]=])
runs(classes 42 [=[
extension mtd (Point self) scaled(int by, int plus): int { return self.area() * by + plus; }
extension mtd (Other self) hide(): int { return self.x; }
extension mtd (Point self) secret(): int { return 5; }
extension mtd (Point self) contains_literal(int k): int { return self.x + k; }
extension mtd (mut self: Point) add(int k): void { self.y = self.y + k; return; }
extension mtd (Point self) doubled(): Point { let mut Point n = new Point(); n.x = self.x * 2; return take! n; }
extension mtd (Point self) sum(Point other): int { return self.x + other.x; }
define class Holder as pub val Leaf inner; pub go(): int { return self.inner.twice(); } end
fnc trace(int n): int { stdio.println(n); return n; }
fnc look(Point p): int { return p.area() + p.scaled(1, 0); }
fnc widen(mut Point p): int { return p.grow(1); }
fnc again(mut Point p): void { for (let int i = 0; i < 3; set i <- i + 1) { p.grow(1); } return; }
]=] [=[
let mut Point p = new Point();
let Other o = new Other();
if p.area() != 12 { return 1; }
if p.grow(k: 2) != 24 { return 2; }
if o.area() != 101 { return 3; }
if look(p) != 48 { return 4; }
if widen(borrow! p) != 32 { return 5; }
stdio.println(p.label("[").inc());
val m = make_point();
if m.area() != 12 || make_point().area() != 12 || (new Point()).area() != 12 { return 6; }
if p.doubled().doubled().x != 32 { return 7; }
let Holder h = new Holder(new Leaf(6));
if h.inner.twice() != 12 || h.go() != 12 { return 8; }
if o.hide() + m.secret() != 105 { return 9; }
if m.contains_literal(1) != 4 { return 10; }
p.add(1);
if p.y != 5 { return 11; }
if m.scaled(plus: trace(1), by: trace(2)) != 25 { return 12; }
again(borrow! p);
if p.area() != 70 { return 13; }
if geo.grow(borrow! p, k: 1) != 80 || geo.area(p) != 80 || geo.area(borrow! p) != 80 { return 14; }
if geo.area(make_point()) != 12 || go() != 20 { return 15; }
if m.sum(m) != 6 || m.next() != 4 { return 16; }
if geo.grow(borrow! mut p, 1) != 90 || geo.grow(borrow! p, 1) != 100 { return 17; }
return 42;]=] "[pt]!\n1\n2\n")

# Rejections: file "imports", then the body of main.
function(rejects_import name diagnostic imports body)
    set(prelude "${imports}\n")
    rejects("${name}" "${diagnostic}" "" "${body}")
endfunction()
set(inc "import extension inc from \"./ints.atto\";")
rejects_import(not_activated_by_fnc "E_TYPE: unknown member 'inc'" "import fnc double from \"./ints.atto\";" "return 4.inc();")
rejects_import(not_activated_by_module "E_TYPE: unknown member 'area'" "import module Shapes from \"./shapes.atto\";" "return 4.area();")
rejects_import(private_through_module "private" "import module Shapes from \"./shapes.atto\";" "return Shapes.secret(4);")
rejects_import(imported_twice "E_DUPLICATE" "${inc}\n${inc}" "return 0;")
rejects_import(alias_conflict "E_DUPLICATE" "import extension inc, plus as inc from \"./ints.atto\";" "return 0;")
rejects_import(conflicts_with_local "E_DUPLICATE" "${inc}\nextension mtd (int self) inc(): int { return 1; }" "return 0;")
rejects_import(conflicts_with_alias_method "E_DUPLICATE" "${inc}\ndeclare type Code = int;\ndefine mtd inc on Code(): int { return self; }" "return 0;")
rejects_import(reserved_alias "E_EXTENSION_SHADOWS_MEMBER" "import extension inc as apply from \"./ints.atto\";" "return 0;")
rejects_import(string_member_alias "E_EXTENSION_SHADOWS_MEMBER: string already has a member named 'trim'" "import extension is_yes as trim from \"./words.atto\";" "return 0;")
rejects_import(to_string_alias "E_EXTENSION_SHADOWS_MEMBER" "import extension inc as to_string from \"./ints.atto\";" "return 0;")
rejects_import(function_as_extension "E_IMPORT_KIND" "import extension double from \"./ints.atto\";" "return 0;")
rejects_import(extension_as_function "E_IMPORT_KIND" "import fnc inc from \"./ints.atto\";" "return 0;")
rejects_import(private_extension "E_PRIVATE" "import extension one from \"./ints.atto\";" "return 0;")
rejects_import(unknown_extension "E_UNBOUND" "import extension nope from \"./ints.atto\";" "return 0;")
rejects_import(no_re_export "E_UNBOUND" "import extension twice from \"./ints.atto\";" "return 0;")
rejects_import(called_as_function "E_UNBOUND" "${inc}" "return inc(1);")
rejects_import(no_common_receiver "declared for int and bool, not string" "${inc}\nimport extension inc from \"./bools.atto\";" "val s = \"a\"; return s.inc();")
rejects_import(error_in_dependency "bad.atto: E_TYPE" "import extension worse from \"./bad.atto\";" "return 1.worse();")
rejects_import(kind_not_repeated "E_SYNTAX: a mixed import list" "import fnc double, hidden, extension inc from \"./ints.atto\";" "return 0;")
rejects_import(other_mixed_kind "E_UNSUPPORTED: 'import class'" "import extension inc, class Cell from \"./ints.atto\";" "return 0;")
rejects_import(package_source "E_UNSUPPORTED" "import extension inc from pkg \"@a.b.c\";" "return 0;")
rejects_import(private_namespaced_function "private imported function 'hidden'" "import fnc hidden from \"./ints.atto\";" "return 0;")
set(point "import class Point from \"./types.atto\";\n")
set(geo "${point}import extension area, grow from \"./geo.atto\";\n")
foreach(member x next)
    rejects_import(class_member_${member} "E_EXTENSION_SHADOWS_MEMBER: Point already has a member named '${member}'"
        "${point}extension mtd (Point self) ${member}(int a, int b): int { return 1; }" "return 0;")
    rejects_import(class_alias_${member} "E_EXTENSION_SHADOWS_MEMBER: Point already has a member named '${member}'"
        "import extension area as ${member} from \"./geo.atto\";" "return 0;")
endforeach()
foreach(name to_string call init)
    rejects_import(class_reserved_${name} "E_EXTENSION_SHADOWS_MEMBER" "${point}extension mtd (Point self) ${name}(): int { return 1; }" "return 0;")
endforeach()
rejects_import(class_alias_to_string "E_EXTENSION_SHADOWS_MEMBER" "import extension area as to_string from \"./geo.atto\";" "return 0;")
# A private member is visible in the file that declares the class.
file(WRITE "${WORK}/own_a.atto" "use namespace own;\nimport extension sec from \"./own_b.atto\";\npub define class Value as let int sec=1; end\npub fnc go(): int { return 1; }\n")
file(WRITE "${WORK}/own_b.atto" "import class Value from \"./own_a.atto\";\npub extension mtd (Value self) sec(): int { return 1; }\n")
rejects_import(class_own_private_member "E_EXTENSION_SHADOWS_MEMBER: Value already has a member named 'sec'"
    "import fnc go from \"./own_a.atto\";" "return go();")
rejects_import(class_owned "E_EXTENSION_OWNED" "define class Cell as pub let int x=1; end\nextension mtd (Cell self) bad(): int { return 1; }" "return 0;")
rejects_import(class_generic "E_EXTENSION_RECEIVER" "${point}extension mtd (Point<int> self) bad(): int { return 1; }" "return 0;")
rejects_import(class_qualified "E_SYNTAX|E_UNSUPPORTED|E_EXTENSION_RECEIVER" "import namespace forms from \"./types.atto\";\nextension mtd (forms.Point self) bad(): int { return 1; }" "return 0;")
rejects_import(class_not_imported "E_UNSUPPORTED" "extension mtd (Point self) bad(): int { return 1; }" "return 0;")
rejects_import(class_unknown "unknown or private imported class" "import class Nope from \"./types.atto\";\nextension mtd (Nope self) bad(): int { return 1; }" "return 0;")
rejects_import(class_private_field "private class field" "${point}extension mtd (Point self) bad(): int { return self.secret; }" "return 0;")
rejects_import(class_private_method "private instance method" "${point}extension mtd (Point self) bad(): int { return self.hide(); }" "return 0;")
rejects_import(class_readonly_self "cannot mutate through shared" "${point}extension mtd (Point self) bad(): void { self.x = 1; return; }" "return 0;")
rejects_import(class_readonly_self_grows "cannot mutably reborrow" "${geo}extension mtd (Point self) bad(): int { return self.grow(1); }" "return 0;")
rejects_import(class_moves_self "record return requires" "${point}extension mtd (Point self) bad(): Point { return self; }" "return 0;")
rejects_import(class_let_receiver "cannot mutably borrow immutable owner" "${geo}" "let Point p = new Point(); return p.grow(1);")
rejects_import(class_const_receiver "cannot mutably borrow immutable owner" "${geo}" "const p = new Point(); return p.grow(1);")
rejects_import(class_temporary_receiver "addressable" "${geo}" "return (new Point()).grow(1);")
rejects_import(class_conflicting_loan "conflicts with active mutable borrow" "${geo}" "let mut Point p = new Point(); return p.grow(p.x);")
rejects_import(class_aliasing_loan "conflicting active native borrow" "${point}extension mtd (mut self: Point) pull(Point o): void { self.x = o.x; return; }" "let mut Point p = new Point(); p.pull(p); return 0;")
rejects_import(class_uncalled "E_UNSUPPORTED: 'area' is an extension method" "${geo}" "let Point p = new Point(); val f = p.area; return 0;")
rejects_import(class_arity "E_ARITY: extension method 'area' takes 0" "${geo}" "let Point p = new Point(); return p.area(1);")
rejects_import(class_failed_member "wrong explicit call arity 'next'" "${geo}extension mtd (int self) next(int k): int { return k; }" "let Point p = new Point(); return p.next(1);")
rejects_import(class_not_activated "unknown method" "${point}" "let Point p = new Point(); return p.area();")
rejects_import(class_other_same_name "unknown method" "${geo}import class Point as Other from \"./other.atto\";" "let Other o = new Other(); return o.area();")
rejects_import(class_on_int "E_TYPE: extension method 'area' is declared for Point, not int" "${geo}" "return 5.area();")
rejects_import(class_option_lifting "unsupported native sum method" "${geo}" "let Option<Point> o = Some(new Point()); return o.area();")
rejects_import(class_private_extension "E_PRIVATE" "import extension quiet from \"./geo.atto\";" "return 0;")
rejects_import(class_imported_twice "E_DUPLICATE: extension method 'area' on Point is imported twice" "import extension area, label as area from \"./geo.atto\";" "return 0;")
rejects_import(class_declared_and_imported "E_DUPLICATE: extension method 'area' on Point is both" "${geo}extension mtd (Point self) area(): int { return 1; }" "return 0;")
set(geo_ns "${point}import namespace geo from \"./geo.atto\";")
rejects_import(class_namespace_needs_mut "requires explicit" "${geo_ns}" "let mut Point p = new Point(); return geo.grow(p, 1);")
rejects_import(class_namespace_const "cannot mutably borrow immutable owner" "${geo_ns}" "const p = new Point(); return geo.grow(borrow! p, 1);")
rejects_import(class_namespace_alias "conflicts with active mutable borrow" "${geo_ns}" "let mut Point p = new Point(); return geo.grow(borrow! p, p.x);")
rejects_import(class_namespace_take "E_OWNERSHIP" "${geo_ns}" "let mut Point p = new Point(); return geo.grow(take! p, 1);")
rejects_import(class_namespace_other "type mismatch" "${geo_ns}import class Point as Other from \"./other.atto\";" "let Other o = new Other(); return geo.area(o);")
set(ints "import namespace ints from \"./ints.atto\";")
rejects_import(namespace_activates_nothing "E_TYPE: unknown member 'inc'" "${ints}" "return 4.inc();")
rejects_import(namespace_activates_nothing_local "array receiver|supports only" "${ints}" "val n = 4; return n.inc();")
rejects_import(namespace_private_extension "E_PRIVATE" "${ints}" "return ints.one(4);")
rejects_import(namespace_private_function "E_PRIVATE" "${ints}" "return ints.hidden(4);")
rejects_import(namespace_unknown "E_UNBOUND" "${ints}" "return ints.nope(4);")
rejects_import(namespace_receiver_type "requires int, got bool" "${ints}" "return ints.inc(true);")
rejects_import(namespace_missing_receiver "call arity mismatch" "${ints}" "return ints.inc();")
rejects_import(namespace_uncalled "unknown parameter 'ints.inc'" "${ints}" "val f = ints.inc; return 0;")
rejects_import(namespace_shadowed "cannot be shadowed: 'ints'" "${ints}" "val ints = 1; return ints;")
rejects_import(namespace_other_name "E_UNBOUND: imported file declares namespace 'ints', not 'nope'" "import namespace nope from \"./ints.atto\";" "return 0;")
rejects_import(namespace_of_module "E_IMPORT_KIND: imported file declares module 'Shapes'" "import namespace Shapes from \"./shapes.atto\";" "return 0;")
rejects_import(namespace_binding_twice "duplicate imported namespace binding" "import fnc double as ints from \"./ints.atto\";\n${ints}" "return 0;")
rejects_import(namespace_package_in_list "E_UNSUPPORTED" "import namespace ints, fnc double from \"+/\";" "return 0;")
rejects_import(namespace_package "NAMESPACE_RUNTIME_BACKEND_UNSUPPORTED" "import namespace ints from \"checkout\";" "return 0;")
rejects_import(list_without_kind "E_UNSUPPORTED: a mixed import list must name its import kinds" "import (double) from \"./ints.atto\";" "return 0;")
rejects_import(list_mismatched_delimiter "expected '\\)'" "import (fnc double] from \"./ints.atto\";" "return 0;")
rejects_import(namespaced_entry_class "NAMESPACE_RUNTIME_BACKEND_UNSUPPORTED" "use namespace a;\ndefine class Cell as pub let int value=4; end\nextension mtd (int self) inc(): int { return 1; }" "return 0;")
rejects_import(namespaced_entry_functions "NAMESPACE_RUNTIME_BACKEND_UNSUPPORTED" "use namespace a;\nfnc one(): int { return 1; }" "return one();")
# `extension` stays an ordinary name here, not an import kind.
rejects_import(extension_as_name "expected 'module'" "import extension from \"./ints.atto\";" "return 0;")

# Structs: declaration, literals, imports and receivers. Files that
# declare an extended struct have a `use namespace` header; loose.atto has none.
file(WRITE "${WORK}/figures.atto" [=[
use namespace figures;
define pub struct Dot as
    int x;
    int y;
end
define struct Hidden as int x; end
pub define class Crate as pub let int x=1; end
pub fnc make_dot(int x): Dot { return Dot{x: x, y: 2}; }
]=])
file(WRITE "${WORK}/loose.atto" [=[
define pub struct Loose as int x; end
pub define class Free as pub let int x=1; end
pub fnc make_loose(int x): Loose { return Loose{x: x}; }
]=])
file(WRITE "${WORK}/sub-parts/part.atto" "define pub struct Part as int x; end\n")
file(WRITE "${WORK}/sub-parts/beside.atto" "import type Part from \"./part.atto\";\npub extension mtd (Part self) bad(): int { return self.x; }\n")
# The default entry of a package is in its root namespace, not in its folder's.
file(WRITE "${WORK}/pkg/.atto.pkg.toml" "[package]\nname = \"demo\"\nversion = \"1.0.0\"\n[namespaces]\ndefault = \"src/entry.atto\"\n")
file(WRITE "${WORK}/pkg/src/entry.atto" "define pub struct Entry as int x; end\n")
file(WRITE "${WORK}/pkg/src/sibling.atto" "define pub struct Sibling as int x; end\n")
file(WRITE "${WORK}/pkg/src/user.atto" "import type Entry from \"./entry.atto\";\npub extension mtd (Entry self) got(): int { return self.x; }\npub fnc used(): int { return Entry{x: 40}.got(); }\n")
file(WRITE "${WORK}/pkg/src/wrong.atto" "import type Sibling from \"./sibling.atto\";\npub extension mtd (Sibling self) got(): int { return self.x; }\n")
file(WRITE "${WORK}/folks.atto" [=[
use namespace folks;
pub define struct User as string name; bool active; int points; end
pub fnc rename(mut User u, string name): void { u.name = name; }
]=])
file(WRITE "${WORK}/dots.atto" [=[
use namespace dots;
import type Dot from "./figures.atto";
pub extension mtd (Dot self) sum(): int { return self.x + self.y; }
pub extension mtd (mut self: Dot) move_by(int n): void { self.x = self.x + n; }
]=])
set(prelude [=[
import type Dot as Point from "./figures.atto";
import type User from "./folks.atto";
import class Crate from "./figures.atto";
import fnc make_dot from "./figures.atto";
import namespace figures from "./figures.atto";
import namespace folks from "./folks.atto";
import extension sum, move_by from "./dots.atto";
]=])
runs(structs 42 [=[
define struct Pair as int a; int b; end
define pub mtd (Pair self) both(): int { return self.a * 10 + self.b; }
extension mtd (Point self) moved(int n): Point { return Point{x: self.x + n, y: self.y}; }
extension mtd (User self) score(): int { if self.active { return self.points; } return 0; }
fnc trace(int n): int { stdio.println(n); return n; }
fnc total(Point p): int { return p.sum(); }
fnc push(mut Point p): void { p.move_by(5); }
fnc traced(int n): Pair { return Pair{a: trace(n), b: trace(n + 1)}; }
]=] [=[
val Point a = Point{x: 1, y: 2};
let mut Point b = Point{y: 4, x: 3};
const c = Point{x: 5, y: 6};
let Point d = make_dot(7);
if a.sum() + b.sum() + c.sum() + d.sum() != 30 { return 1; }
push(borrow! b);
if total(b) != 12 || total(Point{x: 1, y: 1}) != 2 { return 2; }
let mut Point e = take! b;
e.x = 1;
if e.moved(4).moved(5).sum() != 14 || e.x != 1 { return 3; }
val f = Pair{a: trace(1), b: trace(2)};
if f.both() != 12 || traced(3).both() != 34 { return 4; }
let mut u = folks.User{name: "ada", active: true, points: 20};
folks.rename(borrow! u, "bob");
if u.name != "bob" || u.score() != 20 { return 5; }
val crate = new Crate();
if crate.x != 1 { return 8; }
val figures.Dot g = figures.Dot{x: 8, y: 9};
if g.sum() != 17 { return 6; }
let t = 0;
for (let int i = 0; i < 2; set i <- i + 1) { let mut p = Point{x: trace(i), y: 1}; p.move_by(1); set t <- t + p.sum(); }
if t != 5 { return 7; }
return 42;]=] "1\n2\n3\n4\n0\n1\n")

# A header-less file is in the namespace of its own folder, and a header can name it.
set(loose "import type Loose from \"./loose.atto\";\n")
set(part "import type Part from \"./sub-parts/part.atto\";\n")
set(got "extension mtd (Part self) got(): int { return self.x; }\n")
set(prelude "${loose}${part}import class Free from \"./loose.atto\";\nimport fnc make_loose from \"./loose.atto\";\n${got}")
runs(folder_namespaces 7 "" "return Loose{x: 1}.x + make_loose(2).x + (new Free()).x + Part{x: 3}.got();")
set(prelude "use namespace app;\n${loose}extension mtd (Loose self) got(): int { return self.x; }\n")
runs(folder_and_header 5 "" "return Loose{x: 5}.got();")
set(prelude "import fnc used from \"./pkg/src/user.atto\";\n")
runs(folder_default_entry 40 "" "return used();")

set(dot "import type Dot from \"./figures.atto\";\n")
set(pair "define struct Pair as int a; int b; end\nfnc one(): int { return 1; }\n")
rejects_import(struct_missing_field "E_SHAPE: struct 'Dot' needs a value for field 'y'" "${dot}" "return Dot{x: 1}.x;")
rejects_import(struct_unknown_field "E_SHAPE: struct 'Dot' has no field 'z'" "${dot}" "return Dot{x: 1, y: 2, z: 3}.x;")
rejects_import(struct_repeated_field "E_DUPLICATE: field 'a' of struct 'Pair' is given twice" "${pair}" "val p = Pair{a: 1, a: 2, b: 3}; return p.a;")
rejects_import(struct_computed_out_of_order "E_UNSUPPORTED: computed values of struct 'Pair'" "${pair}" "val p = Pair{b: one(), a: 2}; return p.a;")
rejects_import(struct_wrong_value "requires int, got bool" "${pair}" "return Pair{a: true, b: 1}.a;")
rejects_import(struct_other_type "E_TYPE: 'p' is declared as 'Dot' but its value is a 'Pair'" "${dot}${pair}" "val Dot p = Pair{a: 1, b: 2}; return p.x;")
rejects_import(struct_new "E_TYPE: write struct 'Dot' as Dot{field: value}" "${dot}" "val p = new Dot(1, 2); return p.x;")
rejects_import(struct_new_class_literal "E_TYPE: 'Crate' is a class" "import class Crate from \"./figures.atto\";" "val b = Crate{x: 1}; return b.x;")
rejects_import(struct_implicit_copy "cannot erase owner" "${dot}" "let mut a = Dot{x: 1, y: 2}; let mut b = a; b.x = 9; return a.x;")
rejects_import(struct_used_after_move "use-after-move" "${dot}" "let mut a = Dot{x: 1, y: 2}; let mut Dot b = take! a; return a.x;")
rejects_import(struct_private "E_PRIVATE: struct 'Hidden' is not pub" "import type Hidden from \"./figures.atto\";" "return 0;")
rejects_import(struct_unbound "E_UNBOUND: imported file declares no struct 'Nope'" "import type Nope from \"./figures.atto\";" "return 0;")
rejects_import(struct_as_class "E_IMPORT_KIND: 'Dot' is a struct" "import class Dot from \"./figures.atto\";" "return 0;")
rejects_import(struct_as_function "E_IMPORT_KIND: 'Dot' is not a function" "import fnc Dot from \"./figures.atto\";" "return 0;")
rejects_import(class_as_struct "E_IMPORT_KIND: 'Crate' is a class" "import type Crate from \"./figures.atto\";" "return 0;")
rejects_import(function_as_struct "E_IMPORT_KIND: 'make_dot' is not a struct" "import type make_dot from \"./figures.atto\";" "return 0;")
rejects_import(struct_owned "E_EXTENSION_OWNED: struct 'Pair'" "${pair}extension mtd (Pair self) f(): int { return 1; }" "return 0;")
rejects_import(struct_owned_by_namespace "E_EXTENSION_OWNED: struct 'Dot' is declared in this file's own namespace 'figures'" "use namespace figures;\n${dot}extension mtd (Dot self) f(): int { return 1; }" "return 0;")
rejects_import(struct_owned_by_folder "E_EXTENSION_OWNED: struct 'Loose' is declared in this file's own namespace, which files without" "${loose}extension mtd (Loose self) f(): int { return 1; }" "return 0;")
rejects_import(class_owned_by_folder "E_EXTENSION_OWNED: class 'Free'" "import class Free from \"./loose.atto\";\nextension mtd (Free self) f(): int { return 1; }" "return 0;")
rejects_import(struct_owned_by_named_folder "E_EXTENSION_OWNED: struct 'Part' is declared in this file's own namespace 'sub_parts'" "use namespace sub_parts;\n${part}${got}" "return 0;")
rejects_import(struct_owned_in_subfolder "beside.atto: E_EXTENSION_OWNED" "import extension bad from \"./sub-parts/beside.atto\";" "return 0;")
rejects_import(struct_owned_in_package "wrong.atto: E_EXTENSION_OWNED" "import extension got from \"./pkg/src/wrong.atto\";" "return 0;")
rejects_import(struct_field_type "E_UNSUPPORTED: a struct field" "define struct Bad as float x; end" "return 0;")
rejects_import(struct_generic "E_UNSUPPORTED: generic structs" "define struct Bad<T> as int x; end" "return 0;")
rejects_import(struct_duplicate_field "duplicate struct field 'x'" "define struct Bad as int x; int x; end" "return 0;")
rejects_import(struct_empty "needs at least one field" "define struct Bad as end" "return 0;")

get_property(programs GLOBAL PROPERTY programs)
list(LENGTH programs count)
message(STATUS "PASS: ${count} extension method programs")
