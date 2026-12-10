use std::{env, path::PathBuf, process::Command};

fn main() {
    let source = "../../build/m2v-src/crates/metal2vulkan-validation/fixtures/public/examples/runtime_examples.ll";
    let output = PathBuf::from(env::var_os("OUT_DIR").unwrap()).join("examples.air");
    println!("cargo:rerun-if-changed={source}");
    let status = Command::new("llvm-as")
        .args([source, "-o"])
        .arg(output)
        .status()
        .expect("run host llvm-as (LLVM 21 or newer)");
    assert!(
        status.success(),
        "llvm-as rejected the upstream AIR fixture"
    );
}
