import assert from 'node:assert/strict';
import {mkdtempSync,writeFileSync,rmSync} from 'node:fs';
import {tmpdir} from 'node:os';
import {join,resolve} from 'node:path';
import {spawnSync} from 'node:child_process';
assert.equal(process.argv.length,4,'real compiler and clang required');
const compiler=resolve(process.argv[2]),clang=process.argv[3];
const v=[-1n,0n,1n,2n,50n,100n,101n,4194304n,4194305n,2147483647n,2147483648n];
const budget=(u,n,b)=>b>0n&&b<=2147483647n&&u>=0n&&n>0n&&u+n<=b;
const nms=(a,b,i,t)=>a>0n&&a<=4194304n&&b>0n&&b<=4194304n&&i>=0n&&i<=a&&i<=b&&t>=0n&&t<=100n&&i*100n>(a+b-i)*t;
const tests=[];
for(const b of v)for(const u of [-1n,0n,b-1n,b,b+1n])for(const n of [0n,1n,b,b+1n])tests.push(['budget',[u,n,b],budget(u,n,b)]);
for(const a of [1n,2n,4194304n,4194305n])for(const b of [1n,2n,4194304n])for(const i of [-1n,0n,1n,a,b])for(const t of [0n,50n,100n,101n])tests.push(['nms',[a,b,i,t],nms(a,b,i,t)]);
const helpers=`fnc budget(u:int,n:int,b:int):int {
 if b < 1 then return 0; fi
 if b > 2147483647 then return 0; fi
 if u < 0 then return 0; fi
 if u > b then return 0; fi
 if n < 1 then return 0; fi
 if n <= b-u then return 1; fi
 return 0;
}
fnc nms(a:int,b:int,i:int,t:int):int {
 if a < 1 then return 0; fi
 if a > 4194304 then return 0; fi
 if b < 1 then return 0; fi
 if b > 4194304 then return 0; fi
 if i < 0 then return 0; fi
 if i > a then return 0; fi
 if i > b then return 0; fi
 if t < 0 then return 0; fi
 if t > 100 then return 0; fi
 if i*100 > (a+b-i)*t then return 1; fi
 return 0;
}
`;
const dir=mkdtempSync(join(tmpdir(),'llvm-vision-'));
const input=join(dir,'guest.atto'),ir=join(dir,'guest.ll'),exe=join(dir,'guest');
function run(cmd,args){const x=spawnSync(cmd,args,{cwd:dir,encoding:'utf8',timeout:30000,maxBuffer:8*1024*1024});assert.ifError(x.error);assert.equal(x.signal,null);return x;}
function execute(batch,wrong=false){
 const lines=batch.map(([name,args,expected],i)=>'if '+name+'('+args.join(',')+') neq '+(Number(expected)^(wrong&&i===0?1:0))+' then return 17; fi');
 writeFileSync(input,helpers+'pub fnc main():int {\n'+lines.join('\n')+'\nreturn 0;\n}\n');
 const compiled=run(compiler,['--target=host',input]);assert.equal(compiled.status,0,compiled.stderr);assert.ok(compiled.stdout.trim());writeFileSync(ir,compiled.stdout);
 for(const opt of ['-O0','-O2']){const link=run(clang,[opt,'-x','ir',ir,'-o',exe]);assert.equal(link.status,0,link.stderr);const guest=run(exe,[]);assert.equal(guest.status,wrong?17:0,guest.stderr);assert.equal(guest.stdout,'');}
}
try{execute([['budget',[0n,1n,1n],true]],true);for(let i=0;i<tests.length;i+=8)execute(tests.slice(i,i+8));console.log('LLVM_VISION_SCALAR_PASS cases='+tests.length+' optimizations=2');}finally{rmSync(dir,{recursive:true,force:true});}
