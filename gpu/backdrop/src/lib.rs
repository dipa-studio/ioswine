// SPDX-License-Identifier: MIT
//! Ordinary UIKit material: sample the scene at this point in paint order and replace
//! only the covered samples in the loaded color target. See ../README.md for lifetimes.
mod cache;
mod geometry;
mod vkutil;
use ash::{vk, Device};
pub use cache::{BackdropCacheStats, MAX_IN_FLIGHT_FRAMES, MAX_ROI_BYTES, MAX_ROI_SLOTS};
pub use geometry::{
    BackdropMaterial, Layer, Plan, MAT_BRIGHTNESS, MAT_LUMA_CURVE, MAT_SATURATE, MAX_LUMA_VALUE,
    MAX_SATURATION, MAX_SIGMA,
};
use std::{fmt, mem::size_of, sync::Arc};
use vkutil::{color_range, push, rect, viewport, Objects};

#[derive(Debug)]
pub enum Error {
    Input(&'static str),
    Vulkan(vk::Result),
}
impl From<vk::Result> for Error {
    fn from(e: vk::Result) -> Self {
        Self::Vulkan(e)
    }
}
impl fmt::Display for Error {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        match self {
            Self::Input(s) => f.write_str(s),
            Self::Vulkan(e) => write!(f, "Vulkan: {e}"),
        }
    }
}
impl std::error::Error for Error {}
pub type Result<T> = std::result::Result<T, Error>;

#[derive(Clone, Copy)]
pub struct Texture {
    pub image: vk::Image,
    pub view: vk::ImageView,
    pub area: vk::Rect2D,
}

#[derive(Clone, Copy, PartialEq, Eq)]
pub struct State {
    pub layout: vk::ImageLayout,
    pub stage: vk::PipelineStageFlags,
    pub access: vk::AccessFlags,
}
impl State {
    pub fn color() -> Self {
        Self {
            layout: vk::ImageLayout::COLOR_ATTACHMENT_OPTIMAL,
            stage: vk::PipelineStageFlags::COLOR_ATTACHMENT_OUTPUT,
            access: vk::AccessFlags::COLOR_ATTACHMENT_READ
                | vk::AccessFlags::COLOR_ATTACHMENT_WRITE,
        }
    }
    pub fn sampled() -> Self {
        Self {
            layout: vk::ImageLayout::SHADER_READ_ONLY_OPTIMAL,
            stage: vk::PipelineStageFlags::COMPUTE_SHADER,
            access: vk::AccessFlags::SHADER_READ,
        }
    }
    pub(crate) fn storage() -> Self {
        Self {
            layout: vk::ImageLayout::GENERAL,
            stage: vk::PipelineStageFlags::COMPUTE_SHADER,
            access: vk::AccessFlags::SHADER_WRITE,
        }
    }
}

/// Same-family, single color plane, mip 0, slice 0. Ownership/fence transfer is the caller's job.
///
/// # Safety
/// `cmd` must be recording outside a render pass on `d`. The states and image
/// usages must match all preceding and upcoming accesses to this subresource.
pub unsafe fn transition(
    d: &Device,
    cmd: vk::CommandBuffer,
    img: vk::Image,
    from: State,
    to: State,
) {
    let b = image_barrier(img, from, to);
    d.cmd_pipeline_barrier(
        cmd,
        from.stage,
        to.stage,
        vk::DependencyFlags::empty(),
        &[],
        &[],
        &[b],
    );
}

fn image_barrier(img: vk::Image, from: State, to: State) -> vk::ImageMemoryBarrier<'static> {
    vk::ImageMemoryBarrier::default()
        .old_layout(from.layout)
        .new_layout(to.layout)
        .src_access_mask(from.access)
        .dst_access_mask(to.access)
        .src_queue_family_index(vk::QUEUE_FAMILY_IGNORED)
        .dst_queue_family_index(vk::QUEUE_FAMILY_IGNORED)
        .image(img)
        .subresource_range(color_range())
}

