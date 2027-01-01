// A deferred cleanup is registered so that it also runs when the program fails.
// The compiler keeps { previous, cleanup, capture } in a stack node and links it
// at @atto.cleanup.top. This finds the steps that use a capture slot:
//   register: the slot's address is stored in field 2 of a node
//   link:     that node becomes the top
//   unlink:   the node's previous entry becomes the top again
// Only these exact instructions count. Any other use of a slot stays an error.
const TOP="@atto.cleanup.top";
export function cleanupSteps(lines,slotPattern){
  // Local names such as %2 repeat in every function, so look at one at a time.
  const steps=new Map();let from=0;
  const flush=to=>{for(const [i,s] of functionSteps(lines.slice(from,to),slotPattern))steps.set(from+i,s);from=to;};
  lines.forEach((line,i)=>{if(line.startsWith("define "))flush(i);});
  flush(lines.length);
  return steps;
}
function functionSteps(lines,slotPattern){
  const fields=new Map(),previous=new Map(),owner=new Map(),steps=new Map();
  for(const raw of lines){
    const line=raw.trim();let m;
    if(m=line.match(/^(%[\w.$]+) = getelementptr inbounds (?:nuw )?\{ ptr, ptr, ptr \}, ptr (%cleanup\.node\d*), i32 0, i32 ([012])$/))
      fields.set(m[1],{node:m[2],field:+m[3]});
    else if(m=line.match(/^(%[\w.$]+) = load ptr, ptr (%[\w.$]+), align 8$/)){
      const f=fields.get(m[2]);if(f&&f.field===0)previous.set(m[1],f.node);
    }
  }
  const slot=new RegExp("^store ptr ("+slotPattern+"), ptr (%[\\w.$]+), align 8$");
  lines.forEach((raw,i)=>{
    const m=raw.trim().match(slot);if(!m)return;
    const f=fields.get(m[2]);if(!f||f.field!==2)return;
    if(owner.has(f.node))throw Error("cleanup node holds two captures: "+raw);
    owner.set(f.node,m[1]);steps.set(i,{id:m[1],op:"register"});
  });
  lines.forEach((raw,i)=>{
    const m=raw.trim().match(/^store ptr (%[\w.$]+), ptr @atto\.cleanup\.top, align 8$/);if(!m)return;
    if(owner.has(m[1]))steps.set(i,{id:owner.get(m[1]),op:"link"});
    else if(owner.has(previous.get(m[1])))steps.set(i,{id:owner.get(previous.get(m[1])),op:"unlink"});
  });
  return steps;
}
// The registration of one slot, for the checkers' own controls.
export function registration(id,n){
  const node="%cleanup.node"+n;
  return {
    link:[`%cleanup.previous${n} = getelementptr inbounds nuw { ptr, ptr, ptr }, ptr ${node}, i32 0, i32 0`,
      `%capture.field${n} = getelementptr inbounds nuw { ptr, ptr, ptr }, ptr ${node}, i32 0, i32 2`,
      `store ptr ${id}, ptr %capture.field${n}, align 8`,
      `store ptr ${node}, ptr ${TOP}, align 8`].join("\n"),
    unlink:[`%restored${n} = load ptr, ptr %cleanup.previous${n}, align 8`,
      `store ptr %restored${n}, ptr ${TOP}, align 8`].join("\n"),
  };
}
