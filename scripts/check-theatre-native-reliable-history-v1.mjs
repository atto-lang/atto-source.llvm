import { readFileSync, statSync } from "node:fs";
import { check_native_history, native_tests } from "../models/theatre-native-reliable-history-v1.mjs";
try {
  if (process.argv.length === 3 && process.argv[2] === "--self-test") {
    console.log(JSON.stringify(native_tests()));
  } else if (process.argv.length === 3) {
    const file = process.argv[2], stat = statSync(file);
    if (!stat.isFile() || stat.size > 1048576) throw Error("invalid fixture file");
    const lines = readFileSync(file, "utf8").trimEnd().split("\n");
    if (lines.length !== 32) throw Error("expected 32 complete native fixture histories");
    const expected = ["p","q","ra","blocked","rb","next","ra2","rb2","empty_a","empty_b"];
    for (const [i, line] of lines.entries()) {
      const h = JSON.parse(line), r = check_native_history(h);
      if (r.status !== "LINEARIZABLE") throw Error("trial "+i+" "+JSON.stringify(r));
      if (h.capacity !== 1 || JSON.stringify(h.subscribers) !== '["a","b"]' ||
          JSON.stringify(h.operations.map(o=>o.id)) !== JSON.stringify(expected))
        throw Error("fixture coverage mismatch");
      const [p,q] = h.operations;
      if (!(p.start < q.end && q.start < p.end)) throw Error("missing overlap");
      const shapes = [["publish","alpha"],["publish","beta"],["read","a"],["publish","blocked"],["read","b"],["publish","next"],["read","a"],["read","b"],["read","a"],["read","b"]];
      for (const [j,o] of h.operations.entries()) {
        const [kind,arg] = shapes[j];
        if (o.kind !== kind || (kind==="publish"?o.arg.value:o.arg.subscriber)!==arg)
          throw Error("unexpected operation argument");
      }
      // Assert the intended coverage, not merely existence of a legal ordering.
      if ([p,q].filter(o=>o.result.backpressured).length !== 1 ||
          !h.operations[3].result.backpressured || h.operations[5].result.backpressured ||
          !h.operations.slice(6,8).every(o=>o.result.present && o.result.value==="next") ||
          h.operations.slice(8).some(o=>o.result.present))
        throw Error("missing backpressure or drain witnesses");
    }
    console.log("NATIVE_HOST_TRACE_FIXTURE_PASS histories=32 operations=320; NOT_COMPILED_GUEST_PARITY");
  } else throw Error("use --self-test or one fixture JSONL file");
} catch(e) { console.error(String(e.message)); process.exitCode=1; }
