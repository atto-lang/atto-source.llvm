//! Host-side ownership for staged constructor inputs. One journal spans the
//! complete delegation path. No receiver is passed to a stage. Use explicit
//! errors for guest failures, including in panic=abort builds.
use crate::constructor_delegation_rank::{checked_path, RankError, MAX_CONSTRUCTORS};

#[derive(Debug, PartialEq, Eq)]
pub enum Failure<E> {
    Graph(RankError),
    Layout,
    Stage(E),
}

/// Values transfer to the caller only after the terminal succeeds. As with
/// other Rust owners, destructors must not panic.
pub struct Resources<T> {
    slots: [Option<T>; MAX_CONSTRUCTORS],
    order: [usize; MAX_CONSTRUCTORS],
    count: usize,
}

impl<T> Resources<T> {
    pub fn get(&self, slot: usize) -> Option<&T> {
        self.slots.get(slot)?.as_ref()
    }
}

impl<T> Drop for Resources<T> {
    fn drop(&mut self) {
        for &slot in self.order[..self.count].iter().rev() {
            drop(self.slots[slot].take());
        }
    }
}

/// Each frame reserves zero or more resource slots in lexical order.
/// Require complete, unique coverage of the selected object's layout before
/// running any effect. Unselected overloads do not contribute resources.
pub fn construct<T, E>(
    edges: &[Option<usize>],
    ranks: &[u8],
    entry: usize,
    width: usize,
    slots: &[&[usize]],
    mut acquire: impl FnMut(usize, usize) -> Result<T, E>,
    mut complete: impl FnMut(usize) -> Result<(), E>,
) -> Result<Resources<T>, Failure<E>> {
    let path = checked_path(edges, ranks, entry).map_err(Failure::Graph)?;
    if width > MAX_CONSTRUCTORS || slots.len() != edges.len() {
        return Err(Failure::Layout);
    }
    let mut seen = [false; MAX_CONSTRUCTORS];
    for frame in path {
        for &slot in slots[frame] {
            if slot >= width || seen[slot] {
                return Err(Failure::Layout);
            }
            seen[slot] = true;
        }
    }
    if seen[..width].contains(&false) {
        return Err(Failure::Layout);
    }
    let mut owner = Resources {
        slots: std::array::from_fn(|_| None),
        order: [0; MAX_CONSTRUCTORS],
        count: 0,
    };
    for frame in checked_path(edges, ranks, entry).map_err(Failure::Graph)? {
        for &slot in slots[frame] {
            let value = acquire(frame, slot).map_err(Failure::Stage)?;
            owner.slots[slot] = Some(value);
            owner.order[owner.count] = slot;
            owner.count += 1;
        }
        complete(frame).map_err(Failure::Stage)?;
    }
    Ok(owner)
}
