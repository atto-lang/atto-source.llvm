// Experimental consumer of the checked Atto live-select frontend.
// node emit.mjs <atto-source.js checkout> <input.atto> >guest.ll
import {readFileSync} from 'node:fs';
import {resolve} from 'node:path';
import {pathToFileURL} from 'node:url';
const [root,input]=process.argv.slice(2);
const frontend=await import(pathToFileURL(resolve(root,'src/live-select-compiler-v1.mjs')));
const unit=frontend.lowerLiveSelectV1(readFileSync(input,'utf8'),{rendezvous:true,groupRendezvous:true,mixedGroups:true});
if (unit.version!==1) throw Error('unsupported select IR');
const declarations=new Set(), functions=[];
let out=[], id=0, temporary=-1;
function op(name,...args) {
  const types=args.map(x=>String(x).startsWith('@') || x==='null' ? 'ptr':'i64');
  declarations.add('declare i64 @at_'+name+'('+['ptr',...types].join(', ')+')');
  const v='%v'+id++;
  const params=['ptr %ctx',...args.map((x,i)=>types[i]+' '+x)];
  out.push('  '+v+' = call i64 @at_'+name+'('+params.join(', ')+')');
  return v;
}
function projection(tree) {
  if (tree===null) return 'null';
  const name='@project'+id++, saved=out;
  out=['define internal i64 '+name+'(ptr %ctx, i64 %receipt) uwtable {'];
  function branch(node) {
    if (node[0]!=='if') {
      const v=expr(node);
      out.push('  ret i64 '+v);
      return;
    }
    const n=id++, guard=expr(node[1]);
    out.push('  %test'+n+' = icmp ne i64 '+guard+', 0',
      '  br i1 %test'+n+', label %yes'+n+', label %no'+n,'yes'+n+':');
    branch(node[2]);
    out.push('no'+n+':');
    branch(node[3]);
  }
  branch(tree);
  functions.push(...out,'}');
  out=saved;
  return name;
}
function receive(key,mir,tree) {
  const a=mir.sources;
  if (a.length>64) throw Error('E_NATIVE_SELECT_WIDTH');
  const fn=projection(tree);
  if (mir.mode==='single') op('put',key,a[0],fn);
  else {
    const name='@sources'+id++;
    functions.push(name+' = private constant ['+a.length+' x i64] ['+
      a.map(slot=>'i64 '+slot).join(', ')+'], align 8');
    op('group',key,mir.take,a.length,name,fn);
  }
}
function expr(node) {
  if (typeof node==='string' && /^-?\d+$/.test(node)) return node;
  const [kind,a,b,c]=node;
  switch (kind) {
    case 'local': return op('load',a);
    case 'field': return op(b,op('load',a));
    case 'part': return op('part',op('load',a),b,+c);
    case '+': case '-': return op(kind==='+'?'add':'sub',expr(a),expr(b));
    case 'selected': return op('selected','%receipt',a);
    case 'member': return op('member','%receipt',a,+(b==='bool01'));
    case 'start': return op('start',a,+b);
    case 'join': {
      // Joins in this checked profile occur only at statement boundaries
      // or as a complete initializer. Locals already live in the owner frame.
      const ticket=expr(a), resume='@resume'+id++;
      const status=op('suspend',ticket,resume);
      out.push('  ret i64 '+status,'}',
        'define internal i64 '+resume+'(ptr %ctx, i64 %joined) uwtable {');
      return '%joined';
    }
    case 'static': {
      const slot=temporary--;
      op('plan',slot);
      a.forEach(([mir,tree],k)=>receive(k,mir,tree));
      op('publish',slot);
      return op('start',slot,0);
    }
    default: throw Error('E_NATIVE_SELECT_EXPR '+kind);
  }
}
function edit([kind,slot,key,a,b]) {
  switch (kind) {
    case 'edit': key.forEach(edit); break;
    case 'clear': op(kind); break;
    case 'remove_arm': case 'remove': case 'disable': case 'enable': op(kind,key); break;
    case 'put': op(kind,key,a,'null'); break;
    case 'send': op(kind,key,a,expr(b)); break;
    case 'after': op(kind,key,a); break;
    case 'group': receive(key,a,b); break;
    default: throw Error('E_NATIVE_SELECT_EDIT '+kind);
  }
}
out.push('define i64 @at_guest(ptr %ctx) uwtable {');
for (const node of unit.body) {
  const [kind,a,b,c]=node;
  switch (kind) {
    case 'let':
      if (b==='Channel') {
        op('channel',a,c[1]);
      } else if (b==='ArmHandle') op('handle',a,c[1],c[2]);
      else if (b==='SelectPlan') op('plan',a);
      else {
        const value=expr(c);
        op('store',a,b==='int' && c[0]==='join'?op('value',value):value);
      }
      break;
    case 'write': op(kind,a,expr(b)); break;
    case 'cancel': op(kind,op('load',a)); break;
    case 'join': expr(node); break;
    case 'return': out.push('  ret i64 '+expr(a)); break;
    default: edit(node); op('publish',a);
  }
}
process.stdout.write([...declarations,...functions,...out,'}',''].join('\n'));
