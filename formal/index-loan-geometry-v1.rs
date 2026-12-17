use std::{io::Write,process::{Command,Stdio}};
const MODEL:&str=include_str!("index-loan-geometry-v1.smt2");
fn solve(s:&str)->Vec<String>{
 let mut c=Command::new("z3").args(["-in","-smt2","-T:15"]).stdin(Stdio::piped()).stdout(Stdio::piped()).stderr(Stdio::piped()).spawn().unwrap();
 c.stdin.take().unwrap().write_all(s.as_bytes()).unwrap();
 let r=c.wait_with_output().unwrap();assert!(r.status.success()&&r.stderr.is_empty(),"{r:?}");
 let v:Vec<String>=String::from_utf8(r.stdout).unwrap().lines().map(str::to_owned).collect();
 assert_eq!(v.len(),6);assert!(v.iter().all(|x|x=="sat"||x=="unsat"));v
}
fn main(){
 assert_eq!(solve(MODEL),["unsat","unsat","unsat","sat","sat","sat"]);
 let mutations=[
 ("inclusive-index","(<= hi l)","(<= hi (+ l 1))",0),
 ("inclusive-field","(<= (+ o w) p)","(<= (+ o w) (+ p 1))",0),
 ("omit-field","(<= (+ o w) p)","false",1),
 ("bad-offset-bound","(<= (+ o w) s)","true",2)
 ];
 for(name,old,new,i)in mutations{assert_eq!(MODEL.matches(old).count(),1);let v=solve(&MODEL.replacen(old,new,1));assert_eq!(v[i],"sat","undetected {name}: {v:?}");println!("GEOMETRY_MUTATION_DETECTED {name} {v:?}");}
 println!("INDEX_LOAN_GEOMETRY_ABSTRACT_PASS 3 UNSAT 3 SAT 4 MUTANTS");
}
