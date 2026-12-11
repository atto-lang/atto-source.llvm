import assert from 'node:assert/strict';
import {readFileSync,writeFileSync,mkdirSync} from 'node:fs';
import {createHash} from 'node:crypto';
import {join} from 'node:path';
const bytes=readFileSync('contracts/queue-delivery-v1/lease-guards.atto');
assert.equal(createHash('sha1').update('blob '+bytes.length+'\0').update(bytes).digest('hex'),'3618b3090f30a25c727d47538b811ed82bd87175');
const source=bytes.toString('utf8');
const dir=process.argv[2];assert.ok(dir);mkdirSync(dir);
const pairs=[
  ["if now < watermark { return 0; }","if now < 0 - 1 { return 0; }"],
  ["if deadline > now { return 0; }","if deadline > now + 1 { return 0; }"],
  ["if now < deadline {","if now < deadline + 1 {"],
  ["if token eq epoch {","if token eq token {"],
  ["if deadline < proposed { return 1; }","if deadline < proposed + 1 { return 1; }"]
];
writeFileSync(join(dir,'baseline.atto'),bytes,{flag:'wx'});
for(const [i,[needle,replacement]] of pairs.entries()){
  assert.equal(source.split(needle).length,2);
  writeFileSync(join(dir,'mutant-'+i+'.atto'),source.replace(needle,replacement),{flag:'wx'});
}
