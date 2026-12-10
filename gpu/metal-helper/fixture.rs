//! Package the upstream public AIR example into a test metallib, on the build host only.
use std::{
    io::Write,
    process::{Command, Stdio},
};
#[allow(dead_code)]
#[path = "../../build/m2v-src/crates/metal2vulkan-devtools/src/metallib.rs"]
mod writer;

pub fn metallib() -> Result<Vec<u8>, Box<dyn std::error::Error>> {
    let example = include_str!("../../build/m2v-src/crates/metal2vulkan-validation/fixtures/public/examples/runtime_examples.ll");
    let mut entries = vec![];
    for (name, stage, type_code, ir) in [
        ("colored_vertex", "vertex", 0, example),
        ("colored_fragment", "fragment", 1, example),
        ("scale_and_offset", "kernel", 2, example),
        ("sample_quad", "fragment", 1, include_str!("test_sample.ll")),
    ] {
        let decl = format!(" = !{{ptr @{name},");
        let node = ir
            .lines()
            .find_map(|l| l.split_once(&decl).map(|(id, _)| id))
            .ok_or("missing AIR entry")?;
        let mut text = String::new();
        for line in ir.lines().filter(|l| {
            !["!air.kernel =", "!air.vertex =", "!air.fragment ="]
                .iter()
                .any(|s| l.starts_with(s))
        }) {
            text.push_str(line);
            text.push('\n');
        }
        text.push_str(&format!("!air.{stage} = !{{{node}}}\n"));
        let mut cmd = Command::new("llvm-as")
            .args(["-o", "-"])
            .stdin(Stdio::piped())
            .stdout(Stdio::piped())
            .spawn()?;
        cmd.stdin.take().unwrap().write_all(text.as_bytes())?;
        let result = cmd.wait_with_output()?;
        if !result.status.success() {
            return Err("llvm-as rejected the AIR example".into());
        }
        entries.push(writer::MtlbFunction {
            name,
            type_code,
            bitcode: writer::wrap(&result.stdout),
            constants: vec![],
            public: vec![],
            tags: vec![],
        });
    }
    Ok(writer::metallib(&entries))
}
