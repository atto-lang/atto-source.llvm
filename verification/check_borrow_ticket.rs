// Exhaustive reduced-domain serialized borrow lifecycle, not scheduler proof.
use std::collections::{HashSet,VecDeque};
const MAX:u8=3;
type State=[u8;6]; // generation, phase, two modes, two ticket counters
fn step(s:State,act:u8,token:u8,ticket:u8)->State {
    let [mut g,mut p,x,y,u,v]=s;
    if token!=g { return s; }
    let mut m=[x,y]; let mut ts=[u,v];
    match act {
        0..=3=>{
            let i=usize::from(act/2); let mode=1+act%2;
            if p==0 && m[i]==0 && ts[i]<MAX &&
                (if mode==2 {m[1-i]==0} else {m[1-i]!=2}) {
                m[i]=mode; ts[i]+=1;
            }
        },
        4..=5=>{ let i=usize::from(act-4);
            if p<2 && m[i]!=0 && ticket==ts[i] {m[i]=0;} },
        6 if p==0=>p=1,
        7 if p==1 && m==[0,0]=>p=2,
        8 if p==2 && g<MAX=>{g+=1;p=3;ts=[0,0];},
        9 if p==3=>p=0,
        _=>{},
    }
    [g,p,m[0],m[1],ts[0],ts[1]]
}
fn main(){
    let start=[1,0,0,0,0,0];
    let mut seen=HashSet::from([start]); let mut todo=VecDeque::from([start]);
    let (mut transitions,mut changed)=(0usize,0usize);
    while let Some(s)=todo.pop_front(){
        let [g,p,x,y,u,v]=s;
        for act in 0..11u8 { for token in 0..5u8 { for ticket in 0..5u8 {
            let n=step(s,act,token,ticket);
            let [ng,np,nx,ny,nu,nv]=n;
            transitions+=1; changed+=usize::from(n!=s);
            assert!((1..=MAX).contains(&ng)&&np<=3&&nx<=2&&ny<=2&&nu<=MAX&&nv<=MAX);
            assert!(!(nx==2&&ny!=0 || ny==2&&nx!=0));
            assert!(!(np>=2&&(nx!=0||ny!=0)));
            assert!(!(nx!=0&&nu==0 || ny!=0&&nv==0));
            assert!(np!=3 || (nu==0&&nv==0));
            if token!=g {assert_eq!(n,s);}
            if ng==g {assert!(nu>=u&&nv>=v);}
            if p==1&&act<4 {assert_eq!(n,s);}
            if p==1&&(x!=0||y!=0)&&act==7 {assert_eq!(n,s);}
            if (4..6).contains(&act)&&ticket!=[u,v][usize::from(act-4)] {assert_eq!(n,s);}
            if p==0&&act<4&&[u,v][usize::from(act/2)]==MAX {assert_eq!(n,s);}
            if seen.insert(n) {todo.push_back(n);}
        }}}
    }
    assert_eq!((seen.len(),transitions,changed),(488,134200,2891));
    println!("BORROW_TICKET_BOUNDED_PASS states={} transitions={} unchanged={} changed={}",seen.len(),transitions,transitions-changed,changed);
}