#[repr(C)]
struct Down {
    size: [i32; 2],
    origin: [i32; 2],
    step: i32,
}
#[repr(C)]
struct DownMaterial {
    size: [i32; 2],
    origin: [i32; 2],
    step: i32,
    flags: u32,
    luma_amount: f32,
    saturation: f32,
    luma_coeff: [f32; 4],
    brightness: f32,
}
const _: () = assert!(size_of::<DownMaterial>() == 52);
const _: () = assert!(size_of::<DownMaterial>() <= size_of::<geometry::Kernel>());
const _: () = assert!(std::mem::offset_of!(DownMaterial, luma_coeff) == 32);
const _: () = assert!(std::mem::offset_of!(DownMaterial, brightness) == 48);
#[repr(C)]
struct Material {
    bounds: [f32; 4],
    tint: [f32; 4],
    origin: [f32; 2],
    work_size: [f32; 2],
    scale: f32,
    radius: f32,
    opacity: f32,
    saturation: f32,
}

const CS: vk::ShaderStageFlags = vk::ShaderStageFlags::COMPUTE;
const FS: vk::ShaderStageFlags = vk::ShaderStageFlags::FRAGMENT;
const SAMPLE: vk::DescriptorType = vk::DescriptorType::COMBINED_IMAGE_SAMPLER;
const STORE: vk::DescriptorType = vk::DescriptorType::STORAGE_IMAGE;
const READ: vk::ImageLayout = vk::ImageLayout::SHADER_READ_ONLY_OPTIMAL;
const SCRATCH: vk::Format = vk::Format::R8G8B8A8_UNORM;

macro_rules! shader {
    ($name:literal) => {
        include_bytes!(concat!(env!("OUT_DIR"), "/", $name, ".spv"))
    };
}
pub mod scene;

#[derive(Clone)]
pub struct Renderer(Arc<RendererObjects>);
struct RendererObjects {
    objects: Objects,
    memory: vk::PhysicalDeviceMemoryProperties,
    sampler: vk::Sampler,
    compute_set: vk::DescriptorSetLayout,
    final_set: vk::DescriptorSetLayout,
    compute_layout: vk::PipelineLayout,
    final_layout: vk::PipelineLayout,
    reduce: vk::Pipeline,
    reduce_material: vk::Pipeline,
    blur: vk::Pipeline,
    attenuate: vk::Pipeline,
    add: vk::Pipeline,
    replace: vk::Pipeline,
    pass: vk::RenderPass,
    replace_pass: vk::RenderPass,
}

impl Renderer {
    /// # Safety
    /// Keep `device` alive until the renderer and its bindings are dropped. `target_format`
    /// must support COLOR_ATTACHMENT_BLEND. Source format requires linear sampling; scratch
    /// requires linear sampling and storage for the core rgba8 storage format. Use a
    /// queue with graphics and compute support, no optional Vulkan features required.
    pub unsafe fn new(
        device: &Device,
        memory: vk::PhysicalDeviceMemoryProperties,
        target_format: vk::Format,
    ) -> Result<Self> {
        Self::new_with_cache(device, memory, target_format, vk::PipelineCache::null())
    }

