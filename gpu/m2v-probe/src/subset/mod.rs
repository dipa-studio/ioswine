//! Fixed workload executor for the embedded AIR only. No runtime Device is
//! created; the strict Metal runtime's independent floor still means the same thing.
mod bind;
mod objects;

use crate::Result;
use ash::vk;
use bind::{Bindings, Shader};
use metal2vulkan::{
    device::{ApiVersion, Device, DeviceDescription, DevicePolicy, EnableSet, SpirvCapability},
    pipeline as m, Budget,
};
use metal2vulkan_runtime as rt;
use objects::{Buffer, Objects};

const COUNT: u32 = 1000;
const LOCAL: u32 = 8; // 125 complete groups; no padded invocation reads beyond a buffer.
const SIDE: u32 = 64;
const FORMAT: vk::Format = vk::Format::R8G8B8A8_UNORM;

fn extent() -> vk::Extent3D {
    vk::Extent3D {
        width: SIDE,
        height: SIDE,
        depth: 1,
    }
}
fn area() -> vk::Rect2D {
    vk::Rect2D::default().extent(vk::Extent2D {
        height: SIDE,
        width: SIDE,
    })
}
fn image_usage() -> vk::ImageUsageFlags {
    vk::ImageUsageFlags::COLOR_ATTACHMENT | vk::ImageUsageFlags::TRANSFER_SRC
}

fn translate(
    instance: &ash::Instance,
    physical: vk::PhysicalDevice,
) -> Result<(m::ComputePipeline, m::RenderPipeline)> {
    // The non-presenting instance requests 1.3; deliberately target the older
    // 1.2 core contract. The caller checked the physical API before this query.
    let actual = unsafe { DeviceDescription::query(instance, physical, ApiVersion::V1_2) }?;
    let description = actual.with_enabled(&EnableSet::new())?;
    let device = Device::from_queries(description, DevicePolicy::RESIDENT_TABLES)?;
    let air = rt::Library::from_air(include_bytes!(concat!(env!("OUT_DIR"), "/examples.air")))?;
    let stage = |name| {
        air.function(name)
            .map(|f| m::StageSource::Function(m::FunctionDescriptor::new(f)))
    };
    let desc = m::ComputePipelineDescriptor::new(stage("scale_and_offset")?);
    let compute = device.compile_compute_pipeline(&desc, &Budget::standard())?;
    let mut desc = m::RenderPipelineDescriptor::new(stage("colored_vertex")?);
    desc.fragment = Some(stage("colored_fragment")?);
    desc.color_attachments[0] = Some(m::ColorAttachmentDescriptor::new(
        rt::PixelFormat::RGBA8Unorm,
    ));
    let render = device.compile_render_pipeline(&desc, &Budget::standard())?;
    for (name, req) in [
        ("compute", &compute.requirements),
        ("render", &render.requirements),
    ] {
        device
            .profile()
            .check(req)
            .map_err(|e| format!("{name} module requirement: {e:?}"))?;
        if !req.features.is_empty()
            || !req.extensions.is_empty()
            || !req.spirv_extensions.is_empty()
            || req
                .spirv_capabilities
                .iter()
                .copied()
                .ne([SpirvCapability::from_raw(1)])
        {
            return Err(format!("{name} exceeds Shader-only workload profile: {req:?}").into());
        }
        println!(
            "  {name} AIR: SPIR-V Shader, no optional features/extensions; {:?}",
            req.limits
        );
    }
    Ok((compute, render))
}

