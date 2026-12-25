// Candidate portable logical-work oracle. Tiny trusted fixtures only.
function costOracle(wire){
  // Trusted tiny fixtures only; independently ground each rule prefix over its
  // typed Cartesian domain. Not a production decoder or bounded evaluator.
  const domains=new Map(),relations=new Map(),rules=[],known=new Set();
  const key=tuple=>tuple.join(",");
  for(const line of wire.trimEnd().split("\n").slice(1)){
    const [tag,...f]=line.split("|");
    if(tag==="C"){if(!domains.has(f[1]))domains.set(f[1],[]);domains.get(f[1]).push(f[0]);}
    else if(tag==="R")relations.set(f[0],f.slice(1));
    else if(tag==="F")known.add(key(f));
    else if(tag==="Q")rules.push({head:f[1].split(","),body:f.slice(2).map(x=>x.split(","))});
    else throw Error("fixture");
  }
  const substitutions=(atoms,visit)=>{
    const types=new Map();
    for(const atom of atoms)for(let i=1;i<atom.length;i++)if(atom[i][0]==="?")types.set(atom[i],relations.get(atom[0])[i-1]);
    const vars=[...types],env=new Map();
    const walk=i=>{
      if(i===vars.length){visit(env);return;}
      const [name,type]=vars[i];
      for(const value of domains.get(type)||[]){env.set(name,value);walk(i+1);}
      env.delete(name);
    };walk(0);
  };
  const ground=(atom,env)=>key(atom.map(x=>x[0]==="?"?env.get(x):x));
  let work=known.size,rounds=0;
  while(true){
    if(++rounds>20)throw Error("fixture universe");
    const snapshot=new Set(known),counts=new Map([...relations.keys()].map(r=>[r,0]));
    for(const fact of snapshot){const r=fact.split(",")[0];counts.set(r,counts.get(r)+1);}
    work+=1+relations.size+snapshot.size+rules.length;
    const next=new Set(snapshot);
    for(const rule of rules){
      for(let depth=0;depth<=rule.body.length;depth++){
        const prefix=rule.body.slice(0,depth);
        let matches=0;
        substitutions(prefix,env=>{
          if(prefix.every(a=>snapshot.has(ground(a,env)))){
            matches++;
            if(depth===rule.body.length)next.add(ground(rule.head,env));
          }
        });
        work+=matches*(depth===rule.body.length?2:1+counts.get(rule.body[depth][0]));
      }
    }
    if(next.size===snapshot.size){work+=next.size;return {work,facts:[...next].sort()};}
    for(const fact of next)known.add(fact);
  }
}

function workCases(){
  const H="ATTO-ONTOLOGY-FINITE/1\n",rows=[];
  for(let mask=0;mask<512;mask++){
    let wire=H+"C|a|N\nC|b|N\nC|c|N\nR|e|N|N\nR|r|N|N\n";
    for(let i=0;i<9;i++)if(mask&(1<<i))wire+=`F|e|${"abc"[Math.floor(i/3)]}|${"abc"[i%3]}\n`;
    wire+="Q|b|r,?x,?y|e,?x,?y\nQ|t|r,?x,?z|r,?x,?y|e,?y,?z\n";
    rows.push([`graph-${mask}`,wire]);
  }
  for(let program=0;program<256;program++)for(let asserted=0;asserted<4;asserted++){
    let wire=H+"R|a\nR|b\n";
    for(let i=0;i<2;i++)if(asserted&(1<<i))wire+=`F|${"ab"[i]}\n`;
    for(let i=0;i<8;i++)if(program&(1<<i))wire+=`Q|r${i}|${"ab"[i>>2]}`+[0,1].filter(j=>i&(1<<j)).map(j=>"|"+"ab"[j]).join("")+"\n";
    rows.push([`ground-${program}-${asserted}`,wire]);
  }
  // Body-only variables and repeated occurrences: count all full matches,
  // including attempts to insert the same head from different witnesses.
  rows.push(["body-only-duplicate-head",H+"C|a|N\nC|b|N\nR|p|N\nR|q\nF|p|a\nF|p|b\nQ|r|q|p,?x\n"]);
  rows.push(["repeated-variable",H+"C|a|N\nC|b|N\nR|p|N|N\nR|q|N\nF|p|a|b\nF|p|b|b\nQ|r|q,?x|p,?x,?x\n"]);
  rows.push(["empty-type",H+"R|p|Missing\nR|q\nQ|r|q|p,?x\n"]);
  rows.push(["empty-program",H]);
  rows.push(["ground-rule",H+"R|a\nQ|r|a\n"]);
  return rows;
}

export { costOracle, workCases };
