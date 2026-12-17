//! Actual LLVM source compilation + native runtime mailbox execution.
//! All 20 order-preserving sender interleavings of two three-message streams.
//! Cross-actor ordering is intentionally unconstrained; each mailbox is FIFO.
use std::{fs, process::Command, time::{SystemTime, UNIX_EPOCH}};

#[cfg(target_os = "linux")]
#[test]
fn native_actor_mailboxes_drain_in_order_exactly_once() {
    let root = std::env::temp_dir().join(format!("atto-fifo-{}-{}",
        std::process::id(), SystemTime::now().duration_since(UNIX_EPOCH).unwrap().as_nanos()));
    fs::create_dir(&root).unwrap();
    struct Cleanup(std::path::PathBuf);
    impl Drop for Cleanup { fn drop(&mut self) { let _ = fs::remove_dir_all(&self.0); } }
    let _cleanup = Cleanup(root.clone());
    let mut schedules = 0;
    let mut guests = 0;
    for mask in 0u32..64 {
        if mask.count_ones() != 3 { continue; }
        let mut source = String::from(
            "define actor Echo as\n receive(ActorMail<int> message): void { stdio.println(message.value); return; }\nend\npub fnc main(): int { val left = spawn Echo(); val right = spawn Echo();\n");
        let (mut left, mut right) = (0, 0);
        for i in 0..6 {
            if mask & (1 << i) != 0 {
                left += 1;
                source.push_str(&format!("left.send({});\n", 100 + left));
            } else {
                right += 1;
                source.push_str(&format!("right.send({});\n", 200 + right));
            }
        }
        source.push_str("return 42; }\n");
        let file = root.join(format!("fifo-{mask}.atto"));
        let executable = root.join(format!("fifo-{mask}"));
        fs::write(&file, source).unwrap();
        let compiler = env!("CARGO_BIN_EXE_atto-llvm");
        let checked = Command::new(compiler).args(["--permission-check=runtime", "--check"])
            .arg(&file).output().unwrap();
        assert_eq!(checked.status.code(), Some(0), "{checked:?}");
        assert!(!executable.exists());
        let compiled = Command::new(compiler).arg(&file).arg("-o").arg(&executable).output().unwrap();
        assert_eq!(compiled.status.code(), Some(0), "{compiled:?}");
        for _ in 0..3 {
            let guest = Command::new("timeout").arg("15s").arg(&executable).output().unwrap();
            assert_eq!(guest.status.code(), Some(42), "{guest:?}");
            assert!(guest.stderr.is_empty(), "{guest:?}");
            let text = String::from_utf8(guest.stdout).unwrap();
            let values: Vec<i32> = text.lines().map(|s| s.parse().unwrap()).collect();
            assert_eq!(values.len(), 6, "{values:?}");
            let a: Vec<_> = values.iter().copied().filter(|v| *v < 200).collect();
            let b: Vec<_> = values.iter().copied().filter(|v| *v >= 200).collect();
            assert_eq!(a, [101, 102, 103]);
            assert_eq!(b, [201, 202, 203]);
            guests += 1;
        }
        schedules += 1;
    }
    assert_eq!(schedules, 20);
    assert_eq!(guests, 60);
    eprintln!("NATIVE_ACTOR_FIFO_PASS schedules={schedules} guests={guests}");
}
