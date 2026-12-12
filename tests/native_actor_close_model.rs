//! Exhaustive finite abstraction of one mailbox's admission, worker and close.
//! Queue cap 2, three unique send attempts, one active handler; no OS fairness
//! or memory-model claim. Explore all enabled transition orders to retirement.
use std::collections::{BTreeSet, VecDeque};

#[derive(Clone, Debug, PartialEq, Eq, PartialOrd, Ord)]
struct State {
    attempted: u8, accepted: Vec<u8>, queue: VecDeque<u8>,
    active: Option<u8>, processed: Vec<u8>, closed: bool, retired: bool,
}
#[test]
fn bounded_close_drain_invariants() {
    let start = State { attempted: 0, accepted: vec![], queue: VecDeque::new(),
        active: None, processed: vec![], closed: false, retired: false };
    let mut todo = vec![start];
    let mut visited = BTreeSet::new();
    let mut transitions = 0;
    let mut assertions = 0;
    let mut terminals = 0;
    while let Some(s) = todo.pop() {
        if !visited.insert(s.clone()) { continue; }
        let mut observed = s.processed.clone();
        observed.extend(s.active);
        observed.extend(s.queue.iter().copied());
        assert_eq!(observed, s.accepted);
        assert!(s.queue.len() <= 2);
        assert_eq!(s.accepted.iter().copied().collect::<BTreeSet<_>>().len(), s.accepted.len());
        assert!(!s.retired || (s.closed && s.active.is_none() && s.queue.is_empty() && s.processed == s.accepted));
        assertions += 4;
        let mut next = Vec::new();
        for id in 0..3u8 {
            if s.attempted & (1 << id) != 0 { continue; }
            let mut n = s.clone();
            n.attempted |= 1 << id;
            if !s.closed && s.queue.len() < 2 {
                n.accepted.push(id); n.queue.push_back(id);
            }
            next.push(n);
        }
        if !s.closed {
            let mut n = s.clone(); n.closed = true; next.push(n);
        }
        if !s.retired && s.active.is_none() && !s.queue.is_empty() {
            let mut n = s.clone(); n.active = n.queue.pop_front(); next.push(n);
        }
        if let Some(id) = s.active {
            let mut n = s.clone(); n.active = None; n.processed.push(id); next.push(n);
        }
        if s.closed && !s.retired && s.active.is_none() && s.queue.is_empty() {
            let mut n = s.clone(); n.retired = true; next.push(n);
        }
        if next.is_empty() {
            assert!(s.retired && s.attempted == 7 && s.processed == s.accepted);
            assertions += 1; terminals += 1;
        }
        for n in next {
            assert!(!s.closed || (n.closed && n.accepted == s.accepted));
            assert!(!s.retired || n.retired);
            assertions += 2; transitions += 1; todo.push(n);
        }
    }
    assert!(terminals > 0);
    eprintln!("ACTOR_CLOSE_MODEL_PASS states={} transitions={transitions} assertions={assertions} terminals={terminals}", visited.len());
}
