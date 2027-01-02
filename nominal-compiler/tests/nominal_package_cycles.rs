//! Packages that depend on each other compile with one warning on stderr
//! (atto-spec package-dependencies-v1). A package that depends on itself stays
//! an error.
#[path = "support/nominal_guest.rs"]
mod nominal_guest;
use nominal_guest::run_object;
use std::path::Path;
use std::process::Command;

/// What `main` returned and what the compiler wrote to stderr.
fn run(name: &str, files: &[(&str, String)]) -> (Option<i64>, String) {
    let root = Path::new(env!("CARGO_TARGET_TMPDIR")).join(format!("cycles-{name}"));
    if root.exists() {
        std::fs::remove_dir_all(&root).unwrap();
    }
    for (file, text) in files {
        let file = root.join(file);
        std::fs::create_dir_all(file.parent().unwrap()).unwrap();
        std::fs::write(file, text).unwrap();
    }
    let ir = root.join("main.ll");
    let built = Command::new(env!("CARGO_BIN_EXE_atto-llvm"))
        .arg("--emit-nominal-llvm-v1")
        .args([&root.join("app/main.atto"), Path::new("-o"), &ir])
        .output()
        .unwrap();
    let value = built
        .status
        .success()
        .then(|| run_object(std::fs::read(&ir).unwrap()).expect("checked guest failure"));
    (value, String::from_utf8(built.stderr).unwrap())
}

fn package(name: &str, needs: &str, namespaces: &str) -> String {
    format!(
        "[package]\nname = \"@acme.demo.{name}\"\nversion = \"1.0.0\"\n\
         [dependencies]\n\"@acme.demo.{needs}\" = {{ path = \"../{needs}\" }}\n\
         [namespaces]\n{namespaces}\n"
    )
}

#[test]
fn packages_that_depend_on_each_other_run_with_one_warning() {
    let base = |value: i64| format!("namespace base;\npub fnc base(): int {{ return {value}; }}\n");
    let files = [
        (
            "app/.atto.pkg.toml",
            package("app", "lib", "base = \"util/base.atto\""),
        ),
        (
            "lib/.atto.pkg.toml",
            package("lib", "app", "\"api.v1\" = \"api.atto\""),
        ),
        (
            "app/main.atto",
            "import api.v1 from pkg \"@acme.demo.lib\";\n\
             pub fnc main(): int { return api.v1.answer(); }\n"
                .into(),
        ),
        // The library has a file of the same name, which is not the one it imports.
        ("app/util/base.atto", base(41)),
        ("lib/util/base.atto", base(1)),
        ("lib/api.atto", "namespace api.v1;\n".into()),
        (
            "lib/more.atto",
            "namespace api.v1;\nimport base as app from pkg \"@acme.demo.app\";\n\
             pub fnc answer(): int { return app.base() + 1; }\n"
                .into(),
        ),
    ];
    let (value, stderr) = run("two", &files);
    assert_eq!(value, Some(42), "{stderr}");
    assert_eq!(
        stderr,
        "warning: W_PACKAGE_CYCLE: @acme.demo.app -> @acme.demo.lib -> @acme.demo.app; \
         packages that depend on each other cannot be published\n"
    );
}

#[test]
fn a_package_that_depends_on_itself_is_refused() {
    let files = [
        (
            "app/.atto.pkg.toml",
            package("app", "app", "base = \"base.atto\""),
        ),
        (
            "app/base.atto",
            "namespace base;\npub fnc base(): int { return 1; }\n".into(),
        ),
        (
            "app/main.atto",
            "import base from pkg \"@acme.demo.app\";\n\
             pub fnc main(): int { return base.base(); }\n"
                .into(),
        ),
    ];
    let (value, stderr) = run("self", &files);
    assert_eq!(value, None);
    assert!(stderr.contains("E_PACKAGE_CYCLE"), "{stderr}");
}
