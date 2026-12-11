// Bounded independent SC scan reference; immutable ancestry and monotone cancellation.
// Not runtime refinement or weak-memory verification.
fn scan(cuts: &[usize]) -> Option<usize> {
    cuts.iter().enumerate().find_map(|(i, &cut)| (cut <= i).then_some(i))
}
fn main() {
    let (mut states, mut checks, mut skipped, mut late) = (0, 0, 0, 0);
    for depth in 1usize..=6 {
        let radix = depth + 2;
        for mut code in 0..radix.pow(depth as u32) {
            let mut cuts = vec![0; depth];
            for cut in &mut cuts { *cut = code % radix; code /= radix; }
            states += 1;
            let observed: Vec<bool> = cuts.iter().enumerate().map(|(i,&c)| c > i).collect();
            let failed = scan(&cuts);
            let accepted = failed.is_none();
            let initially_active = cuts.iter().all(|&c| c > 0);
            let finally_active = cuts.iter().all(|&c| c > depth);
            assert_eq!(accepted, observed.iter().all(|&v| v));
            assert!(!accepted || initially_active);
            assert!(failed.map_or(true, |i| cuts[i] <= depth));
            assert!(failed.map_or(true, |i| observed[..i].iter().all(|&v| v) && !observed[i]));
            checks += 4;
            if accepted && !finally_active { late += 1; }
            if scan(&cuts[..depth-1]).is_none() && !initially_active { skipped += 1; }
        }
    }
    let trace = [[true, false], [true, true]];
    assert!((0..2).all(|i| trace[i][i]) && !trace[0].iter().all(|&v| v));
    assert_eq!((states, checks, skipped, late), (280391, 1121564, 2956, 5906));
    println!("OWNER_SCOPE_SCAN_REFERENCE_PASS states={states} checks={checks} skip_witnesses={skipped} success_then_cancel={late} reactivation_witnesses=1");
}
