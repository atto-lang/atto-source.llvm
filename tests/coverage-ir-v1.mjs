// `oreslang-llvmc --coverage-ir-v1`: ordinary IR plus counters, and a map with
// the same site keys as atto-source.rs and atto-source.cranelift.
import assert from "node:assert/strict";
import { execFileSync, spawnSync } from "node:child_process";
import { createHash } from "node:crypto";
import { existsSync, mkdtempSync, readFileSync, rmSync, writeFileSync } from "node:fs";
import { tmpdir } from "node:os";
import { join } from "node:path";

const [compiler, clang] = process.argv.slice(2);
const dir = mkdtempSync(join(tmpdir(), "atto-coverage-ir-"));
const at = (name) => join(dir, name);
const host = `#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
extern int64_t atto_cov_counters_v1[N];
static void show(void) { for (int i = 0; i < N; i++) fprintf(stderr, "%lld\\n", (long long)atto_cov_counters_v1[i]); }
__attribute__((constructor)) static void start(void) { atexit(show); }
`;
const cover = (source) => {
  writeFileSync(at("p.atto"), source);
  rmSync(at("m.json"), { force: true });
  return spawnSync(compiler, ["--coverage-ir-v1", at("p.atto"), "src/p.atto", at("m.json")], { encoding: "utf8" });
};
const run = (source, expected, status) => {
  const { stdout: ir, stderr, status: ok } = cover(source);
  assert.equal(ok, 0, stderr);
  const map = JSON.parse(readFileSync(at("m.json"), "utf8"));
  assert.equal(map.build.artifact_sha256, createHash("sha256").update(ir).digest("hex"));
  assert.equal(map.build.source_tree, "sha256:" + createHash("sha256").update(source).digest("hex"));
  writeFileSync(at("covered.ll"), ir);
  writeFileSync(at("plain.ll"), execFileSync(compiler, [at("p.atto")]));
  writeFileSync(at("host.c"), host);
  const warn = "-Wno-override-module";
  execFileSync(clang, [warn, "-O2", at("plain.ll"), "-o", at("plain")]);
  execFileSync(clang, [warn, "-O2", `-DN=${map.sites.length}`, at("host.c"), at("covered.ll"), "-o", at("covered")]);
  const covered = spawnSync(at("covered"), { encoding: "utf8" });
  assert.equal(spawnSync(at("plain")).status, status, "ordinary guest");
  assert.equal(covered.status, status, "covered guest");
  const hits = covered.stderr.trim().split("\n").map(Number);
  const actual = map.sites.map((site, i) =>
    `${site.semantic_id.replace("src/p.atto::", "")} ${site.kind} ${site.line}:${site.column} ${hits[i]}`);
  assert.deepEqual(actual, expected);
};

