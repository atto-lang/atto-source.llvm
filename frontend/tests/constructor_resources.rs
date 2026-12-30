use atto_compiler::constructor_delegation_rank::certify;
use atto_compiler::constructor_resources::{construct, Failure};
use std::{cell::RefCell, fs::File};

struct Handle<'a>(usize, File, &'a RefCell<Vec<String>>);
impl Drop for Handle<'_> {
    fn drop(&mut self) {
        self.2.borrow_mut().push(format!("D{}", self.0));
    }
}

#[test]
fn staged_failure_trace() {
    let edges = [None, Some(0), None, Some(1)];
    let ranks = certify(&edges).unwrap();
    let slots: &[&[usize]] = &[&[3, 1], &[], &[], &[2, 0]];
    let events = RefCell::new(Vec::new());
    for stop in 0..=7 {
        let event = |s: String| {
            let mut log = events.borrow_mut();
            let index = log.len();
            log.push(s);
            if index == stop {
                Err(index)
            } else {
                Ok(())
            }
        };
        let result = construct(
            &edges,
            &ranks,
            3,
            4,
            slots,
            |frame, slot| {
                event(format!("A{frame}.{slot}"))?;
                Ok(Handle(
                    slot,
                    File::open(std::env::current_exe().unwrap()).unwrap(),
                    &events,
                ))
            },
            |frame| event(format!("C{frame}")),
        );
        if stop == 7 {
            let owner = result.unwrap();
            for i in 0..4 {
                assert!(owner.get(i).unwrap().1.metadata().is_ok());
            }
            assert!(owner.get(4).is_none());
            events.borrow_mut().push("P".into());
            drop(owner);
        } else {
            assert!(matches!(result,Err(Failure::Stage(n)) if n==stop));
        }
        let trace = events.take();
        let dropped: Vec<_> = trace
            .iter()
            .filter(|x| x.starts_with('D'))
            .cloned()
            .collect();
        let expected: Vec<_> = trace[..stop]
            .iter()
            .rev()
            .filter(|x| x.starts_with('A'))
            .map(|x| format!("D{}", x.split('.').nth(1).unwrap()))
            .collect();
        assert_eq!(dropped, expected);
        println!("TRACE {stop} {}", trace.join(","));
    }
}

#[test]
fn invalid_plans_have_no_effects() {
    let deny = |edges: &[Option<usize>], ranks: &[u8], entry, width, layout: &[&[usize]]| {
        assert!(construct::<(), ()>(
            edges,
            ranks,
            entry,
            width,
            layout,
            |_, _| panic!(),
            |_| panic!()
        )
        .is_err());
    };
    deny(&[None, Some(1)], &[0, 1], 0, 0, &[&[], &[]]);
    deny(&[Some(1), None], &[0, 0], 0, 0, &[&[], &[]]);
    deny(&[None], &[0], 1, 0, &[&[]]);
    deny(&[None], &[0], 0, 65, &[&[]]);
    deny(&[None], &[0], 0, 2, &[&[0]]);
    deny(&[None], &[0], 0, 1, &[&[1]]);
    deny(&[Some(1), None], &[1, 0], 0, 2, &[&[0], &[0]]);
}

#[test]
fn maximum_chain_unwinds_and_retries() {
    let edges: Vec<_> = (0..64usize).map(|i| i.checked_sub(1)).collect();
    let ranks = certify(&edges).unwrap();
    let fields: Vec<_> = (0..64).map(|i| [i]).collect();
    let slots: Vec<_> = fields.iter().map(|v| v.as_slice()).collect();
    let events = RefCell::new(Vec::new());
    for fail in [true, false] {
        let result = construct(
            &edges,
            &ranks,
            63,
            64,
            &slots,
            |frame, slot| {
                assert_eq!(frame, slot);
                Ok(Handle(
                    slot,
                    File::open(std::env::current_exe().unwrap()).unwrap(),
                    &events,
                ))
            },
            |frame| if fail && frame == 0 { Err(()) } else { Ok(()) },
        );
        assert_eq!(result.is_err(), fail);
        drop(result);
        assert_eq!(
            events.take(),
            (0..64).map(|x| format!("D{x}")).collect::<Vec<_>>()
        );
    }
}

#[test]
#[cfg(panic = "unwind")]
fn host_unwind_releases_prior_inputs() {
    let events = RefCell::new(Vec::new());
    let result = std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| {
        let _owner = construct(
            &[Some(1), None],
            &[1, 0],
            0,
            2,
            &[&[1], &[0]],
            |_, slot| {
                Ok::<_, ()>(Handle(
                    slot,
                    File::open(std::env::current_exe().unwrap()).unwrap(),
                    &events,
                ))
            },
            |frame| {
                if frame == 1 {
                    panic!("injected terminal failure");
                }
                Ok(())
            },
        );
    }));
    assert!(result.is_err());
    assert_eq!(events.take(), ["D0", "D1"]);
}
