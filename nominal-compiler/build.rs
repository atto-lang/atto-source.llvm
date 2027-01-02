fn main() {
    println!("cargo:rustc-check-cfg=cfg(atto_nominal_graph)");
    println!("cargo:rustc-cfg=atto_nominal_graph");
    let manifest = std::path::Path::new(env!("CARGO_MANIFEST_DIR"));
    let root = manifest.parent().expect("nominal compiler has a repository parent");
    println!("cargo:rustc-env=ATTO_LLVM_REPO_ROOT={}", root.display());
}
