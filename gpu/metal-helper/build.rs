use std::{env, fs, path::PathBuf};
mod fixture;
fn main() {
    println!("cargo:rerun-if-changed=build.rs");
    println!("cargo:rerun-if-changed=fixture.rs");
    println!("cargo:rerun-if-changed=test_sample.ll");
    println!(
        "cargo:rerun-if-changed=../../build/m2v-src/crates/metal2vulkan-devtools/src/metallib.rs"
    );
    println!("cargo:rerun-if-changed=../../build/m2v-src/crates/metal2vulkan-validation/fixtures/public/examples/runtime_examples.ll");
    let fixture = fixture::metallib().expect("assemble public AIR test fixture");
    fs::write(
        PathBuf::from(env::var_os("OUT_DIR").unwrap()).join("colored.metallib"),
        &fixture,
    )
    .unwrap();
    let dir = PathBuf::from("../../build").join(format!(
        "metal-helper-fixture-{}",
        env::var("TARGET").unwrap()
    ));
    fs::create_dir_all(&dir).unwrap();
    fs::write(dir.join("colored.metallib"), fixture).unwrap();
    println!("cargo:rerun-if-env-changed=MSLC_LIB_DIR");
    let lib = env::var("MSLC_LIB_DIR").expect("use gpu/metal-helper/build.sh");
    if env::var_os("CARGO_FEATURE_YATTEE_SCROLL").is_some() {
        println!("cargo:rerun-if-changed={lib}/libscroll_revision.a");
    }
    println!("cargo:rerun-if-changed={lib}/libmslc.a");
    println!("cargo:rustc-link-search=native={lib}");
    println!("cargo:rustc-link-lib=static=mslc");
    if env::var("CARGO_CFG_TARGET_OS").unwrap() == "android" {
        println!("cargo:rustc-link-arg=-Wl,-z,max-page-size=16384");
        // Do not put the NDK's unversioned archive directory on -L: it
        // would shadow API 29's shared libdl/libc with static stub archives.
        let dir = env::var("NDK_CXX_DIR").unwrap();
        println!("cargo:rustc-link-arg={dir}/libc++_static.a");
        println!("cargo:rustc-link-arg={dir}/libc++abi.a");
    } else {
        println!("cargo:rustc-link-lib=stdc++");
    }
}