    /// # Safety
    /// Same requirements as `new`. `cache` must be `VK_NULL_HANDLE` or a valid pipeline cache
    /// created on `device`.
    pub unsafe fn new_with_cache(
        device: &Device,
        memory: vk::PhysicalDeviceMemoryProperties,
        target_format: vk::Format,
        cache: vk::PipelineCache,
    ) -> Result<Self> {
        let mut o = Objects::new(device);
        let sampler = device.create_sampler(
            &vk::SamplerCreateInfo::default()
                .mag_filter(vk::Filter::LINEAR)
                .min_filter(vk::Filter::LINEAR)
                .address_mode_u(vk::SamplerAddressMode::CLAMP_TO_EDGE)
                .address_mode_v(vk::SamplerAddressMode::CLAMP_TO_EDGE)
                .address_mode_w(vk::SamplerAddressMode::CLAMP_TO_EDGE),
            None,
        )?;
        o.own(move |d| d.destroy_sampler(sampler, None));
        let binding = |index, ty, stage| {
            vk::DescriptorSetLayoutBinding::default()
                .binding(index)
                .descriptor_type(ty)
                .descriptor_count(1)
                .stage_flags(stage)
        };
        let compute_set = device.create_descriptor_set_layout(
            &vk::DescriptorSetLayoutCreateInfo::default()
                .bindings(&[binding(0, SAMPLE, CS), binding(1, STORE, CS)]),
            None,
        )?;
        o.own(move |d| d.destroy_descriptor_set_layout(compute_set, None));
        let final_set = device.create_descriptor_set_layout(
            &vk::DescriptorSetLayoutCreateInfo::default().bindings(&[binding(0, SAMPLE, FS)]),
            None,
        )?;
        o.own(move |d| d.destroy_descriptor_set_layout(final_set, None));
        let compute_layout = o.layout(&[compute_set], CS, size_of::<geometry::Kernel>() as u32)?;
        let final_layout = o.layout(&[final_set], FS, size_of::<Material>() as u32)?;
        let mut modules = Objects::new(device); // shaders can be released after pipeline creation
        let mut compute = |code: &[u8]| -> Result<vk::Pipeline> {
            let stage = vk::PipelineShaderStageCreateInfo::default()
                .stage(CS)
                .module(modules.module(code)?)
                .name(c"main");
            let info = vk::ComputePipelineCreateInfo::default()
                .stage(stage)
                .layout(compute_layout);
            Ok(o.pipeline(device.create_compute_pipelines(cache, &[info], None))?)
        };
        let reduce = compute(shader!("down.comp"))?;
        let reduce_material = compute(shader!("down_material.comp"))?;
        let blur = compute(shader!("blur.comp"))?;
        let pass = o.pass(target_format, vk::AttachmentLoadOp::LOAD)?;
        let vs = modules.module(shader!("triangle.vert"))?;
        let blend = |src, dst| {
            vk::PipelineColorBlendAttachmentState::default()
                .blend_enable(true)
                .src_color_blend_factor(src)
                .dst_color_blend_factor(dst)
                .color_blend_op(vk::BlendOp::ADD)
                .src_alpha_blend_factor(src)
                .dst_alpha_blend_factor(dst)
                .alpha_blend_op(vk::BlendOp::ADD)
                .color_write_mask(vk::ColorComponentFlags::RGBA)
        };
        // Ordinary single-source blending cannot encode both material alpha and geometric
        // coverage in one alpha channel. In one render pass (and tile) do D*(1-k) then
        // +k*F, including destination alpha. No full-resolution copy or feedback loop.
        let attenuate = o.graphics(
            final_layout,
            pass,
            vs,
            modules.module(shader!("mask.frag"))?,
            blend(vk::BlendFactor::ZERO, vk::BlendFactor::ONE_MINUS_SRC_ALPHA),
            cache,
        )?;
        let material = modules.module(shader!("material.frag"))?;
        let add = o.graphics(
            final_layout,
            pass,
            vs,
            material,
            blend(vk::BlendFactor::ONE, vk::BlendFactor::ONE),
            cache,
        )?;
        let replace_pass = o.pass(target_format, vk::AttachmentLoadOp::DONT_CARE)?;
        let replace = o.graphics(
            final_layout,
            replace_pass,
            vs,
            material,
            vk::PipelineColorBlendAttachmentState::default()
                .color_write_mask(vk::ColorComponentFlags::RGBA),
            cache,
        )?;
        Ok(Self(Arc::new(RendererObjects {
            objects: o,
            memory,
            sampler,
            compute_set,
            final_set,
            compute_layout,
            final_layout,
            reduce,
            reduce_material,
            blur,
            attenuate,
            add,
            replace,
            pass,
            replace_pass,
        })))
    }

    pub(crate) fn final_set_layout(&self) -> vk::DescriptorSetLayout {
        self.0.final_set
    }

    pub(crate) fn sampler(&self) -> vk::Sampler {
        self.0.sampler
    }

    /// Composite a pre-blurred ROI image (already in `SHADER_READ_ONLY_OPTIMAL`) inside an
    /// already-open render pass compatible with `Renderer`'s target format.
    pub(crate) unsafe fn draw_cached_inline(
        &self,
        cmd: vk::CommandBuffer,
        plan: &Plan,
        read_set: vk::DescriptorSet,
    ) {
        let r = &self.0;
        let d = &r.objects.d;
        let area = plan.draw;
        let crop = plan.source_rect();
        let size = plan.work_extent();
        viewport(d, cmd, area);
        let layer = plan.layer;
        let material = Material {
            bounds: layer.bounds,
            tint: layer.tint,
            origin: [crop.offset.x as f32, crop.offset.y as f32],
            work_size: [size.width as f32, size.height as f32],
            scale: plan.step as f32,
            radius: layer.corner_radius,
            opacity: layer.opacity,
            saturation: plan.saturation,
        };
        push(d, cmd, r.final_layout, FS, &material);
        d.cmd_bind_descriptor_sets(
            cmd,
            vk::PipelineBindPoint::GRAPHICS,
            r.final_layout,
            0,
            &[read_set],
            &[],
        );
        let full = plan.replaces_draw_rect();
        if !full {
            d.cmd_bind_pipeline(cmd, vk::PipelineBindPoint::GRAPHICS, r.attenuate);
            d.cmd_draw(cmd, 3, 1, 0, 0);
        }
        d.cmd_bind_pipeline(
            cmd,
            vk::PipelineBindPoint::GRAPHICS,
            if full { r.replace } else { r.add },
        );
        d.cmd_draw(cmd, 3, 1, 0, 0);
    }
}

