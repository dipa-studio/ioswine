// SPDX-License-Identifier: MIT
use super::*;
use ioswine_backdrop::{Binding, Layer, Plan, Renderer};
use std::{fs, path::Path};

const SIZE: Size = size(192, 128);
const INK: vk::ClearColorValue = vk::ClearColorValue {
    float32: [0.82, 0.18, 0.44, 0.9],
};

struct Readback {
    buffer: vk::Buffer,
    memory: vk::DeviceMemory,
    bytes: usize,
}
impl Readback {
    unsafe fn new(ctx: &Context, o: &mut Objects) -> Result<Self> {
        let bytes = (SIZE.width * SIZE.height * 4) as usize;
        let buffer = ctx.d.create_buffer(
            &vk::BufferCreateInfo::default()
                .size(bytes as u64)
                .usage(vk::BufferUsageFlags::TRANSFER_DST),
            None,
        )?;
        o.own(move |d| d.destroy_buffer(buffer, None));
        let memory = o.memory(
            &ctx.memory,
            ctx.d.get_buffer_memory_requirements(buffer),
            vk::MemoryPropertyFlags::HOST_VISIBLE,
        )?;
        ctx.d.bind_buffer_memory(buffer, memory, 0)?;
        Ok(Self {
            buffer,
            memory,
            bytes,
        })
    }
    unsafe fn record(&self, d: &Device, cmd: vk::CommandBuffer, image: vk::Image, state: State) {
        transition(d, cmd, image, state, transfer_src());
        let region = vk::BufferImageCopy::default()
            .image_subresource(layers())
            .image_extent(vk::Extent3D {
                width: SIZE.width,
                height: SIZE.height,
                depth: 1,
            });
        d.cmd_copy_image_to_buffer(cmd, image, transfer_src().layout, self.buffer, &[region]);
        let b = vk::BufferMemoryBarrier::default()
            .src_access_mask(vk::AccessFlags::TRANSFER_WRITE)
            .dst_access_mask(vk::AccessFlags::HOST_READ)
            .src_queue_family_index(vk::QUEUE_FAMILY_IGNORED)
            .dst_queue_family_index(vk::QUEUE_FAMILY_IGNORED)
            .buffer(self.buffer)
            .size(vk::WHOLE_SIZE);
        d.cmd_pipeline_barrier(
            cmd,
            vk::PipelineStageFlags::TRANSFER,
            vk::PipelineStageFlags::HOST,
            vk::DependencyFlags::empty(),
            &[],
            &[b],
            &[],
        );
    }
    unsafe fn save(&self, d: &Device, path: &Path, format: vk::Format) -> Result<()> {
        let ptr = d.map_memory(self.memory, 0, vk::WHOLE_SIZE, vk::MemoryMapFlags::empty())?;
        let result = d.invalidate_mapped_memory_ranges(&[vk::MappedMemoryRange::default()
            .memory(self.memory)
            .size(vk::WHOLE_SIZE)]);
        let mut bytes = if result.is_ok() {
            std::slice::from_raw_parts(ptr.cast(), self.bytes).to_vec()
        } else {
            Vec::<u8>::new()
        };
        d.unmap_memory(self.memory);
        result?;
        if format == BGRA {
            for p in bytes.chunks_exact_mut(4) {
                p.swap(0, 2);
            }
        }
        fs::write(path, bytes)?;
        Ok(())
    }
}

fn first(dark: bool) -> Result<Plan> {
    Ok(Plan::new(
        SIZE,
        Layer {
            bounds: [18.25, 16.5, 180.25, 107.5],
            clip: area(38, 32, 123, 85),
            sigma: 6.,
            corner_radius: 40.,
            tint: if dark {
                [0.009, 0.012, 0.018, 0.30]
            } else {
                [0.28; 4]
            },
            opacity: 0.875,
        },
    )?
    .unwrap())
}
fn second() -> Result<Plan> {
    Ok(Plan::new(
        SIZE,
        Layer {
            bounds: [-11.5, 51., 109., 141.],
            clip: rect(SIZE),
            sigma: 3.,
            corner_radius: 14.,
            tint: [0.02, 0.08, 0.02, 0.15],
            opacity: 0.78,
        },
    )?
    .unwrap())
}

