// SPDX-License-Identifier: MIT
use std::{env, fs, path::PathBuf, process::Command};

fn main() {
    println!("cargo:rerun-if-env-changed=ANDROID_NDK_HOME");
    let ndk = env::var_os("ANDROID_NDK_HOME")
        .map(PathBuf::from)
        .unwrap_or_else(|| {
            PathBuf::from(env::var_os("HOME").unwrap()).join("Android/ndk/28.2.13676358")
        });
    let tools = ndk.join("shader-tools/linux-x86_64");
    let out = PathBuf::from(env::var_os("OUT_DIR").unwrap());
    let mut dirs = vec!["shaders"];
    if env::var_os("CARGO_FEATURE_PROBE").is_some() {
        dirs.push("probe/shaders");
    }
    for dir in dirs {
        println!("cargo:rerun-if-changed={dir}");
        for entry in fs::read_dir(dir).unwrap() {
            let path = entry.unwrap().path();
            if !matches!(
                path.extension().and_then(|s| s.to_str()),
                Some("comp" | "vert" | "frag")
            ) {
                continue;
            }
            let binary = out.join(format!(
                "{}.spv",
                path.file_name().unwrap().to_str().unwrap()
            ));
            let status = Command::new(tools.join("glslc"))
                .args(["--target-env=vulkan1.0", "-O", "-Werror", "-Ishaders"])
                .arg(&path)
                .arg("-o")
                .arg(&binary)
                .status()
                .expect("NDK glslc");
            assert!(status.success(), "compiling {}", path.display());
            assert!(Command::new(tools.join("spirv-val"))
                .args(["--target-env", "vulkan1.0"])
                .arg(&binary)
                .status()
                .expect("NDK spirv-val")
                .success());
        }
    }
    if env::var("CARGO_CFG_TARGET_OS").as_deref() == Ok("android")
        && env::var_os("CARGO_FEATURE_PROBE").is_some()
    {
        println!("cargo:rustc-link-arg-bin=backdrop-probe=-Wl,-z,max-page-size=16384");
    }
}