/// Immutable descriptors/framebuffer for one image pair. Resident scratch is reused with
/// entirely GPU-side barriers; no descriptor mutation while earlier frames are pending.
pub struct Binding {
    _objects: Objects,
    renderer: Renderer,
    source: Texture,
    target: Texture,
    capacity: vk::Extent2D,
    scratch: [vk::Image; 2],
    sets: [vk::DescriptorSet; 4],
    framebuffer: vk::Framebuffer,
}
impl Binding {
    fn covers_work(&self, size: vk::Extent2D) -> bool {
        self.capacity.width >= size.width && self.capacity.height >= size.height
    }

    /// # Safety
    /// Images and views are provided by the caller, with the usages and coordinates in
    /// README.md. Keep them alive until the binding is dropped, after all its GPU work.
    pub unsafe fn new(
        renderer: &Renderer,
        source: Texture,
        target: Texture,
        capacity: vk::Extent2D,
    ) -> Result<Self> {
        if target.area.offset != vk::Offset2D::default()
            || source.area.extent.width == 0
            || source.area.extent.height == 0
            || !geometry::contains(target.area, source.area)
            || capacity.width == 0
            || capacity.height == 0
            || (source.image == target.image && source.area != target.area)
        {
            return Err(Error::Input("invalid source, target or scratch extent"));
        }
        let r = &renderer.0;
        let d = &r.objects.d;
        let mut o = Objects::new(d);
        let mut temp = || {
            o.image(
                &r.memory,
                capacity,
                SCRATCH,
                vk::ImageUsageFlags::STORAGE
                    | vk::ImageUsageFlags::SAMPLED
                    | vk::ImageUsageFlags::TRANSFER_SRC,
            )
        };
        let (a, av) = temp()?;
        let (b, bv) = temp()?;
        let framebuffer = o.framebuffer(r.pass, target.view, target.area.extent)?;
        let counts =
            [(SAMPLE, 4), (STORE, 3)].map(|(ty, descriptor_count)| vk::DescriptorPoolSize {
                ty,
                descriptor_count,
            });
        let pool = d.create_descriptor_pool(
            &vk::DescriptorPoolCreateInfo::default()
                .max_sets(4)
                .pool_sizes(&counts),
            None,
        )?;
        o.own(move |d| d.destroy_descriptor_pool(pool, None));
        let sets: [vk::DescriptorSet; 4] = d
            .allocate_descriptor_sets(
                &vk::DescriptorSetAllocateInfo::default()
                    .descriptor_pool(pool)
                    .set_layouts(&[r.compute_set, r.compute_set, r.compute_set, r.final_set]),
            )?
            .try_into()
            .unwrap();
        for (set, input, output) in [
            (sets[0], source.view, Some(av)),
            (sets[1], av, Some(bv)),
            (sets[2], bv, Some(av)),
            (sets[3], av, None),
        ] {
            let input = [vk::DescriptorImageInfo::default()
                .sampler(r.sampler)
                .image_view(input)
                .image_layout(READ)];
            let write = vk::WriteDescriptorSet::default()
                .dst_set(set)
                .dst_binding(0)
                .descriptor_type(SAMPLE)
                .image_info(&input);
            d.update_descriptor_sets(&[write], &[]);
            if let Some(output) = output {
                let info = [vk::DescriptorImageInfo::default()
                    .image_view(output)
                    .image_layout(vk::ImageLayout::GENERAL)];
                d.update_descriptor_sets(
                    &[vk::WriteDescriptorSet::default()
                        .dst_set(set)
                        .dst_binding(1)
                        .descriptor_type(STORE)
                        .image_info(&info)],
                    &[],
                );
            }
        }
        Ok(Self {
            renderer: renderer.clone(),
            _objects: o,
            source,
            target,
            capacity,
            scratch: [a, b],
            sets,
            framebuffer,
        })
    }

