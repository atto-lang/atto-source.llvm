// Standalone LLVM IR refinement oracle. Link against the selected IR object.
extern "C" { fn checked(op: i32, a: i64, b: i64, out: *mut i64) -> i32; }

const SENTINEL: i64 = 0x123456789abcdef;
const EDGES: [i64; 13] = [i64::MIN, i64::MIN+1, -3037000500, -3037000499,
    -2,-1,0,1,2,3037000499,3037000500,i64::MAX-1,i64::MAX];

fn oracle(op: i32, a: i64, b: i64) -> (i32, i64) {
    let (a,b) = (i128::from(a),i128::from(b));
    if (op==4 || op==5) && b==0 { return (2,SENTINEL); }
    let v = match op { 0=>a+b,1=>a-b,2=>a*b,3=>-a,4=>a/b,5=>a%b,
        _=>return (3,SENTINEL) };
    match i64::try_from(v) { Ok(v)=>(0,v), Err(_)=>(1,SENTINEL) }
}
fn next(seed: &mut u64) -> i64 {
    *seed=seed.wrapping_add(0x9e3779b97f4a7c15);
    let mut z=*seed;
    z=(z^(z>>30)).wrapping_mul(0xbf58476d1ce4e5b9);
    z=(z^(z>>27)).wrapping_mul(0x94d049bb133111eb);
    (z^(z>>31)) as i64
}
fn check(op: i32,a:i64,b:i64,counts:&mut [usize;3]) {
    let expected=oracle(op,a,b);
    let mut out=SENTINEL;
    // SAFETY: the linked reference accepts a writable, aligned i64 output.
    let actual=unsafe { checked(op,a,b,&mut out) };
    if (actual,out)!=expected {
        eprintln!("REFINEMENT_MISMATCH op={op} a={a} b={b} expected={expected:?} actual=({actual},{out})");
        std::process::exit(1);
    }
    if op<6 { counts[expected.0 as usize]+=1; }
}
fn main() {
    let mut pairs=Vec::new();
    for a in EDGES { for b in EDGES { pairs.push((a,b)); } }
    let mut seed=20261210;
    for _ in 0..4096 { pairs.push((next(&mut seed),next(&mut seed))); }
    for b in EDGES { for _ in 0..64 { pairs.push((next(&mut seed),b)); } }
    assert_eq!(pairs.len(),5097);
    let mut counts=[0;3];
    for (a,b) in pairs { for op in 0..6 { check(op,a,b,&mut counts); } }
    check(6,0,0,&mut counts);
    assert_eq!(counts.iter().sum::<usize>(),30582);
    assert_eq!(counts,[23338,7090,154],"deterministic corpus coverage changed");
    println!("I64_REFINEMENT_PASS comparisons=30582 value={} overflow={} zero={} invalid_dispatch=pass",counts[0],counts[1],counts[2]);
}
