import { lower } from './frontend.mjs';
import { readFileSync, writeFileSync } from 'node:fs';
const p = lower(readFileSync(process.argv[2], 'utf8'));
if (p.counter) throw Error('expected closed caller');
const n = p.instances.length;
const code = [
  '#define atto_actor_print_i64 emit_scalar',
  '#define atto_actor_finish join_workers',
  '#include "runtime/actor_runtime.c"',
  '#undef atto_actor_finish',
  '#undef atto_actor_print_i64',
  'static int64_t reply[' + n + '];',
  'static int received[' + n + '];',
  'void atto_actor_print_i64(int64_t value,int32_t newline){',
  ' if(!active_actor){emit_scalar(value,newline);return;}',
  ' int i=active_actor->type_id;',
  ' if(i<0 || i>=' + n + ' || received[i])abort();',
  ' reply[i]=value; received[i]=1;',
  '}',
  'void atto_actor_finish(void){',
  ' join_workers();',
  ' for(int i=0;i<' + n + ';i++)if(!received[i])abort();',
  ...p.writes.map((w) =>
    typeof w === 'string' ? ' fputs(' + JSON.stringify(w) + ',stdout);' : ' emit_scalar(reply[' + w + '],0);',
  ),
  '}',
];
writeFileSync(process.argv[3], code.join('\n'), { flag: 'wx' });