    unsafe fn record_compute(
        &self,
        cmd: vk::CommandBuffer,
        plan: &Plan,
        source: State,
        target: State,
    ) -> Result<()> {
        let size = plan.work_extent();
        let crop = plan.source_rect();
        let alias = self.source.image == self.target.image;
        if self.target.area != rect(plan.canvas)
            || !geometry::contains(self.source.area, crop)
            || !self.covers_work(size)
        {
            return Err(Error::Input(
                "binding does not cover this plan's target, source halo or scratch extent",
            ));
        }
        if [source, target]
            .iter()
            .any(|s| s.stage.is_empty() || s.layout == vk::ImageLayout::UNDEFINED)
            || (alias && source != target)
        {
            return Err(Error::Input(
                "invalid state for defined scene/destination pixels",
            ));
        }
        let r = &self.renderer.0;
        let d = &r.objects.d;
        let [a, b] = self.scratch;
        let [x, y] = [crop.offset.x, crop.offset.y];
        let down = Down {
            size: plan.kernel.size,
            origin: [x - self.source.area.offset.x, y - self.source.area.offset.y],
            step: plan.step,
        };
        let read = State::sampled();
        let store = State::storage();
        // UNDEFINED intentionally discards earlier **scratch** contents, but execution
        // of the discard still has to wait for all prior reads/writes of this slot.
        let discard = State {
            layout: vk::ImageLayout::UNDEFINED,
            stage: vk::PipelineStageFlags::FRAGMENT_SHADER
                | vk::PipelineStageFlags::COMPUTE_SHADER
                | vk::PipelineStageFlags::TRANSFER,
            access: vk::AccessFlags::empty(),
        };
        transition(d, cmd, self.source.image, source, read);
        transition(d, cmd, a, discard, store);
        let dispatch = |index: usize, pipeline, extent: vk::Extent2D| {
            d.cmd_bind_pipeline(cmd, vk::PipelineBindPoint::COMPUTE, pipeline);
            d.cmd_bind_descriptor_sets(
                cmd,
                vk::PipelineBindPoint::COMPUTE,
                r.compute_layout,
                0,
                &self.sets[index..index + 1],
                &[],
            );
            d.cmd_dispatch(cmd, extent.width.div_ceil(8), extent.height.div_ceil(8), 1);
        };
        if let Some(mat) = plan.pre_material {
            let dm = DownMaterial {
                size: plan.kernel.size,
                origin: [x - self.source.area.offset.x, y - self.source.area.offset.y],
                step: plan.step,
                flags: mat.flags,
                luma_amount: mat.luma_amount,
                saturation: mat.saturation,
                luma_coeff: mat.luma_coeff,
                brightness: mat.brightness,
            };
            push(d, cmd, r.compute_layout, CS, &dm);
            dispatch(0, r.reduce_material, size);
        } else {
            push(d, cmd, r.compute_layout, CS, &down);
            dispatch(0, r.reduce, size);
        }
        if plan.kernel.count > 0 {
            transition(d, cmd, a, store, read);
            transition(d, cmd, b, discard, store);
            let mut kernel = plan.kernel;
            let output = plan.final_sample_rect();
            // Vertical taps stay in the same column. On the scene's power-of-two
            // backing the normalized x coordinate is exactly a texel center. The
            // horizontal pass still *reads* the full halo and produces every row.
            let mut horizontal = size;
            if self.capacity.width.is_power_of_two() {
                kernel.origin[0] = output.offset.x;
                horizontal.width = output.extent.width;
            }
            push(d, cmd, r.compute_layout, CS, &kernel);
            dispatch(1, r.blur, horizontal);
            transition(d, cmd, b, store, read);
            transition(d, cmd, a, read, store);
            kernel.origin = [output.offset.x, output.offset.y];
            kernel.axis = [0, 1];
            push(d, cmd, r.compute_layout, CS, &kernel);
            dispatch(2, r.blur, output.extent);
        }
        Ok(())
    }