unsafe fn case(ctx: &Context, dir: &Path, frame: usize, dark: bool) -> Result<()> {
    let plan = first(dark)?;
    let top = second()?;
    let mut o = Objects::new(&ctx.d);
    let target = ctx.texture(&mut o, rect(SIZE), if dark { RGBA } else { BGRA })?;
    let format = if dark { RGBA } else { BGRA };
    let art = Art::new(&mut o, format)?;
    let fb = o.framebuffer(art.pass, target.view, SIZE)?;
    let renderer = Renderer::new(&ctx.d, ctx.memory, format)?;
    let crop = plan.source_rect();
    // Dark uses an actual cropped independent texture (not merely a changed scissor).
    let source = if dark {
        ctx.texture(&mut o, crop, format)?
    } else {
        target
    };
    let slot = Binding::new(
        &renderer,
        source,
        target,
        size(plan.work_extent().width + 5, plan.work_extent().height + 3),
    )?;
    let top_slot = Binding::new(&renderer, target, target, top.work_extent())?;
    let too_small = Binding::new(&renderer, source, target, size(1, 1))?;
    let missing_halo = ctx.texture(&mut o, plan.draw_rect(), format)?;
    let clipped_slot = Binding::new(&renderer, missing_halo, target, plan.work_extent())?;
    let (cmd, fence) = ctx.commands(&mut o)?;
    let readback = Readback::new(ctx, &mut o)?;
    let d = &ctx.d;
    let n = [0, 7][frame];
    let region = area(18, 16, 162, 91);
    let submit_save = |name: String, state: State| -> Result<()> {
        readback.record(d, cmd, target.image, state);
        ctx.submit(cmd, fence)?;
        ctx.wait(fence)?;
        readback.save(d, &dir.join(name), format)
    };
    ctx.begin(cmd)?;
    transition(d, cmd, target.image, undefined(), State::color());
    art.draw(d, cmd, fb, SIZE, region, n, false);
    submit_save(format!("bg-{frame}.rgba"), State::color())?;

    ctx.begin(cmd)?;
    let input = if dark {
        transition(d, cmd, source.image, undefined(), transfer_dst());
        let copy = vk::ImageCopy::default()
            .src_subresource(layers())
            .dst_subresource(layers())
            .src_offset(vk::Offset3D {
                x: crop.offset.x,
                y: crop.offset.y,
                z: 0,
            })
            .extent(vk::Extent3D {
                width: crop.extent.width,
                height: crop.extent.height,
                depth: 1,
            });
        d.cmd_copy_image(
            cmd,
            target.image,
            transfer_src().layout,
            source.image,
            transfer_dst().layout,
            &[copy],
        );
        transfer_dst()
    } else {
        transfer_src()
    };
    assert!(too_small.record(cmd, &plan, input, transfer_src()).is_err());
    assert!(clipped_slot
        .record(cmd, &plan, input, transfer_src())
        .is_err());
    slot.record(cmd, &plan, input, transfer_src())?;
    transition(d, cmd, target.image, State::color(), State::color());
    art.draw(d, cmd, fb, SIZE, region, n, true);
    submit_save(
        format!("{}-{frame}.rgba", if dark { "dark" } else { "light" }),
        State::color(),
    )?;

    if !dark && frame == 1 {
        // A second, overlapping effect samples the already composited first effect AND a
        // new sharp intervening layer, and extends beyond the left and bottom scene edges.
        ctx.begin(cmd)?;
        transition(d, cmd, target.image, transfer_src(), State::color());
        let paint = area(21, 64, 32, 9);
        d.cmd_begin_render_pass(
            cmd,
            &vk::RenderPassBeginInfo::default()
                .render_pass(art.pass)
                .framebuffer(fb)
                .render_area(paint),
            vk::SubpassContents::INLINE,
        );
        let clear = vk::ClearAttachment::default()
            .aspect_mask(vk::ImageAspectFlags::COLOR)
            .clear_value(vk::ClearValue { color: INK });
        d.cmd_clear_attachments(
            cmd,
            &[clear],
            &[vk::ClearRect::default().rect(paint).layer_count(1)],
        );
        d.cmd_end_render_pass(cmd);
        submit_save("stack-input.rgba".into(), State::color())?;
        ctx.begin(cmd)?;
        top_slot.record(cmd, &top, transfer_src(), transfer_src())?;
        submit_save("stack.rgba".into(), State::color())?;

        // Integer-snapped classic bars replace their ROI in a single draw with
        // DONT_CARE load. Preserve every pixel outside that render area.
        let strip = Plan::new(
            SIZE,
            Layer {
                bounds: [0., 35., 192., 63.],
                clip: rect(SIZE),
                sigma: 16.,
                corner_radius: 0.,
                tint: [0.1; 4],
                opacity: 1.,
            },
        )?
        .unwrap();
        let strip_slot = Binding::new(&renderer, target, target, strip.work_extent())?;
        ctx.begin(cmd)?;
        strip_slot.record(cmd, &strip, transfer_src(), transfer_src())?;
        submit_save("strip.rgba".into(), State::color())?;
        let identity = Plan::new(
            SIZE,
            Layer {
                bounds: [12., 24., 164., 98.],
                clip: rect(SIZE),
                sigma: 0.,
                corner_radius: 0.,
                tint: [0.; 4],
                opacity: 1.,
            },
        )?;
        ctx.begin(cmd)?;
        assert!(identity.is_none(), "identity material must not write a render target");
        submit_save("identity.rgba".into(), transfer_src())?;
    }

    if !dark && frame == 0 {
        ctx.begin(cmd)?;
        transition(d, cmd, target.image, transfer_src(), transfer_dst());
        d.cmd_clear_color_image(
            cmd,
            target.image,
            transfer_dst().layout,
            &vk::ClearColorValue { float32: [0.; 4] },
            &[vkutil::color_range()],
        );
        transition(d, cmd, target.image, transfer_dst(), State::color());
        art.draw(d, cmd, fb, SIZE, region, n, true);
        submit_save("fg.rgba".into(), State::color())?;
    }
    println!(
        "frame={frame} dark={dark} input={} crop={},{},{},{} scratch={}x{}",
        if dark {
            "separate cropped RGBA"
        } else {
            "in-place BGRA"
        },
        crop.offset.x,
        crop.offset.y,
        crop.extent.width,
        crop.extent.height,
        plan.work_extent().width,
        plan.work_extent().height
    );
    Ok(())
}

pub(super) unsafe fn run(ctx: &Context, dir: &Path) -> Result<()> {
    fs::create_dir_all(dir)?;
    for frame in 0..2 {
        for dark in [false, true] {
            case(ctx, dir, frame, dark)?;
        }
    }
    println!("evidence={} headless display=unmeasured", dir.display());
    Ok(())
}
