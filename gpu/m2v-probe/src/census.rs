use std::{fs, path::Path};

use metal2vulkan::{
    device::{Device, DeviceDescription, DevicePolicy},
    library::FunctionStage,
    pipeline::LoweringInputs,
    Budget,
};
use metal2vulkan_runtime as rt;

use crate::Result;

pub(super) fn run(path: &Path) -> Result<()> {
    let library = rt::Library::from_metallib(&fs::read(path)?)?;
    let profile = include_str!(
        "../../../build/m2v-src/crates/metal2vulkan-validation/profiles/runtime-floor.json"
    );
    let device = Device::from_queries(
        DeviceDescription::from_khronos_json(profile, None)?,
        DevicePolicy::default(),
    )?;
    println!(
        "metallib: {} ({} functions; offline runtime-floor profile, default descriptors)",
        path.display(),
        library.len()
    );
    let (mut kernels, mut compute_ok, mut graphics, mut graphics_ok) = (0, 0, 0, 0);
    let (mut vertices, mut fragments) = (Vec::new(), Vec::new());
    for (index, info) in (0..).zip(library.functions()) {
        let function = rt::FunctionDescriptor::new(library.function_at(index)?);
        let budget = Budget::standard();
        let result = match info.stage {
            FunctionStage::Kernel => {
                kernels += 1;
                let desc = rt::ComputePipelineDescriptor::new(rt::StageSource::Function(function));
                device
                    .compile_compute_pipeline(&desc, &budget)
                    .map(|_| compute_ok += 1)
            }
            FunctionStage::Vertex | FunctionStage::Fragment => {
                if info.stage == FunctionStage::Vertex {
                    vertices.push(index);
                } else {
                    fragments.push(index);
                }
                graphics += 1;
                device
                    .compile_function(&function, &LoweringInputs::new(), &budget)
                    .map(|_| graphics_ok += 1)
            }
            _ => {
                println!("  {:?} {}: counted, not compiled", info.stage, info.name);
                continue;
            }
        };
        match result {
            Ok(()) => println!("  {:?} {}: compiled", info.stage, info.name),
            Err(e) => println!("  {:?} {}: refused: {e}", info.stage, info.name),
        }
    }
    println!("  compiled compute pipelines: {compute_ok}/{kernels}; standalone vertex/fragment stages: {graphics_ok}/{graphics}");
    if let ([v], [f]) = (&vertices[..], &fragments[..]) {
        let stage = |index| {
            library
                .function_at(index)
                .map(|f| rt::StageSource::Function(rt::FunctionDescriptor::new(f)))
        };
        let mut desc = rt::RenderPipelineDescriptor::new(stage(*v)?);
        desc.fragment = Some(stage(*f)?);
        desc.color_attachments[0] = Some(rt::ColorAttachmentDescriptor::new(
            rt::PixelFormat::RGBA8Unorm,
        ));
        match device.compile_render_pipeline(&desc, &Budget::standard()) {
            Ok(_) => println!("  candidate RGBA8 render pipeline: compiled 1/1"),
            Err(e) => println!("  candidate RGBA8 render pipeline: compiled 0/1: {e}"),
        }
    }
    Ok(())
}