    /// Run downsample + separable blur into scratch[0], copy the final ROI texels into
    /// `cache_dst`, transition `cache_dst` to `SHADER_READ_ONLY_OPTIMAL` (fragment stage)
    /// and `target` back to `State::color()`. Does not open a render pass.
    pub(crate) unsafe fn record_compute_and_copy(
        &self,
        cmd: vk::CommandBuffer,
        plan: &Plan,
        source: State,
        target: State,
        cache_dst: vk::Image,
    ) -> Result<()> {
        if cache_dst == vk::Image::null() {
            return Err(Error::Input("null backdrop cache image"));
        }
        self.record_compute(cmd, plan, source, target)?;
        let r = &self.renderer.0;
        let d = &r.objects.d;
        let a = self.scratch[0];
        let alias = self.source.image == self.target.image;
        let read = State::sampled();
        let store = State::storage();
        let src_xfer = State {
            layout: vk::ImageLayout::TRANSFER_SRC_OPTIMAL,
            stage: vk::PipelineStageFlags::TRANSFER,
            access: vk::AccessFlags::TRANSFER_READ,
        };
        let dst_xfer = State {
            layout: vk::ImageLayout::TRANSFER_DST_OPTIMAL,
            stage: vk::PipelineStageFlags::TRANSFER,
            access: vk::AccessFlags::TRANSFER_WRITE,
        };
        let cache_discard = State {
            layout: vk::ImageLayout::UNDEFINED,
            stage: vk::PipelineStageFlags::FRAGMENT_SHADER | vk::PipelineStageFlags::TRANSFER,
            access: vk::AccessFlags::empty(),
        };
        d.cmd_pipeline_barrier(
            cmd,
            store.stage | cache_discard.stage,
            src_xfer.stage,
            vk::DependencyFlags::empty(),
            &[],
            &[],
            &[
                image_barrier(a, store, src_xfer),
                image_barrier(cache_dst, cache_discard, dst_xfer),
            ],
        );
        let copy_rect = if plan.kernel.count > 0 {
            plan.final_sample_rect()
        } else {
            rect(plan.work_extent())
        };
        let sub = vk::ImageSubresourceLayers::default()
            .aspect_mask(vk::ImageAspectFlags::COLOR)
            .layer_count(1);
        let region = vk::ImageCopy::default()
            .src_subresource(sub)
            .dst_subresource(sub)
            .src_offset(vk::Offset3D {
                x: copy_rect.offset.x,
                y: copy_rect.offset.y,
                z: 0,
            })
            .dst_offset(vk::Offset3D {
                x: copy_rect.offset.x,
                y: copy_rect.offset.y,
                z: 0,
            })
            .extent(vk::Extent3D {
                width: copy_rect.extent.width,
                height: copy_rect.extent.height,
                depth: 1,
            });
        d.cmd_copy_image(
            cmd,
            a,
            src_xfer.layout,
            cache_dst,
            dst_xfer.layout,
            &[region],
        );
        let cache_ready = State {
            stage: vk::PipelineStageFlags::FRAGMENT_SHADER,
            ..read
        };
        let target_from = if alias { read } else { target };
        let color = State::color();
        d.cmd_pipeline_barrier(
            cmd,
            dst_xfer.stage | target_from.stage,
            cache_ready.stage | color.stage,
            vk::DependencyFlags::empty(),
            &[],
            &[],
            &[
                image_barrier(cache_dst, dst_xfer, cache_ready),
                image_barrier(self.target.image, target_from, color),
            ],
        );
        Ok(())
    }

    /// # Safety
    /// Record outside a render pass, on the same graphics+compute queue as previous uses.
    /// `source`/`target` describe actual layouts and prior accesses. Leave target in
    /// `State::color()`, a distinct source in `State::sampled()`. Never submit or wait.
    pub unsafe fn record(
        &self,
        cmd: vk::CommandBuffer,
        plan: &Plan,
        source: State,
        target: State,
    ) -> Result<()> {
        self.record_compute(cmd, plan, source, target)?;
        let r = &self.renderer.0;
        let d = &r.objects.d;
        let a = self.scratch[0];
        let alias = self.source.image == self.target.image;
        let read = State::sampled();
        let store = State::storage();
        transition(
            d,
            cmd,
            a,
            store,
            State {
                stage: vk::PipelineStageFlags::FRAGMENT_SHADER,
                ..read
            },
        );
        transition(
            d,
            cmd,
            self.target.image,
            if alias { read } else { target },
            State::color(),
        );
        let area = plan.draw;
        // Typical pixel-snapped bars need neither an attachment load nor an attenuation
        // draw. The two passes are framebuffer-compatible.
        let full = plan.replaces_draw_rect();
        d.cmd_begin_render_pass(
            cmd,
            &vk::RenderPassBeginInfo::default()
                .render_pass(if full { r.replace_pass } else { r.pass })
                .framebuffer(self.framebuffer)
                .render_area(area),
            vk::SubpassContents::INLINE,
        );
        self.renderer.draw_cached_inline(cmd, plan, self.sets[3]);
        d.cmd_end_render_pass(cmd);
        Ok(())
    }
}
