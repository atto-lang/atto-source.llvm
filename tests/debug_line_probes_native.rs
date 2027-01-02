//! Lines armed in a compiled program, by a small C agent in the same process.
//! The full agent is atto-debug-native in atto-debugger.rs.

use std::path::PathBuf;
use std::process::Command;

const SHOP: &str = "\
fnc shipping(int subtotal, bool member): int {
    if subtotal > 5000 then
        return 0;
    fi
    let fee = 500;
    if member then
        set fee <- 250;
    fi
    return fee;
}
pub fnc main(): int {
    let total = 0;
    for (let i = 0; i < 4; set i <- i + 1) {
        set total <- total + shipping(4990 + i * 5, i == 1);
    }
    return total;
}
";

/// Arms the sites on one line, and prints the values and the calling functions.
const AGENT: &str = r#"
#include "debug_probes_v1.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
static const AttoDbgImageV1 *image;
void __atto_dbg_start_v1(const AttoDbgImageV1 *given) {
    image = given;
    const char *line = getenv("ARM_LINE");
    if (!line) return;
    char key[32]; snprintf(key, sizeof key, "\"line\":%s,", line);
    const char *at = (const char *)given->manifest;
    for (uint32_t site = 0; site < given->site_count; site++) {
        at = strstr(at, "{\"ordinal\":");
        const char *next = strstr(at + 1, "{\"ordinal\":");
        const char *hit = strstr(at, key);
        if (hit && (!next || hit < next)) __atomic_store_n(&given->armed[site], 1, __ATOMIC_RELAXED);
        at++;
    }
}
void __atto_dbg_fire_v1(uint32_t site, const int64_t *values, uint32_t count, const AttoDbgFrameV1 *frame) {
    printf("hit");
    for (uint32_t i = 0; i < count; i++) printf(" %lld", (long long)values[i]);
    int depth = 0;
    for (const AttoDbgFrameV1 *f = frame; f; f = f->previous) depth++;
    printf(" depth %d current %d\n", depth, frame->current_site == site);
}
"#;

struct Program(PathBuf);
impl Drop for Program { fn drop(&mut self) { let _ = std::fs::remove_dir_all(&self.0); } }

fn compiler(args: &[&str]) -> std::process::Output { Command::new(env!("CARGO_BIN_EXE_atto-llvm")).args(args).output().unwrap() }

fn build(name: &str, with_agent: bool) -> Program {
    let dir = std::env::temp_dir().join(format!("atto-line-probes-{name}-{}", std::process::id()));
    std::fs::create_dir_all(&dir).unwrap();
    let path = |f: &str| dir.join(f).to_str().unwrap().to_string();
    std::fs::write(path("shop.atto"), SHOP).unwrap();
    std::fs::write(path("agent.c"), AGENT).unwrap();
    let out = compiler(&[&path("shop.atto"), "-o", &path("shop.ll"), "--emit-llvm", "--emit-debug-probes"]);
    assert!(out.status.success(), "{}", String::from_utf8_lossy(&out.stderr));
    let runtime = concat!(env!("CARGO_MANIFEST_DIR"), "/runtime");
    let mut clang = Command::new("clang");
    clang.args(["-O2", "-Wno-override-module", "-I", runtime, &path("shop.ll"), &format!("{runtime}/debug_probes_v1.c"), "-o", &path("shop")]);
    if with_agent { clang.args(["-DATTO_DBG_EXTERNAL_AGENT", &path("agent.c")]); }
    let out = clang.output().expect("clang");
    assert!(out.status.success(), "{}", String::from_utf8_lossy(&out.stderr));
    Program(dir)
}

fn run(p: &Program, line: Option<u32>) -> Vec<String> {
    let mut c = Command::new(p.0.join("shop"));
    if let Some(n) = line { c.env("ARM_LINE", n.to_string()); }
    let out = c.output().unwrap();
    // Three fees: 500, 250 and 500. The fourth subtotal is 5005 and ships free.
    // That is 1250, and an exit code keeps the low 8 bits.
    assert_eq!(out.status.code(), Some(1250 & 255), "probes never change the result");
    String::from_utf8(out.stdout).unwrap().lines().map(String::from).collect()
}

#[test]
fn armed_lines_report_their_variables() {
    let p = build("agent", true);
    assert!(run(&p, None).is_empty(), "nothing fires while nothing is armed");
    assert_eq!(run(&p, Some(7)), ["hit 4995 1 500 depth 2 current 1"], "subtotal, member, fee");
    assert_eq!(run(&p, Some(3)), ["hit 5005 0 depth 2 current 1"]);
    let after = run(&p, Some(9));
    assert_eq!(after, ["hit 4990 0 500 depth 2 current 1", "hit 4995 1 250 depth 2 current 1", "hit 5000 0 500 depth 2 current 1"]);
    assert_eq!(run(&p, Some(14)).len(), 4, "once for each round of the loop");
    assert!(run(&p, Some(14))[0].contains("depth 1"), "the frame list shrinks when a call returns");
}

#[test]
fn a_probed_program_runs_without_an_agent() { assert!(run(&build("plain", false), Some(7)).is_empty()); }

#[test]
fn the_agent_library_needs_probes_and_an_executable() {
    for extra in [&["--debug-agent=x.a"][..], &["--debug-agent=x.a", "--emit-debug-probes", "--emit-llvm"]] {
        let mut args = vec!["missing.atto", "-o", "out"];
        args.extend(extra);
        let out = compiler(&args);
        assert!(!out.status.success() && String::from_utf8_lossy(&out.stderr).contains("E_ARGS"), "{extra:?}: {}", String::from_utf8_lossy(&out.stderr));
    }
}

#[test]
fn a_rewritten_program_gets_no_probes() {
    let out = std::env::temp_dir().join(format!("atto-select-probes-{}.ll", std::process::id()));
    let source = concat!(env!("CARGO_MANIFEST_DIR"), "/examples/missing.atto");
    let result = compiler(&[source, "-o", out.to_str().unwrap(), "--emit-llvm", "--emit-debug-probes", "--select-arms-v1"]);
    assert!(!result.status.success() && !out.exists());
    let message = String::from_utf8_lossy(&result.stderr).into_owned();
    assert!(message.contains("E_ARGS: --emit-debug-probes cannot be combined with --select-arms-v1"), "{message}");
}
