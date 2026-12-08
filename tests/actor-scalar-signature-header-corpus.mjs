// Execute exact JSONL source strings through the C++ header admission path.
// A parse error is fatal, not a successful signature rejection.
import { readFileSync } from "node:fs";
import { createHash } from "node:crypto";
import { spawnSync } from "node:child_process";
import assert from "node:assert/strict";
const [file,binary,expectedDigest] = process.argv.slice(2);
assert.match(expectedDigest,/^[0-9a-f]{64}$/);
const bytes=readFileSync(file);
assert.ok(bytes.length<=16*1024*1024);
const digest=createHash("sha256").update(bytes).digest("hex");
assert.equal(digest,expectedDigest);
const input=new TextDecoder("utf-8",{fatal:true}).decode(bytes);
assert.ok(input.endsWith("\n"));
const rows=input.slice(0,-1).split("\n").map(JSON.parse);
assert.equal(rows.length,3969);
const frames=[];
for (const [i,row] of rows.entries()) {
  assert.equal(row.id,`scalar-signature-${String(Math.floor(i/63)).padStart(2,"0")}-${String(i%63).padStart(2,"0")}`);
  assert.equal(row.stage,"static_signature");
  assert.equal(row.bodyCertified,false); assert.equal(row.runtimeAuthority,false);
  const keys=["src/actor.atto","src/contract.atto","src/method.atto"];
  assert.deepEqual(Object.keys(row.sourceUnits).sort(),[...keys].sort());
  const payload=keys.map(k=>Buffer.from(row.sourceUnits[k],"utf8"));
  frames.push(Buffer.from(payload.map(p=>p.length).join(" ")+"\n"),...payload);
}
const child=spawnSync(binary,[],{input:Buffer.concat(frames),maxBuffer:1024*1024,timeout:60000,encoding:"utf8"});
assert.ifError(child.error); assert.equal(child.status,0,child.stderr);
assert.ok(child.stdout.endsWith("\n"));
const actual=child.stdout.slice(0,-1).split("\n");
assert.equal(actual.length,rows.length);
let accepted=0,rejected=0;
for(const [i,row] of rows.entries()) {
  assert.ok(["accept_metadata_only","reject"].includes(row.expect));
  assert.equal(actual[i],row.expect,row.id);
  if(actual[i]==="accept_metadata_only") accepted++; else rejected++;
}
assert.equal(accepted,63); assert.equal(rejected,3906);
assert.equal(createHash("sha256").update(readFileSync(file)).digest("hex"),digest);
console.log(`LLVM_ACTOR_HEADER_CORPUS sha256=${digest} cases=${rows.length} accepted=${accepted} rejected=${rejected} scope=header_only`);
