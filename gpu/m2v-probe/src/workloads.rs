use crate::Result;
use metal2vulkan_runtime as rt;

fn stage(library: &rt::Library, name: &str) -> Result<rt::StageSource> {
    Ok(rt::StageSource::Function(rt::FunctionDescriptor::new(
        library.function(name)?,
    )))
}

fn submit(command: &rt::CommandBuffer, device: &rt::Device) -> Result<()> {
    command.commit()?;
    command.wait_until_completed()?;
    if let Some(error) = command.error() {
        return Err(format!("GPU command: {error:?}").into());
    }
    if device
        .extensions()
        .iter()
        .any(|name| name.as_c_str() == ash::ext::calibrated_timestamps::NAME)
    {
        println!("command clock: calibrated GPU timestamps");
    } else {
        let start = command.gpu_start_time();
        let end = command.gpu_end_time();
        if start == 0 || start != command.kernel_end_time() || end < start || end > rt::host_time()
        {
            return Err(
                format!("invalid host timestamps: scheduled={start}, retired={end}").into(),
            );
        }
        println!("CLOCK_MONOTONIC host observations (ns): scheduled={start} retired={end}");
    }
    Ok(())
}

pub(super) fn compute(device: &rt::Device, library: &rt::Library) -> Result<()> {
    const COUNT: usize = 1000;
    const BYTES: u64 = (COUNT * size_of::<f32>()) as u64;
    let desc = rt::ComputePipelineDescriptor::new(stage(library, "scale_and_offset")?);
    let pipeline = device.new_compute_pipeline_state(&desc, |_| Ok(vec![]))?;
    pipeline.finish_pipeline()?;
    let block = device.take_block(rt::MemoryClass::Shared, 8192)?;
    let input = device.new_buffer(block.id, 0, BYTES, None)?;
    let output = device.new_buffer(block.id, 4096, BYTES, None)?;
    let a = input.contents().ok_or("input not mapped")?.cast::<f32>();
    let b = output.contents().ok_or("output not mapped")?.cast::<f32>();
    for i in 0..COUNT {
        // Disjoint, aligned ranges of the live Shared block; no submission yet.
        unsafe {
            a.as_ptr().add(i).write(i as f32 + 1.0);
            b.as_ptr().add(i).write(f32::NAN);
        }
    }
    let queue = device.new_command_queue(1)?;
    let command = queue.command_buffer()?;
    let mut enc = command.compute_command_encoder(rt::DispatchType::Serial)?;
    enc.set_compute_pipeline_state(&pipeline)?;
    enc.set_buffer(Some(&input), 0, 0)?;
    enc.set_buffer(Some(&output), 0, 1)?;
    enc.set_bytes(&2.0f32.to_le_bytes(), 2)?;
    enc.dispatch_threads([COUNT as u32, 1, 1], [32, 1, 1])?;
    enc.end_encoding();
    submit(&command, device)?;
    for i in 0..COUNT {
        // All GPU writes have completed; the mapped buffer is still alive.
        let value = unsafe { b.as_ptr().add(i).read() };
        let expected = (3 * i + 2) as f32;
        if value != expected {
            return Err(format!("output[{i}]={value}, expected {expected}").into());
        }
    }
    println!("compute PASS: 1000/1000 float outputs (3*i+2)");
    Ok(())
}

pub(super) fn render(device: &rt::Device, library: &rt::Library) -> Result<()> {
    const SIDE: usize = 64;
    let format = rt::PixelFormat::RGBA8Unorm;
    let mut desc = rt::RenderPipelineDescriptor::new(stage(library, "colored_vertex")?);
    desc.fragment = Some(stage(library, "colored_fragment")?);
    desc.color_attachments[0] = Some(rt::ColorAttachmentDescriptor::new(format));
    let pipeline = device.new_render_pipeline_state(&desc, |_| Ok(vec![]))?;
    pipeline.finish_pipeline()?;
    let mut texture =
        rt::TextureDescriptor::new(rt::TextureType::Type2D, format, SIDE as u32, SIDE as u32);
    texture.usage = rt::TextureUsage::RENDER_TARGET;
    texture.storage_mode = rt::StorageMode::Shared;
    let target = device.new_texture_for_views(&texture)?;
    let mut pass = rt::RenderPassDescriptor::default();
    let color = &mut pass.color_attachments[0];
    color.texture = Some(target.clone());
    color.load_action = rt::LoadAction::Clear;
    color.store_action = rt::StoreAction::Store;
    color.clear_color = rt::ClearColor::new(0.0, 0.0, 0.0, 1.0);
    let queue = device.new_command_queue(1)?;
    let command = queue.command_buffer()?;
    let mut enc = command.render_command_encoder(&pass)?;
    enc.set_render_pipeline_state(&pipeline)?;
    // Clip-space triangle covers all and only the upper half, without a diagonal
    // crossing a pixel centre. The opaque black lower half is the pass clear.
    let positions = [-1.0f32, 0.0, 3.0, 0.0, -1.0, 4.0].map(f32::to_le_bytes);
    let colors = [[0.0f32, 1.0, 0.0, 1.0]; 3].concat();
    enc.set_vertex_bytes(&positions.concat(), 0)?;
    enc.set_vertex_bytes(
        &colors
            .into_iter()
            .flat_map(f32::to_le_bytes)
            .collect::<Vec<_>>(),
        1,
    )?;
    enc.draw_primitives(rt::PrimitiveType::Triangle, 0, 3, 1, 0)?;
    enc.end_encoding();
    submit(&command, device)?;
    let mut pixels = [0xab; SIDE * SIDE * 4];
    let region = rt::Region {
        origin: [0; 3],
        size: [SIDE as u32, SIDE as u32, 1],
    };
    target.get_bytes(
        &mut pixels,
        (SIDE * 4) as u64,
        (SIDE * SIDE * 4) as u64,
        region,
        0,
        0,
    )?;
    for (i, rgba) in pixels.chunks_exact(4).enumerate() {
        let (x, y) = (i % SIDE, i / SIDE);
        let expected = if y < SIDE / 2 {
            [0, 255, 0, 255]
        } else {
            [0, 0, 0, 255]
        };
        if rgba != expected {
            return Err(format!("pixel ({x},{y})={rgba:?}, expected {expected:?}").into());
        }
    }
    println!("render PASS: 4096/4096 RGBA8 pixels (2048 drawn green, 2048 cleared black)");
    Ok(())
}