try {
  // elif, else, a legacy return guard, and code no path reaches.
  run(`fnc pick(int a, int b): int {
  let mut int d = 0;
  if a > b then set d <- a; elif a eq b then set d <- 7; else set d <- b; fi
  if (d > 10) { return d; }
  return d + 1;
}
fnc both(int a): int {
  if a > 1 then return 1; else return 2; fi
  return 3;
}
pub fnc main(): int {
  const int x = pick(11, 2);
  return x + pick(1, 9) + pick(4, 4) + both(5);
}
`, [
    "both/1 function 7:5 1",
    "both/1/g0 branch 8:8 1",
    "both/1/g1 branch 8:3 0",
    "both/1/site/0 region 8:3 1",
    "both/1/site/1 region 8:17 1",
    "both/1/site/2 region 8:32 0",
    "both/1/site/3 region 9:3 0",
    "main/0 function 11:9 1",
    "main/0/site/0 region 12:3 1",
    "main/0/site/1 region 13:3 1",
    "pick/2 function 1:5 3",
    "pick/2/coverage/12 branch 4:3 2",
    "pick/2/g0 branch 3:8 1",
    "pick/2/g1 branch 3:36 1",
    "pick/2/g2 branch 3:3 1",
    "pick/2/g3 branch 4:6 1",
    "pick/2/site/0 region 2:3 3",
    "pick/2/site/1 region 3:3 3",
    "pick/2/site/2 region 3:17 1",
    "pick/2/site/3 region 3:46 1",
    "pick/2/site/4 region 3:63 1",
    "pick/2/site/5 region 4:3 3",
    "pick/2/site/6 region 4:17 1",
    "pick/2/site/7 region 5:3 2",
  ], 30);

  // A loop header has two statements of its own, and break ends the loop.
  run(`pub fnc main(): int {
  let mut int total = 0;
  for (let int i = 0; i < 4; set i <- i + 1) {
    set total <- total + i;
  }
  loop {
    set total <- total + 1;
    if total > 9 { break; }
  }
  return total;
}
`, [
    "main/0 function 1:9 1",
    "main/0/coverage/11 branch 8:5 3",
    "main/0/g1 branch 8:14 1",
    "main/0/site/0 region 2:3 1",
    "main/0/site/1 region 3:3 1",
    "main/0/site/2 region 3:8 1",
    "main/0/site/3 region 4:5 4",
    "main/0/site/4 region 3:30 4",
    "main/0/site/5 region 6:3 1",
    "main/0/site/6 region 7:5 4",
    "main/0/site/7 region 8:5 4",
    "main/0/site/8 region 8:20 1",
    "main/0/site/9 region 10:3 1",
  ], 10);

  // `while` tests before every iteration; `continue` still runs a for update.
  run(`pub fnc main(): int {
  let int n = 0;
  while n < 3 do
    set n <- n + 1;
  done
  for (let int i = 0; i < 4; set i <- i + 1) {
    if i == 1 { continue; }
    set n <- n + i;
  }
  return n;
}
`, [
    "main/0 function 1:9 1",
    "main/0/coverage/9 branch 7:5 3",
    "main/0/g2 branch 7:10 1",
    "main/0/site/0 region 2:3 1",
    "main/0/site/1 region 3:3 1",
    "main/0/site/2 region 4:5 3",
    "main/0/site/3 region 6:3 1",
    "main/0/site/4 region 6:8 1",
    "main/0/site/5 region 7:5 4",
    "main/0/site/6 region 7:17 1",
    "main/0/site/7 region 8:5 3",
    "main/0/site/8 region 6:30 4",
    "main/0/site/9 region 10:3 1",
  ], 8);

  // Refusals are explicit and publish nothing.
  for (const [name, source] of Object.entries({
    class: "define class C as\n  pub final int x: 20;\nend\npub fnc main(): int {\n  let C c = new C();\n  return c.x;\n}\n",
    "if expression": "pub fnc main(): int { return if 1 > 2 then 3 else 4 fi; }\n",
    "empty else": "pub fnc main(): int { let mut int x = 1; if x > 0 { set x <- 2; } else { } return x; }\n",
  })) {
    const refused = cover(source);
    assert.equal(refused.status, 1, name);
    assert.match(refused.stderr, /E_COVERAGE_UNSUPPORTED/, name);
    assert.equal(refused.stdout, "", name);
    assert.ok(!existsSync(at("m.json")), name);
  }

  // An existing map is never replaced.
  const source = "pub fnc main(): int { return 1; }\n";
  assert.equal(cover(source).status, 0);
  const before = readFileSync(at("m.json"));
  const again = spawnSync(compiler, ["--coverage-ir-v1", at("p.atto"), "src/p.atto", at("m.json")], { encoding: "utf8" });
  assert.equal(again.status, 1);
  assert.equal(again.stdout, "");
  assert.deepEqual(readFileSync(at("m.json")), before);
  for (const args of [["../p.atto", at("n.json")], ["p.atto"]])
    assert.equal(spawnSync(compiler, ["--coverage-ir-v1", at("p.atto"), ...args]).status, 2);
} finally {
  rmSync(dir, { recursive: true, force: true });
}
console.log("coverage IR v1: PASS");
