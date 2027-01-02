// Host-only: atto-borrow-backend-report-v1 export from the LLVM frontend
// (BorrowReportV1). No LLVM IR is emitted. The master checker
// (atto-lang/atto-borrow-checker.rs) re-verifies these records; this test
// pins the record shape and the lowering of the admitted profile.
#include "oreslang/types/BorrowReportV1.hpp"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>

namespace {

int failures = 0;

void expect(bool ok, const std::string& what, const std::string& detail) {
    if (ok) return;
    ++failures;
    std::cerr << "FAIL: " << what << "\n  " << detail << "\n";
}

std::string record(const std::string& report, const std::string& function) {
    std::istringstream lines(report);
    std::string line;
    while (std::getline(lines, line))
        if (line.find("\"function\":\"" + function + "\"") != std::string::npos) return line;
    return {};
}

std::size_t count(const std::string& s, const std::string& needle) {
    std::size_t n = 0;
    for (std::size_t at = s.find(needle); at != std::string::npos; at = s.find(needle, at + needle.size())) ++n;
    return n;
}

bool has(const std::string& s, const std::string& needle) {
    return s.find(needle) != std::string::npos;
}

const std::string kSha = "0123456789abcdef0123456789abcdef01234567";

} // namespace

int main() {
    using oreslang::borrow_report::report;
    using oreslang::borrow_report::code_of;

    // A borrowed formal is a loan on caller storage; a call that passes a
    // class owner to it is a call-scoped loan.
    const std::string loans = report(
        "define class Player as\n  pub let int health = 100;\nend\n"
        "fnc damage(borrow mut Player player): void {\n"
        "  player.health = player.health - 10;\n  return;\n}\n"
        "pub fnc main(): int {\n  let mut Player player = new Player();\n"
        "  damage(rt mut borrow player);\n  return player.health;\n}\n",
        "loans.atto", kSha);
    const std::string damage = record(loans, "damage");
    expect(has(damage, "\"schema\":\"atto-borrow-backend-report-v1\"") &&
               has(damage, "\"backend\":\"llvm\"") &&
               has(damage, "\"local\":{\"verdict\":\"accept\",\"code\":null}") &&
               has(damage, "\"mir\":{\"version\":\"atto-borrow-mir-v1\""),
           "accepted function exports canonical MIR", damage);
    expect(has(damage, "{\"op\":\"Borrow\",\"owner\":1,\"loan\":1,\"kind\":\"Mutable\"}") &&
               has(damage, "{\"op\":\"ReadThrough\",\"owner\":1,\"loan\":1}") &&
               has(damage, "{\"op\":\"WriteThrough\",\"owner\":1,\"loan\":1}") &&
               has(damage, "{\"op\":\"EndBorrow\",\"loan\":1}"),
           "borrowed formal reads and writes through its loan", damage);
    const std::string main_record = record(loans, "main");
    expect(has(main_record, "{\"op\":\"Init\",\"owner\":1,\"copy\":false,\"send\":false}") &&
               has(main_record, "{\"op\":\"Borrow\",\"owner\":1,\"loan\":1,\"kind\":\"Mutable\"}") &&
               has(main_record, "{\"op\":\"EndBorrow\",\"loan\":1}") &&
               has(main_record, "{\"op\":\"Read\",\"owner\":1}"),
           "class owner, call-scoped loan, field read", main_record);

    // if / else is a structured CFG: test block with two successors and a join.
    const std::string branches = report(
        "pub fnc main(): int {\n  let int k = 1;\n"
        "  if k > 0 { set k <- k + 1; } else { set k <- k - 1; }\n  return k;\n}\n",
        "if.atto", kSha);
    const std::string branch = record(branches, "main");
    expect(has(branch, "\"mir\":{") && has(branch, "\"successors\":[1,2]") &&
               has(branch, "\"successors\":[3]") && has(branch, "{\"op\":\"Write\",\"owner\":1}"),
           "if/else exports test, arms and join", branch);

    // The checker's rejection is attributed to the function being checked.
    const std::string conflict = report(
        "define class Pair as\n  pub let int left = 20;\n  pub let int right = 22;\nend\n"
        "fnc inspect(borrow mut Pair a, int b): int { return a.left + b; }\n"
        "pub fnc main(): int {\n  let mut Pair pair = new Pair();\n"
        "  return inspect(rt mut borrow pair, pair.right);\n}\n",
        "conflict.atto", kSha);
    const std::string rejected = record(conflict, "main");
    expect(has(rejected, "\"verdict\":\"reject\",\"code\":\"E_BORROW\"") && has(rejected, "\"mir\":{"),
           "rejected function keeps its MIR and an ownership family code", rejected);
    expect(has(record(conflict, "inspect"), "\"verdict\":\"accept\""),
           "functions checked before the failure are accepted", conflict);

    // Parse failures are module-level non-ownership rejects.
    const std::string parse = report("pub fnc main(: int {", "e.atto", kSha);
    const std::string module = record(parse, "<module>");
    expect(has(module, "\"verdict\":\"reject\"") &&
               has(module, "\"mirUnavailable\":\"rejected before ownership analysis\""),
           "parse error is a module record", parse);

    // A loop is a CFG with a back-edge. Its Copy locals end on every edge out
    // of the scope: the jump and the fall-through.
    const std::string loop = record(report(
        "pub fnc main(): int {\n  let int k = 0;\n"
        "  loop { let int d = k + 1; if d > 3 { break; } set k <- d; }\n  return k;\n}\n",
        "loop.atto", kSha), "main");
    // 0 entry, 1 head and body, 2 then (break), 3 else, 4 join, 5 exit.
    expect(has(loop, "\"id\":0,") && has(loop, "\"successors\":[1]") &&
               has(loop, "\"successors\":[2,3]") && has(loop, "\"successors\":[5]") &&
               has(loop, "\"successors\":[4]"),
           "loop exports a back-edge and a break edge", loop);
    expect(count(loop, "{\"op\":\"Init\",\"owner\":2,") == 1 && count(loop, "{\"op\":\"Drop\",\"owner\":2}") == 2,
           "a loop-local Copy value ends on the break and on the fall-through", loop);

    // while with continue, and an index loop whose step is the continue target.
    const std::string jumps = report(
        "fnc odd_sum(int n): int {\n  let int total = 0;\n"
        "  for (let int i = 0; i < n; set i <- i + 1) {\n"
        "    if Integer.rem(i, 2) == 0 { continue; }\n    set total <- total + i;\n  }\n  return total;\n}\n"
        "pub fnc main(): int {\n  let int k = 0;\n"
        "  while k < 10 { set k <- k + 1; if k == 5 { continue; } }\n  return odd_sum(k);\n}\n",
        "jumps.atto", kSha);
    for (const char* name : {"odd_sum", "main"}) {
        const std::string r = record(jumps, name);
        expect(has(r, "\"verdict\":\"accept\"") && has(r, "\"mir\":{"), "loops with continue export", r);
    }
    expect(count(record(jumps, "odd_sum"), "{\"op\":\"Drop\",\"owner\":3}") == 1,
           "the index counter ends once, after the loop", record(jumps, "odd_sum"));

    // A write reads its operand. Without this read the master checker cannot
    // see a use after move that happens inside the write.
    const std::string printed = record(report(
        "define class C as\n  pub let int x = 1;\nend\npub fnc main(): int {\n"
        "  let mut C c = new C();\n  let mut C d = rt take c;\n"
        "  stdio.stdout.write(c.x);\n  return d.x;\n}\n",
        "printed.atto", kSha), "main");
    expect(has(printed, "\"verdict\":\"reject\",\"code\":\"E_MOVED\"") &&
               has(printed, "{\"op\":\"Move\",\"from\":1,\"into\":2}") &&
               has(printed, "{\"op\":\"Read\",\"owner\":1}"),
           "the operand of a write is read", printed);

    // A method is an ordinary callable whose receiver is a borrowed formal.
    const std::string method = report(
        "define class Point as let int x = 40; end\n"
        "pub mtd (mut self: Point) move_by(int dx): void {\n  self.x = self.x + dx;\n  return;\n}\n"
        "pub fnc main(): int {\n  let mut Point p = new Point();\n  p.move_by(2);\n  return 0;\n}\n",
        "method.atto", kSha);
    expect(has(method, "{\"op\":\"WriteThrough\",\"owner\":1,\"loan\":1}") &&
               has(record(method, "main"), "{\"op\":\"Borrow\",\"owner\":1,\"loan\":1,\"kind\":\"Mutable\"}"),
           "a mut receiver is an exclusive loan on both sides", method);

    // A call that changes the object through a named loan writes through it. The
    // method does not say `mut self`: its body does.
    const std::string lent = report(
        "define class W as\n  pub let int x = 1;\n"
        "  pub fnc grow(): int { self.x = self.x + 1; return self.x; }\nend\n"
        "fnc bump(mut W w): int { w.x = w.x + 1; return w.x; }\n"
        "pub fnc main(): int {\n  let mut W a = new W();\n  val w = borrow! mut a;\n"
        "  let int k = w.grow();\n  return k + bump(borrow! mut w);\n}\n",
        "lent.atto", kSha);
    const std::string lent_main = record(lent, "main");
    const std::string write = "{\"op\":\"WriteThrough\",\"owner\":1,\"loan\":1}";
    const auto first_write = lent_main.find(write);
    expect(has(lent_main, "\"verdict\":\"accept\"") && first_write != std::string::npos &&
               lent_main.find(write, first_write + 1) != std::string::npos,
           "a changing call through a loan is a write through it", lent_main);

    // A returned class moves out of the function, and the caller owns it.
    const std::string result = report(
        "define class R as\n  pub let int x = 1;\nend\n"
        "fnc fresh(): R { return new R(); }\n"
        "fnc named(): R { let mut R r = new R(); return r; }\n"
        "fnc twice(): R { let mut R r = new R(); let mut R s = take! r; return r; }\n"
        "pub fnc main(): int { return 0; }\n",
        "result.atto", kSha);
    expect(has(result, "\"code\":\"E_MOVED\"") && has(result, "return of moved class 'r'"),
           "returning a moved class is a move error", result);
    const std::string twice = record(result, "twice");
    expect(has(twice, "{\"op\":\"Move\",\"from\":1,\"into\":2}") &&
               has(twice, "{\"op\":\"Move\",\"from\":1,\"into\":3}"),
           "a returned owner is moved out", twice);
    expect(has(record(result, "fresh"), "\"op\":\"Init\""), "a returned constructor is an owner", result);

    // Ownership corpus: ok-* must be accepted and reject-* rejected with an
    // ownership code, and every main must carry MIR for the master checker.
    std::size_t accepted = 0, refused = 0;
    for (const auto& entry : std::filesystem::directory_iterator(ATTO_BORROW_REPORT_FIXTURES)) {
        if (entry.path().extension() != ".atto") continue;
        std::ifstream in(entry.path(), std::ios::binary);
        std::ostringstream text;
        text << in.rdbuf();
        const std::string name = entry.path().filename().string();
        const std::string r = record(report(text.str(), name, kSha), "main");
        const bool reject = name.rfind("reject-", 0) == 0;
        ++(reject ? refused : accepted);
        expect(has(r, "\"mir\":{") &&
                   (reject ? has(r, "\"code\":\"E_MOVED\"") || has(r, "\"code\":\"E_BORROW\"")
                           : has(r, "\"verdict\":\"accept\"")),
               "ownership fixture " + name, r);
    }
    expect(accepted >= 10 && refused >= 10, "ownership fixtures are present", "");

    // A class owner bound in a nested scope ends with it on every edge, and
    // only if the scope still owns it: here it was moved on the way out.
    const std::string scoped = record(report(
        "define class C as\n  pub let int x = 1;\nend\n"
        "pub fnc main(): int {\n  let int k = 0;\n"
        "  while k < 3 { let mut C c = new C(); set k <- k + c.x; let mut C d = rt take c; set k <- k + d.x; }\n"
        "  return k;\n}\n",
        "scoped.atto", kSha), "main");
    expect(has(scoped, "\"verdict\":\"accept\"") &&
               count(scoped, "{\"op\":\"Init\",\"owner\":2,\"copy\":false,") == 1 &&
               has(scoped, "{\"op\":\"Move\",\"from\":2,\"into\":3}") &&
               count(scoped, "{\"op\":\"DropIfOwned\",\"owner\":2}") == 1 &&
               count(scoped, "{\"op\":\"DropIfOwned\",\"owner\":3}") == 1 &&
               !has(scoped, "{\"op\":\"Drop\",\"owner\":2}"),
           "scoped class owners are released at the scope end if still owned", scoped);

    expect(code_of("E_IMMUTABLE_REBIND: cannot reassign") == "E_IMMUTABLE_REBIND", "explicit code prefix", "");
    expect(code_of("ownership violation: use-after-move class field") == "E_MOVED", "move family", "");
    expect(code_of("ownership violation: field read conflicts with active mutable borrow") == "E_BORROW",
           "conflict is a borrow family code even when it mentions mutability", "");
    expect(code_of("cannot mutably borrow immutable owner 'p'") == "E_MUTABILITY", "mutability family", "");
    expect(code_of("by-value class parameter 'c' requires exclusive borrow or proven move/drop lowering") ==
               "E_LLVM_PROFILE_LIMIT",
           "a lowering limit is not an ownership verdict", "");

    if (failures) {
        std::cerr << failures << " failure(s)\n";
        return EXIT_FAILURE;
    }
    std::cout << "borrow_report_v1: ok\n";
    return EXIT_SUCCESS;
}
