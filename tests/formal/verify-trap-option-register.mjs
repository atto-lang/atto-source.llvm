// Translate only the closed, memory-free LLVM IR grammar used by the kernel.
// SMT models defined-bit arguments; caller ownership/poison and machine ABI are separate.
import assert from 'node:assert/strict';
import {readFileSync} from 'node:fs';
import {pathToFileURL} from 'node:url';
export function translate(source) {
  const lines=source.split('\n').map(l=>l.split(';')[0].trim()).filter(Boolean);
  assert.equal(lines.shift(),'define { i64, i64 } @atto_trap_option_register(i32 %tag, i64 %payload) nounwind memory(none) {');
  assert.equal(lines.shift(),'entry:'); assert.equal(lines.pop(),'}');
  const env=new Map([['tag',{type:'i32',term:'tag'}],['payload',{type:'i64',term:'payload'}]]);
  const term=(v,type)=>{
    if(v.startsWith('%')) {const x=env.get(v.slice(1));assert.equal(x?.type,type,'undefined or mistyped operand');return x.term;}
    assert.match(v,/^(0|[1-9][0-9]*)$/); const width=Number(type.slice(1));
    assert.ok(BigInt(v)<(1n<<BigInt(width))); return `(_ bv${v} ${width})`;
  };
  const put=(name,type,t)=>{assert.ok(!env.has(name),'duplicate SSA name');env.set(name,{type,term:t});};
  const atom='(%[a-z_][a-z_0-9]*|[0-9]+)';
  const select=new RegExp(`^%([a-z_][a-z_0-9]*) = select i1 (%[a-z_][a-z_0-9]*), i64 ${atom}, i64 ${atom}$`);
  const eq=new RegExp(`^%([a-z_][a-z_0-9]*) = icmp eq i32 ${atom}, ${atom}$`);
  const insert=new RegExp(`^%([a-z_][a-z_0-9]*) = insertvalue \\{ i64, i64 \\} (zeroinitializer|%[a-z_][a-z_0-9]*), i64 ${atom}, ([01])$`);
  const ret=lines.pop()?.match(/^ret \{ i64, i64 \} %([a-z_][a-z_0-9]*)$/);
  assert.ok(ret,'missing aggregate return');
  assert.ok(lines.length>0&&lines.length<=32,'instruction bound');
  for(const line of lines){
    let m;
    if((m=line.match(eq))) put(m[1],'i1',`(= ${term(m[2],'i32')} ${term(m[3],'i32')})`);
    else if((m=line.match(select))) put(m[1],'i64',`(ite ${term(m[2],'i1')} ${term(m[3],'i64')} ${term(m[4],'i64')})`);
    else if((m=line.match(insert))){
      const pair=m[2]==='zeroinitializer'?['(_ bv0 64)','(_ bv0 64)']:[...term(m[2],'pair')];
      pair[Number(m[4])]=term(m[3],'i64'); put(m[1],'pair',pair);
    } else assert.fail('unsupported LLVM instruction: '+line);
  }
  const [kind,value]=term('%'+ret[1],'pair');
  const pre=`(set-logic QF_BV)\n(declare-const tag (_ BitVec 32))\n(declare-const payload (_ BitVec 64))\n(define-fun kind () (_ BitVec 64) ${kind})\n(define-fun value () (_ BitVec 64) ${value})\n`;
  const obligations=[
    ['P01 Some preserves all 64 payload bits','(and (= tag #x00000001) (or (distinct kind (_ bv0 64)) (distinct value payload)))'],
    ['P02 None returns absence and clears inactive payload','(and (= tag #x00000000) (or (distinct kind (_ bv1 64)) (distinct value (_ bv0 64))))'],
    ['P03 every other 32-bit tag rejects','(and (distinct tag #x00000000) (distinct tag #x00000001) (or (distinct kind (_ bv2 64)) (distinct value (_ bv0 64))))'],
    ['P04 output discriminant is closed','(bvugt kind (_ bv2 64))']
  ];
  return pre+obligations.map(([label,assertion])=>`(echo "${label}")\n(push)(assert ${assertion})(check-sat)(pop)\n`).join('');
}
if(process.argv[1]&&pathToFileURL(process.argv[1]).href===import.meta.url)process.stdout.write(translate(readFileSync(process.argv[2],'utf8')));
