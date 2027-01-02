//! Every state of the model in docs/formal/NativeOwnershipLoans.tla.
//!
//! This checks the model, not the compiler.
use crate::require;
use std::collections::{BTreeSet, VecDeque};

const LOANS: [u8; 2] = [0, 1];

/// One owner of a value, its shared loans as a bit set, and its exclusive loan.
#[derive(Clone, Copy, Debug, PartialEq, Eq, PartialOrd, Ord)]
struct State {
    moved: bool,
    readers: u8,
    writer: Option<u8>,
    suspended: bool,
}

impl State {
    fn lent(self) -> bool {
        self.readers != 0 || self.writer.is_some()
    }

    /// No exclusive loan beside a shared one, and no loan of a moved or suspended value.
    fn safe(self) -> bool {
        !(self.writer.is_some() && self.readers != 0) && !(self.lent() && (self.moved || self.suspended))
    }
}

fn next(state: State) -> Vec<State> {
    let mut all = Vec::new();
    if !state.moved && !state.suspended && state.writer.is_none() {
        let free = LOANS.into_iter().filter(|loan| state.readers & (1 << loan) == 0);
        all.extend(free.map(|loan| State { readers: state.readers | 1 << loan, ..state }));
        if state.readers == 0 {
            all.extend(LOANS.map(|loan| State { writer: Some(loan), ..state }));
            all.push(State { moved: true, ..state });
            all.push(State { suspended: true, ..state });
        }
    }
    let held = LOANS.into_iter().filter(|loan| state.readers & (1 << loan) != 0);
    all.extend(held.map(|loan| State { readers: state.readers & !(1 << loan), ..state }));
    if state.writer.is_some() {
        all.push(State { writer: None, ..state });
    }
    if state.moved {
        all.push(State { moved: false, ..state });
    }
    if state.suspended {
        all.push(State { suspended: false, ..state });
    }
    all
}

/// How many states there are, or the first unsafe one.
fn explore(next: impl Fn(State) -> Vec<State>) -> Result<usize, State> {
    let first = State { moved: false, readers: 0, writer: None, suspended: false };
    let (mut seen, mut queue) = (BTreeSet::from([first]), VecDeque::from([first]));
    while let Some(state) = queue.pop_front() {
        if !state.safe() {
            return Err(state);
        }
        queue.extend(next(state).into_iter().filter(|state| seen.insert(*state)));
    }
    Ok(seen.len())
}

pub fn check() -> Result<(), String> {
    // Owned, moved, suspended, three sets of shared loans and two exclusive loans.
    let states = explore(next).map_err(|state| format!("unsafe: {state:?}"))?;
    require(states == 8, format!("the model has {states} states, not 8"))?;
    // A suspend that ignores shared loans must be noticed.
    let careless = explore(|state| {
        let mut all = next(state);
        if !state.moved && !state.suspended && state.readers != 0 {
            all.push(State { suspended: true, ..state });
        }
        all
    });
    require(careless.is_err(), "a suspend with live loans was not noticed")
}