pub(super) fn run(
    instance: &ash::Instance,
    physical: vk::PhysicalDevice,
    limits: &vk::PhysicalDeviceLimits,
    rgba_out: Option<&std::path::Path>,
) -> Result<()> {
    let (compute, render) = translate(instance, physical)?;
    if limits.max_compute_work_group_invocations < LOCAL
        || limits.max_compute_work_group_size[0] < LOCAL
        || limits.max_compute_work_group_count[0] < COUNT / LOCAL
        || limits.max_storage_buffer_range < COUNT * 4
        || limits.max_per_stage_descriptor_storage_buffers < 3
        || limits.max_descriptor_set_storage_buffers < 3
        || limits.max_framebuffer_width < SIDE
        || limits.max_framebuffer_height < SIDE
    {
        return Err("device limits cannot hold the fixed dispatch, buffers or framebuffer".into());
    }
    let format = unsafe { instance.get_physical_device_format_properties(physical, FORMAT) };
    if !format
        .optimal_tiling_features
        .contains(vk::FormatFeatureFlags::COLOR_ATTACHMENT | vk::FormatFeatureFlags::TRANSFER_SRC)
    {
        return Err("RGBA8_UNORM lacks optimal color attachment/transfer source support".into());
    }
    let props = unsafe {
        instance.get_physical_device_image_format_properties(
            physical,
            FORMAT,
            vk::ImageType::TYPE_2D,
            vk::ImageTiling::OPTIMAL,
            image_usage(),
            vk::ImageCreateFlags::empty(),
        )
    }?;
    if !props.sample_counts.contains(vk::SampleCountFlags::TYPE_1)
        || props.max_extent.width < SIDE
        || props.max_extent.height < SIDE
    {
        return Err("RGBA8_UNORM cannot hold a single-sample 64x64 target".into());
    }
    let queues = unsafe { instance.get_physical_device_queue_family_properties(physical) };
    let family = queues
        .iter()
        .position(|q| {
            q.queue_count != 0
                && q.queue_flags
                    .contains(vk::QueueFlags::GRAPHICS | vk::QueueFlags::COMPUTE)
        })
        .ok_or("no graphics+compute queue")? as u32;
    let mut gpu = Objects::new(instance, physical, family)?;
    let pool = unsafe {
        let pool = gpu.device.create_command_pool(
            &vk::CommandPoolCreateInfo::default().queue_family_index(family),
            None,
        )?;
        gpu.commands.push(pool);
        pool
    };
    println!(
        "  workload compute: dispatch {} groups x {} threads",
        COUNT / LOCAL,
        LOCAL
    );
    let cmd = begin(&gpu, pool)?;
    let output = record_compute(&mut gpu, cmd, &compute)?;
    submit(
        &gpu,
        cmd,
        vk::PipelineStageFlags::COMPUTE_SHADER,
        vk::AccessFlags::SHADER_WRITE,
    )?;
    let values = gpu.read(output)?;
    if values.len() != COUNT as usize * 4 {
        return Err("unexpected compute readback length".into());
    }
    for (i, bytes) in values.as_chunks::<4>().0.iter().enumerate() {
        let value = f32::from_le_bytes(*bytes);
        let expected = (3 * i + 2) as f32;
        if value != expected {
            return Err(format!("compute output[{i}]={value}, expected {expected}").into());
        }
    }
    println!("workload compute PASS: 1000/1000 float outputs (3*i+2)");
    println!("  workload render: 64x64 RGBA8 draw and readback");
    let cmd = begin(&gpu, pool)?;
    let pixels = record_render(&mut gpu, cmd, &render)?;
    submit(
        &gpu,
        cmd,
        vk::PipelineStageFlags::TRANSFER,
        vk::AccessFlags::TRANSFER_WRITE,
    )?;
    let frame = gpu.read(pixels)?;
    if frame.len() != (SIDE * SIDE * 4) as usize {
        return Err("unexpected RGBA readback length".into());
    }
    for (i, pixel) in frame.as_chunks::<4>().0.iter().enumerate() {
        let y = i as u32 / SIDE;
        let expected = if y < SIDE / 2 {
            [0, 255, 0, 255]
        } else {
            [0, 0, 0, 255]
        };
        if *pixel != expected {
            return Err(format!(
                "render pixel ({},{y})={pixel:?}, expected {expected:?}",
                i as u32 % SIDE
            )
            .into());
        }
    }
    println!("workload render PASS: 4096/4096 RGBA8 pixels (2048 drawn green, 2048 cleared black)");
    if let Some(path) = rgba_out {
        std::fs::write(path, frame)?;
    }
    Ok(())
}

