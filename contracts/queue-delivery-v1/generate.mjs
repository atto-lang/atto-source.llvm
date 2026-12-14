import assert from 'node:assert/strict';
import {readFileSync,writeFileSync,mkdirSync} from 'node:fs';
import {join} from 'node:path';
const source=readFileSync('contracts/queue-delivery-v1/lease-guards.atto','utf8');
const dir=process.argv[2];assert.ok(dir);mkdirSync(dir,{recursive:true});
writeFileSync(join(dir,'baseline.atto'),source);
const pairs=[["if now < watermark { return 0; }","if now < 0 - 1 { return 0; }"],["if deadline > now { return 0; }","if deadline > now + 1 { return 0; }"],["if deadline eq now { return 0; }","if deadline < now { return 0; }"],["if token neq epoch { return 0; }","if token < 1 { return 0; }"],["if deadline < proposed { return 1; }","if deadline < proposed + 1 { return 1; }"]];
for(const [i,[needle,replacement]] of pairs.entries()){
  assert.equal(source.split(needle).length,2);
  writeFileSync(join(dir,'mutant-'+i+'.atto'),source.replace(needle,replacement));
}
