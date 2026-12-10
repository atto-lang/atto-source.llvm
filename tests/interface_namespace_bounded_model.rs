// Independent bounded namespace model; not production compiler qualification.
#[test]
fn namespace_model_matches_pairwise_oracle() {
    fn admit(xs: &[(usize, i32)]) -> bool {
        let mut fields = std::collections::HashSet::new();
        let mut methods = std::collections::HashSet::new();
        for &(name, arity) in xs {
            if arity == -1 {
                if methods.iter().any(|&(n, _)| n == name) || !fields.insert(name) { return false; }
            } else if fields.contains(&name) || !methods.insert((name, arity)) { return false; }
        }
        true
    }
    fn walk(xs: &mut Vec<(usize,i32)>, depth: usize, counts: &mut [usize;3]) {
        let expected = xs.iter().enumerate().all(|(i, &(n,a))|
            xs[i+1..].iter().all(|&(m,b)| n != m || (a >= 0 && b >= 0 && a != b)));
        assert_eq!(admit(xs), expected, "{xs:?}");
        let reverse: Vec<_> = xs.iter().rev().copied().collect();
        assert_eq!(admit(&reverse), expected);
        counts[0] += 1;
        counts[1] += usize::from(expected);
        let distinct = xs.iter().copied().collect::<std::collections::HashSet<_>>().len() == xs.len();
        counts[2] += usize::from(distinct && !expected);
        if depth > 0 {
            for n in 0..2 { for a in -1..=1 {
                xs.push((n,a)); walk(xs, depth-1, counts); xs.pop();
            }}
        }
    }
    let mut counts = [0;3];
    walk(&mut Vec::new(), 7, &mut counts);
    assert_eq!(counts, [335923,89,1868]);
}