fn begin(gpu: &Objects, pool: vk::CommandPool) -> Result<vk::CommandBuffer> {
    unsafe {
        let cmd = gpu.device.allocate_command_buffers(
            &vk::CommandBufferAllocateInfo::default()
                .command_pool(pool)
                .level(vk::CommandBufferLevel::PRIMARY)
                .command_buffer_count(1),
        )?[0];
        gpu.device.begin_command_buffer(
            cmd,
            &vk::CommandBufferBeginInfo::default()
                .flags(vk::CommandBufferUsageFlags::ONE_TIME_SUBMIT),
        )?;
        Ok(cmd)
    }
}

fn submit(
    gpu: &Objects,
    cmd: vk::CommandBuffer,
    stage: vk::PipelineStageFlags,
    writes: vk::AccessFlags,
) -> Result<()> {
    unsafe {
        let barrier = vk::MemoryBarrier::default()
            .src_access_mask(writes)
            .dst_access_mask(vk::AccessFlags::HOST_READ);
        gpu.device.cmd_pipeline_barrier(
            cmd,
            stage,
            vk::PipelineStageFlags::HOST,
            vk::DependencyFlags::empty(),
            &[barrier],
            &[],
            &[],
        );
        gpu.device.end_command_buffer(cmd)?;
        let commands = [cmd];
        gpu.device.queue_submit(
            gpu.queue,
            &[vk::SubmitInfo::default().command_buffers(&commands)],
            vk::Fence::null(),
        )?;
        gpu.device.queue_wait_idle(gpu.queue)?;
    }
    Ok(())
}

fn record_compute(
    gpu: &mut Objects,
    cmd: vk::CommandBuffer,
    p: &m::ComputePipeline,
) -> Result<Buffer> {
    let ssbo = vk::BufferUsageFlags::STORAGE_BUFFER;
    let data: Vec<_> = (1..=COUNT).flat_map(|i| (i as f32).to_le_bytes()).collect();
    let input = gpu.buffer(ssbo, &data)?;
    let output = gpu.buffer(ssbo, &f32::NAN.to_le_bytes().repeat(COUNT as usize))?;
    let scale = gpu.buffer(ssbo, &2.0f32.to_le_bytes())?;
    let binding = Bindings::new(
        gpu,
        &p.layout,
        &p.interface,
        m::Stage::Kernel,
        &[input, output, scale],
    )?;
    let shader = Shader::new(gpu, &p.stage, vk::ShaderStageFlags::COMPUTE)?;
    let info = vk::ComputePipelineCreateInfo::default()
        .stage(shader.info())
        .layout(binding.layout());
    let pipeline = gpu.own_pipeline(unsafe {
        gpu.device
            .create_compute_pipelines(vk::PipelineCache::null(), &[info], None)
    })?;
    binding.record(gpu, cmd, vk::PipelineBindPoint::COMPUTE, pipeline);
    unsafe { gpu.device.cmd_dispatch(cmd, COUNT / LOCAL, 1, 1) };
    Ok(output)
}

