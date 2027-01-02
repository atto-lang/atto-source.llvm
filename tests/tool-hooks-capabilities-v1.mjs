// `oreslang-llvmc --instrument-capabilities` prints an atto.tool-hooks.v1
// manifest whose claims match what --index-facts-v1 really emits (I8).
import assert from "node:assert/strict";
import { execFileSync, spawnSync } from "node:child_process";
import { mkdtempSync, rmSync, writeFileSync } from "node:fs";
import { tmpdir } from "node:os";
import { join } from "node:path";

const compiler = process.argv[2];
const manifest = JSON.parse(execFileSync(compiler, ["--instrument-capabilities"], { encoding: "utf8" }));
assert.equal(manifest.schema, "atto.tool-hooks.capabilities.v1");
assert.equal(manifest.contract, "atto.tool-hooks.v1");
assert.equal(manifest.tools.index.level, "L1");
assert.deepEqual(manifest.tools.coverage, { modes: ["aot"], level: "L1" });
for (const tool of ["profiler", "debugger", "tracer"])
  assert.deepEqual(manifest.tools[tool], { modes: [], level: "L0" }, tool);
assert.equal(Object.keys(manifest.hooks).length, 29, "complete hook catalogue");
assert.equal(spawnSync(compiler, ["--instrument-capabilities", "extra"]).status, 2);

const dir = mkdtempSync(join(tmpdir(), "atto-tool-hooks-"));
try {
  const source = join(dir, "line.atto");
  writeFileSync(source, "fnc add(a: int, b: int): int {\n  val c = a + b;\n  return c;\n}\nfnc main(): int {\n  val x = add(1, 2);\n  return x;\n}\n");
  const kinds = new Set(execFileSync(compiler, ["--index-facts-v1", source, "src/line.atto"], { encoding: "utf8" })
    .trim().split("\n").map((line) => JSON.parse(line).kind));
  // Update the manifest and this table together when the producer grows.
  for (const [hook, kind] of [["fn.enter", "function"], ["call", "call"]]) {
    assert.ok(kinds.has(kind), kind);
    assert.equal(manifest.hooks[hook].index, "partial", hook);
  }
  // Covered (tests/coverage-ir-v1.mjs), but not exported as index facts.
  for (const [hook, kind] of [["stmt", "site"], ["branch.arm", "guard"]]) {
    assert.ok(!kinds.has(kind), kind);
    assert.deepEqual(manifest.hooks[hook], { coverage: "supported", "*": "unsupported" }, hook);
  }
} finally {
  rmSync(dir, { recursive: true, force: true });
}
console.log("tool-hooks capabilities v1: PASS");