fn record_render(
    gpu: &mut Objects,
    cmd: vk::CommandBuffer,
    p: &m::RenderPipeline,
) -> Result<Buffer> {
    let ssbo = vk::BufferUsageFlags::STORAGE_BUFFER;
    let positions = gpu.buffer(
        ssbo,
        &[-1.0f32, 0.0, 3.0, 0.0, -1.0, 4.0]
            .map(f32::to_le_bytes)
            .concat(),
    )?;
    let colors = gpu.buffer(
        ssbo,
        &[0.0f32, 1.0, 0.0, 1.0]
            .map(f32::to_le_bytes)
            .concat()
            .repeat(3),
    )?;
    let binding = Bindings::new(
        gpu,
        &p.layout,
        &p.interface,
        m::Stage::Vertex,
        &[positions, colors],
    )?;
    let staging = gpu.buffer(
        vk::BufferUsageFlags::TRANSFER_DST,
        &vec![0xab; (SIDE * SIDE * 4) as usize],
    )?;
    let image = gpu.image(
        &vk::ImageCreateInfo::default()
            .image_type(vk::ImageType::TYPE_2D)
            .format(FORMAT)
            .extent(extent())
            .mip_levels(1)
            .array_layers(1)
            .samples(vk::SampleCountFlags::TYPE_1)
            .tiling(vk::ImageTiling::OPTIMAL)
            .usage(image_usage())
            .sharing_mode(vk::SharingMode::EXCLUSIVE),
    )?;
    let range = vk::ImageSubresourceRange::default()
        .aspect_mask(vk::ImageAspectFlags::COLOR)
        .level_count(1)
        .layer_count(1);
    let view = unsafe {
        gpu.device.create_image_view(
            &vk::ImageViewCreateInfo::default()
                .image(image)
                .view_type(vk::ImageViewType::TYPE_2D)
                .format(FORMAT)
                .subresource_range(range),
            None,
        )
    }?;
    gpu.views.push(view);
    let attachment = [vk::AttachmentDescription::default()
        .format(FORMAT)
        .samples(vk::SampleCountFlags::TYPE_1)
        .load_op(vk::AttachmentLoadOp::CLEAR)
        .store_op(vk::AttachmentStoreOp::STORE)
        .stencil_load_op(vk::AttachmentLoadOp::DONT_CARE)
        .stencil_store_op(vk::AttachmentStoreOp::DONT_CARE)
        .initial_layout(vk::ImageLayout::UNDEFINED)
        .final_layout(vk::ImageLayout::TRANSFER_SRC_OPTIMAL)];
    let color_ref = [vk::AttachmentReference::default()
        .attachment(0)
        .layout(vk::ImageLayout::COLOR_ATTACHMENT_OPTIMAL)];
    let subpass = [vk::SubpassDescription::default()
        .pipeline_bind_point(vk::PipelineBindPoint::GRAPHICS)
        .color_attachments(&color_ref)];
    let dependency = [vk::SubpassDependency::default()
        .src_subpass(0)
        .dst_subpass(vk::SUBPASS_EXTERNAL)
        .src_stage_mask(vk::PipelineStageFlags::COLOR_ATTACHMENT_OUTPUT)
        .dst_stage_mask(vk::PipelineStageFlags::TRANSFER)
        .src_access_mask(vk::AccessFlags::COLOR_ATTACHMENT_WRITE)
        .dst_access_mask(vk::AccessFlags::TRANSFER_READ)];
    let pass = unsafe {
        gpu.device.create_render_pass(
            &vk::RenderPassCreateInfo::default()
                .attachments(&attachment)
                .subpasses(&subpass)
                .dependencies(&dependency),
            None,
        )
    }?;
    gpu.passes.push(pass);
    let fb = unsafe {
        gpu.device.create_framebuffer(
            &vk::FramebufferCreateInfo::default()
                .render_pass(pass)
                .attachments(&[view])
                .width(SIDE)
                .height(SIDE)
                .layers(1),
            None,
        )
    }?;
    gpu.framebuffers.push(fb);
    let pipeline = graphics(gpu, p, binding.layout(), pass)?;
    unsafe {
        let clear = [vk::ClearValue {
            color: vk::ClearColorValue {
                float32: [0.0, 0.0, 0.0, 1.0],
            },
        }];
        gpu.device.cmd_begin_render_pass(
            cmd,
            &vk::RenderPassBeginInfo::default()
                .render_pass(pass)
                .framebuffer(fb)
                .render_area(area())
                .clear_values(&clear),
            vk::SubpassContents::INLINE,
        );
        binding.record(gpu, cmd, vk::PipelineBindPoint::GRAPHICS, pipeline);
        gpu.device.cmd_draw(cmd, 3, 1, 0, 0);
        gpu.device.cmd_end_render_pass(cmd);
        let copy = vk::BufferImageCopy::default()
            .image_extent(extent())
            .image_subresource(
                vk::ImageSubresourceLayers::default()
                    .aspect_mask(vk::ImageAspectFlags::COLOR)
                    .layer_count(1),
            );
        gpu.device.cmd_copy_image_to_buffer(
            cmd,
            image,
            vk::ImageLayout::TRANSFER_SRC_OPTIMAL,
            staging.handle,
            &[copy],
        );
    }
    Ok(staging)
}

fn graphics(
    gpu: &mut Objects,
    p: &m::RenderPipeline,
    layout: vk::PipelineLayout,
    pass: vk::RenderPass,
) -> Result<vk::Pipeline> {
    let [vs, fs] = p.stages.as_slice() else {
        return Err("expected vertex and fragment stages".into());
    };
    let [Some(color)] = p.graphics.color_attachments.as_slice() else {
        return Err("expected exactly one color attachment".into());
    };
    if vk::Format::from(color.format) != FORMAT
        || color.blend.is_some()
        || !p.vertex_input.bindings.is_empty()
        || !p.vertex_input.attributes.is_empty()
        || p.graphics.depth_format.is_some()
        || p.graphics.stencil_format.is_some()
        || vk::SampleCountFlags::from(p.graphics.rasterization_samples)
            != vk::SampleCountFlags::TYPE_1
    {
        return Err("unexpected fixed graphics state".into());
    }
    let vs = Shader::new(gpu, vs, vk::ShaderStageFlags::VERTEX)?;
    let fs = Shader::new(gpu, fs, vk::ShaderStageFlags::FRAGMENT)?;
    let stages = [vs.info(), fs.info()];
    let vertex = vk::PipelineVertexInputStateCreateInfo::default();
    let assembly = vk::PipelineInputAssemblyStateCreateInfo::default()
        .topology(vk::PrimitiveTopology::TRIANGLE_LIST);
    // As in Metal, positive clip-space y is at the top of this readback.
    let views = [vk::Viewport::default()
        .y(SIDE as f32)
        .width(SIDE as f32)
        .height(-(SIDE as f32))
        .max_depth(1.0)];
    let scissors = [area()];
    let viewport = vk::PipelineViewportStateCreateInfo::default()
        .viewports(&views)
        .scissors(&scissors);
    let raster = vk::PipelineRasterizationStateCreateInfo::default()
        .polygon_mode(vk::PolygonMode::FILL)
        .cull_mode(vk::CullModeFlags::NONE)
        .line_width(1.0);
    let samples = vk::PipelineMultisampleStateCreateInfo::default()
        .rasterization_samples(vk::SampleCountFlags::TYPE_1);
    let masks =
        [vk::PipelineColorBlendAttachmentState::default()
            .color_write_mask(color.write_mask.into())];
    let blend = vk::PipelineColorBlendStateCreateInfo::default().attachments(&masks);
    let info = vk::GraphicsPipelineCreateInfo::default()
        .stages(&stages)
        .vertex_input_state(&vertex)
        .input_assembly_state(&assembly)
        .viewport_state(&viewport)
        .rasterization_state(&raster)
        .multisample_state(&samples)
        .color_blend_state(&blend)
        .layout(layout)
        .render_pass(pass);
    gpu.own_pipeline(unsafe {
        gpu.device
            .create_graphics_pipelines(vk::PipelineCache::null(), &[info], None)
    })
}
