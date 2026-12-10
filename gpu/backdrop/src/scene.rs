// SPDX-License-Identifier: MIT
//! Paint-order compositor for bounded, clipped solid/image quads and in-place backdrops.
//! The caller keeps one `Canvas` per resident Vulkan target and binds sessions' texture views.
use super::cache::{compute_backdrop_key, BackdropCacheStats, BackdropRoiCache, CacheLookup};
use super::vkutil::{push, rect, viewport, Objects};
use super::{Error, Plan, Result, State, Texture};
use ash::{vk, Device};
use std::{
    collections::HashMap,
    sync::{Arc, Mutex},
};

#[repr(C)]
#[derive(Clone, Copy)]
pub struct Quad {
    pub dst: [f32; 4],
    pub mask: [f32; 4],
    pub uv: [f32; 4], // origin + extent
    pub rgba: [f32; 4],
    pub opacity: f32,
    pub radius: f32,
}
#[repr(C)]
struct CopyPush {
    size: [i32; 2],
    origin: [i32; 2],
}
#[repr(C)]
struct VibrantPush {
    row0: [f32; 4],
    row1: [f32; 4],
    row2: [f32; 4],
    row3: [f32; 4],
    bias: [f32; 4],
    uv_xform: [f32; 4],
    mask: [f32; 4],
    params: [f32; 4],
}
const _: () = assert!(std::mem::size_of::<CopyPush>() == 16);
const _: () = assert!(std::mem::size_of::<VibrantPush>() == 128);
impl VibrantPush {
    fn new(area: vk::Rect2D, quad: Quad, m: [f32; 20]) -> Self {
        let ox = f64::from(area.offset.x);
        let oy = f64::from(area.offset.y);
        let step_x = f64::from(quad.uv[2]) / f64::from(quad.dst[2]);
        let step_y = f64::from(quad.uv[3]) / f64::from(quad.dst[3]);
        let base_x = f64::from(quad.uv[0]) + (ox - f64::from(quad.dst[0])) * step_x;
        let base_y = f64::from(quad.uv[1]) + (oy - f64::from(quad.dst[1])) * step_y;
        Self {
            row0: [m[0], m[1], m[2], m[3]],
            row1: [m[5], m[6], m[7], m[8]],
            row2: [m[10], m[11], m[12], m[13]],
            row3: [m[15], m[16], m[17], m[18]],
            bias: [m[4], m[9], m[14], m[19]],
            uv_xform: [base_x as f32, base_y as f32, step_x as f32, step_y as f32],
            mask: quad.mask,
            // A negative opacity selects source-over (quad.rgba[1] == 2) over mix.
            params: [
                area.offset.x as f32,
                area.offset.y as f32,
                if quad.rgba[1] == 2. {
                    -quad.opacity
                } else {
                    quad.opacity
                },
                quad.radius,
            ],
        }
    }
}
pub enum Paint {
    Solid(vk::Rect2D, Quad),
    Image(vk::Rect2D, Quad, u32, vk::ImageView),
    Backdrop(Plan),
    VibrantMask(vk::Rect2D, Quad, u32, vk::ImageView, [f32; 20]),
    BeginClip(vk::Rect2D, Quad, u32, vk::ImageView),
    EndClip,
}
impl Paint {
    pub fn texture_id(&self) -> Option<u32> {
        match self {
            Self::Image(_, _, id, _)
            | Self::BeginClip(_, _, id, _)
            | Self::VibrantMask(_, _, id, _, _) => Some(*id),
            _ => None,
        }
    }
    fn quad_area(&self) -> Option<vk::Rect2D> {
        match self {
            Self::Solid(r, _) | Self::Image(r, ..) | Self::VibrantMask(r, ..) => Some(*r),
            _ => None,
        }
    }
}

fn end(r: vk::Rect2D) -> [i32; 2] {
    [
        r.offset.x + r.extent.width as i32,
        r.offset.y + r.extent.height as i32,
    ]
}
pub(crate) fn intersects(a: vk::Rect2D, b: vk::Rect2D) -> bool {
    let [ax, ay] = end(a);
    let [bx, by] = end(b);
    a.offset.x < bx && b.offset.x < ax && a.offset.y < by && b.offset.y < ay
}
fn union(a: vk::Rect2D, b: vk::Rect2D) -> vk::Rect2D {
    let [ax, ay] = end(a);
    let [bx, by] = end(b);
    let x = a.offset.x.min(b.offset.x);
    let y = a.offset.y.min(b.offset.y);
    vk::Rect2D {
        offset: vk::Offset2D { x, y },
        extent: vk::Extent2D {
            width: (ax.max(bx) - x) as u32,
            height: (ay.max(by) - y) as u32,
        },
    }
}

// Every vibrant shader reads exactly the destination texel it writes (icon UVs only
// address an immutable op10 image). Its base can be captured early iff *none* of
// the intervening quads wrote that texel. Keep paint order, including ordinary quads.
struct VibrantBatch {
    start: usize,
    end: usize,
    height: u32,
}
impl VibrantBatch {
    fn plan(paint: &[Paint], start: usize, max_height: u32) -> Self {
        let mut batch = Self {
            start,
            end: start + 1,
            height: 0,
        };
        for (i, draw) in paint[start..].iter().take(64).enumerate() {
            let Some(area) = draw.quad_area() else { break };
            if matches!(draw, Paint::VibrantMask(..)) {
                if i != 0
                    && (area.extent.height > max_height.saturating_sub(batch.height)
                        || paint[start..start + i]
                            .iter()
                            .any(|d| intersects(d.quad_area().unwrap(), area)))
                {
                    break;
                }
                batch.height += area.extent.height;
            }
            batch.end = start + i + 1;
        }
        batch
    }
}
pub struct Frame {
    pub extent: vk::Extent2D,
    pub paint: Vec<Paint>,
}

impl Frame {
    fn opaque_background(&self) -> Option<[f32; 4]> {
        let Paint::Solid(area, q) = self.paint.first()? else {
            return None;
        };
        (*area == rect(self.extent) && q.radius == 0. && q.opacity == 1. && q.rgba[3] == 1.)
            .then_some(q.rgba)
    }
}

struct TextureEntry {
    set: vk::DescriptorSet,
    gen: u64,
}

pub struct Painter {
    // Cached ROI slots drop before Pipelines/Device.
    roi_cache: Mutex<BackdropRoiCache>,
    textures: HashMap<u32, TextureEntry>,
    free_sets: Vec<vk::DescriptorSet>,
    next_tex_gen: u64,
    pool: vk::DescriptorPool,
    _objects: Objects,
    inner: Arc<Pipelines>,
}
pub(crate) struct Pipelines {
    pub(crate) device: Device,
    pub(crate) memory: vk::PhysicalDeviceMemoryProperties,
    pub(crate) blur: super::Renderer,
    clear: vk::RenderPass,
    load: vk::RenderPass,
    replace: vk::RenderPass,
    layout: vk::PipelineLayout,
    copy_layout: vk::PipelineLayout,
    vibrant_layout: vk::PipelineLayout,
    clip_layout: vk::PipelineLayout,
    set: vk::DescriptorSetLayout,
    copy_set: vk::DescriptorSetLayout,
    sampler: vk::Sampler,
    solid: vk::Pipeline,
    image: vk::Pipeline,
    copy: vk::Pipeline,
    vibrant: vk::Pipeline,
    clip: vk::Pipeline,
    _objects: Objects,
}

impl Painter {
    /// # Safety
    /// Same requirements as `Renderer::new`. Device must outlive painter/canvases.
    pub unsafe fn new(
        d: &Device,
        mem: vk::PhysicalDeviceMemoryProperties,
        fmt: vk::Format,
    ) -> Result<Self> {
        Self::new_with_cache(d, mem, fmt, vk::PipelineCache::null())
    }

    /// # Safety
    /// Same requirements as `new`. `cache` must be `VK_NULL_HANDLE` or a valid pipeline cache
    /// created on `d`.
    pub unsafe fn new_with_cache(
        d: &Device,
        mem: vk::PhysicalDeviceMemoryProperties,
        fmt: vk::Format,
        cache: vk::PipelineCache,
    ) -> Result<Self> {
        let mut o = Objects::new(d);
        let blur = super::Renderer::new_with_cache(d, mem, fmt, cache)?;
        let clear = o.pass(fmt, vk::AttachmentLoadOp::CLEAR)?;
        let load = o.pass(fmt, vk::AttachmentLoadOp::LOAD)?;
        let replace = o.pass(fmt, vk::AttachmentLoadOp::DONT_CARE)?;
        let set = d.create_descriptor_set_layout(
            &vk::DescriptorSetLayoutCreateInfo::default().bindings(&[
                vk::DescriptorSetLayoutBinding::default()
                    .binding(0)
                    .descriptor_count(1)
                    .descriptor_type(super::SAMPLE)
                    .stage_flags(super::FS),
            ]),
            None,
        )?;
        o.own(move |d| d.destroy_descriptor_set_layout(set, None));
        let copy_set = d.create_descriptor_set_layout(
            &vk::DescriptorSetLayoutCreateInfo::default().bindings(&[
                vk::DescriptorSetLayoutBinding::default()
                    .binding(0)
                    .descriptor_count(1)
                    .descriptor_type(super::SAMPLE)
                    .stage_flags(super::CS),
                vk::DescriptorSetLayoutBinding::default()
                    .binding(1)
                    .descriptor_count(1)
                    .descriptor_type(super::STORE)
                    .stage_flags(super::CS),
            ]),
            None,
        )?;
        o.own(move |d| d.destroy_descriptor_set_layout(copy_set, None));
        let layout = o.layout(&[set], super::FS, std::mem::size_of::<Quad>() as u32)?;
        let copy_layout = o.layout(
            &[copy_set],
            super::CS,
            std::mem::size_of::<CopyPush>() as u32,
        )?;
        let vibrant_layout = o.layout(
            &[set, set],
            super::FS,
            std::mem::size_of::<VibrantPush>() as u32,
        )?;
        let clip_layout = o.layout(&[set, set, set], super::FS, 32)?;
        let sampler = d.create_sampler(
            &vk::SamplerCreateInfo::default()
                .min_filter(vk::Filter::LINEAR)
                .mag_filter(vk::Filter::LINEAR)
                .address_mode_u(vk::SamplerAddressMode::CLAMP_TO_EDGE)
                .address_mode_v(vk::SamplerAddressMode::CLAMP_TO_EDGE)
                .address_mode_w(vk::SamplerAddressMode::CLAMP_TO_EDGE),
            None,
        )?;
        o.own(move |d| d.destroy_sampler(sampler, None));
        let mut modules = Objects::new(d);
        let vs = modules.module(shader!("triangle.vert"))?;
        let over = vk::PipelineColorBlendAttachmentState::default()
            .blend_enable(true)
            .src_color_blend_factor(vk::BlendFactor::ONE)
            .dst_color_blend_factor(vk::BlendFactor::ONE_MINUS_SRC_ALPHA)
            .src_alpha_blend_factor(vk::BlendFactor::ONE)
            .dst_alpha_blend_factor(vk::BlendFactor::ONE_MINUS_SRC_ALPHA)
            .color_write_mask(vk::ColorComponentFlags::RGBA);
        let no_blend = vk::PipelineColorBlendAttachmentState::default()
            .color_write_mask(vk::ColorComponentFlags::RGBA);
        let solid = o.graphics(
            layout,
            clear,
            vs,
            modules.module(shader!("solid.frag"))?,
            over,
            cache,
        )?;
        let image = o.graphics(
            layout,
            clear,
            vs,
            modules.module(shader!("image.frag"))?,
            over,
            cache,
        )?;
        let copy_stage = vk::PipelineShaderStageCreateInfo::default()
            .stage(super::CS)
            .module(modules.module(shader!("copy.comp"))?)
            .name(c"main");
        let copy = o.pipeline(d.create_compute_pipelines(
            cache,
            &[vk::ComputePipelineCreateInfo::default()
                .stage(copy_stage)
                .layout(copy_layout)],
            None,
        ))?;
        let vibrant = o.graphics(
            vibrant_layout,
            replace,
            modules.module(shader!("vibrant.vert"))?,
            modules.module(shader!("vibrant.frag"))?,
            no_blend,
            cache,
        )?;
        let clip = o.graphics(
            clip_layout,
            replace,
            vs,
            modules.module(shader!("coverage.frag"))?,
            no_blend,
            cache,
        )?;
        let inner = Arc::new(Pipelines {
            device: d.clone(),
            memory: mem,
            blur,
            clear,
            load,
            replace,
            layout,
            copy_layout,
            vibrant_layout,
            clip_layout,
            set,
            copy_set,
            sampler,
            solid,
            image,
            copy,
            vibrant,
            clip,
            _objects: o,
        });
        let mut storage = Objects::new(d);
        let pool = d.create_descriptor_pool(
            &vk::DescriptorPoolCreateInfo::default()
                .flags(vk::DescriptorPoolCreateFlags::FREE_DESCRIPTOR_SET)
                .max_sets(1024)
                .pool_sizes(&[vk::DescriptorPoolSize {
                    ty: super::SAMPLE,
                    descriptor_count: 1024,
                }]),
            None,
        )?;
        storage.own(move |d| d.destroy_descriptor_pool(pool, None));
        Ok(Self {
            roi_cache: Mutex::new(BackdropRoiCache::new()),
            textures: HashMap::new(),
            free_sets: Vec::new(),
            next_tex_gen: 1,
            pool,
            _objects: storage,
            inner,
        })
    }

    pub fn backdrop_cache_stats(&self) -> BackdropCacheStats {
        self.roi_cache
            .lock()
            .unwrap_or_else(|e| e.into_inner())
            .stats()
    }

    pub fn backdrop_cache_hits(&self) -> u64 {
        self.backdrop_cache_stats().hits
    }

    pub fn backdrop_cache_misses(&self) -> u64 {
        self.backdrop_cache_stats().misses
    }

    /// Discard any backdrop cache entries populated in the most recent frame
    /// (for example if queue submission fails after `Canvas::record` succeeded).
    /// Retains GPU slot storage until in-flight fences retire.
    pub fn discard_last_backdrop_frame(&self) {
        self.roi_cache
            .lock()
            .unwrap_or_else(|e| e.into_inner())
            .discard_last_frame();
    }

    /// # Safety
    /// Handles in `Frame` uniquely identify immutable views until `release`. Views must
    /// remain in SHADER_READ_ONLY_OPTIMAL for fragment reads throughout GPU execution.
    pub unsafe fn prepare(&mut self, frame: &Frame) -> Result<()> {
        let mut pending: Vec<(u32, vk::ImageView)> = Vec::new();
        for draw in &frame.paint {
            if let Paint::Image(_, _, id, view)
            | Paint::VibrantMask(_, _, id, view, _)
            | Paint::BeginClip(_, _, id, view) = draw
            {
                if !self.textures.contains_key(id) && !pending.iter().any(|&(pid, _)| pid == *id) {
                    pending.push((*id, *view));
                }
            }
        }
        if pending.is_empty() {
            return Ok(());
        }
        let p = &self.inner;
        let d = &p.device;
        let need_alloc = pending.len().saturating_sub(self.free_sets.len());
        if need_alloc > 0 {
            let layouts = vec![p.set; need_alloc];
            let allocated = d.allocate_descriptor_sets(
                &vk::DescriptorSetAllocateInfo::default()
                    .descriptor_pool(self.pool)
                    .set_layouts(&layouts),
            )?;
            self.free_sets.extend(allocated);
        }
        let mut sets = Vec::with_capacity(pending.len());
        let mut infos = Vec::with_capacity(pending.len());
        for &(_, view) in &pending {
            let set = self.free_sets.pop().expect("freelist replenished");
            sets.push(set);
            infos.push(
                vk::DescriptorImageInfo::default()
                    .sampler(p.sampler)
                    .image_view(view)
                    .image_layout(super::READ),
            );
        }
        let writes: Vec<_> = sets
            .iter()
            .zip(infos.iter())
            .map(|(&set, info)| {
                vk::WriteDescriptorSet::default()
                    .dst_set(set)
                    .dst_binding(0)
                    .descriptor_type(super::SAMPLE)
                    .image_info(std::slice::from_ref(info))
            })
            .collect();
        d.update_descriptor_sets(&writes, &[]);
        for ((id, _), set) in pending.into_iter().zip(sets) {
            let gen = self.next_tex_gen;
            self.next_tex_gen = self.next_tex_gen.wrapping_add(1);
            self.textures.insert(id, TextureEntry { set, gen });
        }
        Ok(())
    }
    /// # Safety
    /// All submissions referencing `id` have retired.
    pub unsafe fn release(&mut self, id: u32) -> Result<()> {
        if let Some(entry) = self.textures.remove(&id) {
            if self.free_sets.len() < 1024 {
                self.free_sets.push(entry.set);
            } else {
                self.inner
                    .device
                    .free_descriptor_sets(self.pool, &[entry.set])?;
            }
        }
        Ok(())
    }
}

struct SceneCopy {
    regions: Vec<vk::ImageCopy>,
    _objects: Objects,
    extent: vk::Extent2D,
    image: vk::Image,
    copy_set: Option<vk::DescriptorSet>,
    read_set: vk::DescriptorSet,
}
impl SceneCopy {
    unsafe fn new(
        r: &Pipelines,
        target: Texture,
        extent: vk::Extent2D,
        transfer: bool,
    ) -> Result<Self> {
        let d = &r.device;
        let mut o = Objects::new(d);
        let (image, view) = o.image(
            &r.memory,
            extent,
            super::SCRATCH,
            vk::ImageUsageFlags::SAMPLED
                | if transfer {
                    vk::ImageUsageFlags::TRANSFER_DST
                } else {
                    vk::ImageUsageFlags::STORAGE
                },
        )?;
        let counts = [
            vk::DescriptorPoolSize {
                ty: super::SAMPLE,
                descriptor_count: if transfer { 1 } else { 2 },
            },
            vk::DescriptorPoolSize {
                ty: super::STORE,
                descriptor_count: 1,
            },
        ];
        let count = if transfer { 1 } else { 2 };
        let layouts = [r.set, r.copy_set];
        let pool = d.create_descriptor_pool(
            &vk::DescriptorPoolCreateInfo::default()
                .max_sets(count as u32)
                .pool_sizes(&counts[..count]),
            None,
        )?;
        o.own(move |d| d.destroy_descriptor_pool(pool, None));
        let sets = d.allocate_descriptor_sets(
            &vk::DescriptorSetAllocateInfo::default()
                .descriptor_pool(pool)
                .set_layouts(&layouts[..count]),
        )?;
        let read_set = sets[0];
        let copy_set = sets.get(1).copied();
        let read_info = [vk::DescriptorImageInfo::default()
            .sampler(r.sampler)
            .image_view(view)
            .image_layout(super::READ)];
        d.update_descriptor_sets(
            &[vk::WriteDescriptorSet::default()
                .dst_set(read_set)
                .descriptor_type(super::SAMPLE)
                .image_info(&read_info)],
            &[],
        );
        if let Some(copy_set) = copy_set {
            let src_info = [vk::DescriptorImageInfo::default()
                .sampler(r.sampler)
                .image_view(target.view)
                .image_layout(super::READ)];
            let store_info = [vk::DescriptorImageInfo::default()
                .image_view(view)
                .image_layout(vk::ImageLayout::GENERAL)];
            d.update_descriptor_sets(
                &[
                    vk::WriteDescriptorSet::default()
                        .dst_set(copy_set)
                        .dst_binding(0)
                        .descriptor_type(super::SAMPLE)
                        .image_info(&src_info),
                    vk::WriteDescriptorSet::default()
                        .dst_set(copy_set)
                        .dst_binding(1)
                        .descriptor_type(super::STORE)
                        .image_info(&store_info),
                ],
                &[],
            );
        }
        Ok(Self {
            _objects: o,
            regions: Vec::new(),
            extent,
            image,
            copy_set,
            read_set,
        })
    }

    /// Preserve all four premultiplied components at this point in paint order.
    unsafe fn capture(
        &mut self,
        r: &Pipelines,
        cmd: vk::CommandBuffer,
        target: Texture,
        area: vk::Rect2D,
    ) {
        let Some(copy_set) = self.copy_set else {
            self.capture_regions(r, cmd, target, std::iter::once(area));
            return;
        };
        let d = &r.device;
        let read = State::sampled();
        let store = State::storage();
        let discard = State {
            layout: vk::ImageLayout::UNDEFINED,
            stage: vk::PipelineStageFlags::FRAGMENT_SHADER | vk::PipelineStageFlags::COMPUTE_SHADER,
            access: vk::AccessFlags::empty(),
        };
        super::transition(d, cmd, target.image, State::color(), read);
        super::transition(d, cmd, self.image, discard, store);
        d.cmd_bind_pipeline(cmd, vk::PipelineBindPoint::COMPUTE, r.copy);
        d.cmd_bind_descriptor_sets(
            cmd,
            vk::PipelineBindPoint::COMPUTE,
            r.copy_layout,
            0,
            &[copy_set],
            &[],
        );
        let copy = CopyPush {
            size: [area.extent.width as i32, area.extent.height as i32],
            origin: [area.offset.x, area.offset.y],
        };
        push(d, cmd, r.copy_layout, super::CS, &copy);
        d.cmd_dispatch(
            cmd,
            area.extent.width.div_ceil(8),
            area.extent.height.div_ceil(8),
            1,
        );
        super::transition(
            d,
            cmd,
            self.image,
            store,
            State {
                stage: vk::PipelineStageFlags::FRAGMENT_SHADER,
                ..read
            },
        );
        super::transition(d, cmd, target.image, read, State::color());
    }

    // Both helper targets (including the imported RGBA8 AHB) support TRANSFER_SRC.
    // Pack ROIs vertically so widely spaced glyphs cost only their actual texels.
    unsafe fn capture_regions(
        &mut self,
        r: &Pipelines,
        cmd: vk::CommandBuffer,
        target: Texture,
        areas: impl Iterator<Item = vk::Rect2D>,
    ) {
        let mut y = 0;
        let sub = vk::ImageSubresourceLayers::default()
            .aspect_mask(vk::ImageAspectFlags::COLOR)
            .layer_count(1);
        self.regions.clear();
        self.regions.extend(areas.map(|area| {
            let region = vk::ImageCopy::default()
                .src_subresource(sub)
                .dst_subresource(sub)
                .src_offset(vk::Offset3D {
                    x: area.offset.x,
                    y: area.offset.y,
                    z: 0,
                })
                .dst_offset(vk::Offset3D { x: 0, y, z: 0 })
                .extent(vk::Extent3D {
                    width: area.extent.width,
                    height: area.extent.height,
                    depth: 1,
                });
            y += area.extent.height as i32;
            region
        }));
        let src = State {
            layout: vk::ImageLayout::TRANSFER_SRC_OPTIMAL,
            stage: vk::PipelineStageFlags::TRANSFER,
            access: vk::AccessFlags::TRANSFER_READ,
        };
        let dst = State {
            layout: vk::ImageLayout::TRANSFER_DST_OPTIMAL,
            stage: vk::PipelineStageFlags::TRANSFER,
            access: vk::AccessFlags::TRANSFER_WRITE,
        };
        let discard = State {
            layout: vk::ImageLayout::UNDEFINED,
            stage: vk::PipelineStageFlags::FRAGMENT_SHADER | vk::PipelineStageFlags::TRANSFER,
            access: vk::AccessFlags::empty(),
        };
        let d = &r.device;
        let color = State::color();
        let sampled = State {
            stage: vk::PipelineStageFlags::FRAGMENT_SHADER,
            ..State::sampled()
        };
        d.cmd_pipeline_barrier(
            cmd,
            color.stage | discard.stage,
            src.stage,
            vk::DependencyFlags::empty(),
            &[],
            &[],
            &[
                super::image_barrier(target.image, color, src),
                super::image_barrier(self.image, discard, dst),
            ],
        );
        d.cmd_copy_image(
            cmd,
            target.image,
            src.layout,
            self.image,
            dst.layout,
            &self.regions,
        );
        d.cmd_pipeline_barrier(
            cmd,
            dst.stage,
            sampled.stage | color.stage,
            vk::DependencyFlags::empty(),
            &[],
            &[],
            &[
                super::image_barrier(self.image, dst, sampled),
                super::image_barrier(target.image, src, color),
            ],
        );
    }
}

pub struct Canvas {
    // Framebuffer and scratch bindings must drop before pipelines and caller's target view.
    _objects: Objects,
    fb: vk::Framebuffer,
    scratch: Option<super::Binding>,
    current: Option<SceneCopy>,
    clip_bases: Vec<SceneCopy>,
    batches: Vec<VibrantBatch>,
    backdrop_decisions: Vec<(usize, CacheLookup)>,
    prev_backdrop_keys: Vec<(usize, u128)>,
    target: Texture,
    transfer_copy: bool,
    inner: Arc<Pipelines>,
}
impl Canvas {
    /// # Safety
    /// Target is a same-device, 1:1 sampled and color-attachment capable scene image.
    pub unsafe fn new(p: &Painter, target: Texture) -> Result<Self> {
        let mut o = Objects::new(&p.inner.device);
        let fb = o.framebuffer(p.inner.clear, target.view, target.area.extent)?;
        Ok(Self {
            _objects: o,
            fb,
            scratch: None,
            current: None,
            clip_bases: Vec::new(),
            batches: Vec::new(),
            backdrop_decisions: Vec::new(),
            prev_backdrop_keys: Vec::new(),
            target,
            transfer_copy: false,
            inner: p.inner.clone(),
        })
    }
    /// # Safety
    /// As `new`, with an R8G8B8A8_UNORM target image and view (identity swizzle)
    /// whose usage also includes TRANSFER_SRC. Enables bit-preserving batched copies.
    pub unsafe fn new_rgba_transfer(p: &Painter, target: Texture) -> Result<Self> {
        let mut canvas = Self::new(p, target)?;
        canvas.transfer_copy = true;
        Ok(canvas)
    }
    /// # Safety
    /// The caller has retired the slot before any capacity growth. `cmd` is recording
    /// outside a render pass. Acquire target into COLOR_ATTACHMENT_OPTIMAL first.
    pub unsafe fn record(
        &mut self,
        p: &Painter,
        cmd: vk::CommandBuffer,
        frame: &Frame,
    ) -> Result<()> {
        if !Arc::ptr_eq(&p.inner, &self.inner) || self.target.area != rect(frame.extent) {
            return Err(Error::Input("scene target mismatch"));
        }
        let mut needed = vk::Extent2D::default();
        let mut has_backdrops = false;
        let mut current_needed = vk::Extent2D::default();
        let mut clip_sizes = [vk::Extent2D::default(); 4];
        let mut clip_count = 0;
        let mut depth = 0usize;
        for draw in &frame.paint {
            match draw {
                Paint::Backdrop(_) => {
                    has_backdrops = true;
                }
                Paint::Image(_, _, id, _) if !p.textures.contains_key(id) => {
                    return Err(Error::Input("unprepared scene image"))
                }
                Paint::VibrantMask(area, quad, id, _, matrix) => {
                    if !p.textures.contains_key(id) {
                        return Err(Error::Input("unprepared scene image"));
                    }
                    if area.extent.width == 0
                        || area.extent.height == 0
                        || !super::geometry::contains(self.target.area, *area)
                    {
                        return Err(Error::Input("invalid vibrant render area"));
                    }
                    if !(quad.dst[2] > 0. && quad.dst[3] > 0.)
                        || !(0.0..=1.0).contains(&quad.opacity)
                        || !quad.radius.is_finite()
                        || quad.radius < 0.0
                        || !quad
                            .dst
                            .iter()
                            .chain(&quad.mask)
                            .chain(&quad.uv)
                            .chain(matrix)
                            .all(|v| v.is_finite())
                    {
                        return Err(Error::Input("invalid vibrant parameters"));
                    }
                    current_needed.width = current_needed.width.max(area.extent.width);
                    current_needed.height = current_needed.height.max(area.extent.height);
                }
                Paint::BeginClip(area, quad, id, _) => {
                    if depth == 4
                        || !p.textures.contains_key(id)
                        || !(0.0..=1.0).contains(&quad.opacity)
                        || !(quad.dst[2] > 0. && quad.dst[3] > 0.)
                        || !quad.dst.iter().all(|v| v.is_finite())
                        || area.extent.width == 0
                        || area.extent.height == 0
                        || !super::geometry::contains(self.target.area, *area)
                    {
                        return Err(Error::Input("invalid coverage clip"));
                    }
                    clip_count = clip_count.max(depth + 1);
                    let size = &mut clip_sizes[depth];
                    size.width = size.width.max(area.extent.width);
                    size.height = size.height.max(area.extent.height);
                    current_needed.width = current_needed.width.max(size.width);
                    current_needed.height = current_needed.height.max(size.height);
                    depth += 1;
                }
                Paint::EndClip => {
                    depth = depth
                        .checked_sub(1)
                        .ok_or(Error::Input("unmatched clip end"))?
                }
                _ => (),
            }
        }
        if depth != 0 {
            return Err(Error::Input("unterminated clip"));
        }
        // Each live group needs one original; all groups share the after/vibrancy copy.
        let texels = |size: vk::Extent2D| u64::from(size.width) * u64::from(size.height);
        let budget = 16 << 20;
        let originals = clip_sizes[..clip_count]
            .iter()
            .copied()
            .map(texels)
            .sum::<u64>();
        if clip_count != 0 && originals + texels(current_needed) > budget {
            return Err(Error::Input("coverage clip scratch limit"));
        }
        // All frame validation has passed: advance the ROI cache frame counter and
        // resolve cache HIT / MISS decisions before allocating scratch buffers.
        // Newly populated slots stay pending until recording finishes cleanly; any
        // error during allocation or command-buffer recording rolls them back so no
        // later frame can sample uninitialized or stale GPU memory.
        struct PendingRollbackGuard<'a> {
            cache: &'a Mutex<BackdropRoiCache>,
            committed: bool,
        }
        impl Drop for PendingRollbackGuard<'_> {
            fn drop(&mut self) {
                if !self.committed {
                    self.cache
                        .lock()
                        .unwrap_or_else(|e| e.into_inner())
                        .discard_pending();
                }
            }
        }
        let mut pending_guard = PendingRollbackGuard {
            cache: &p.roi_cache,
            committed: false,
        };
        self.backdrop_decisions.clear();
        self.prev_backdrop_keys.clear();
        {
            let mut cache = p.roi_cache.lock().unwrap_or_else(|e| e.into_inner());
            cache.begin_frame();
            if has_backdrops {
                for (idx, draw) in frame.paint.iter().enumerate() {
                    if let Paint::Backdrop(plan) = draw {
                        let key = compute_backdrop_key(
                            &frame.paint,
                            idx,
                            plan,
                            &self.prev_backdrop_keys,
                            |id| p.textures.get(&id).map_or(0, |t| t.gen),
                        );
                        self.prev_backdrop_keys.push((idx, key));
                        let decision = cache.lookup_or_allocate(
                            &self.inner,
                            key,
                            plan.work_extent(),
                        )?;
                        if !matches!(decision, CacheLookup::Hit { .. }) {
                            let s = plan.work_extent();
                            needed.width = needed.width.max(s.width);
                            needed.height = needed.height.max(s.height);
                        }
                        self.backdrop_decisions.push((idx, decision));
                    }
                }
            }
        }
        self.batches.clear();
        if self.transfer_copy && current_needed.width != 0 {
            // 4096 is supported on every Vulkan graphics device. A taller individual
            // mask still works as a singleton. Never reject a scene to enable batching.
            let max_h = ((budget - originals) / u64::from(current_needed.width)).min(4096) as u32;
            let mut i = 0;
            while i < frame.paint.len() {
                if matches!(frame.paint[i], Paint::VibrantMask(..)) {
                    let batch = VibrantBatch::plan(&frame.paint, i, max_h);
                    current_needed.height = current_needed.height.max(batch.height);
                    i = batch.end;
                    self.batches.push(batch);
                } else {
                    i += 1;
                }
            }
        }
        // Keep clip and atlas allocations across small resizes and alternating scenes.
        // Near the existing scratch cap evict unused depths and use exact extents.
        let capacity = |want: vk::Extent2D, old: Option<&SceneCopy>| {
            // After a large temporary panel, keep at most 1 MiB of idle RGBA8
            // backing per scratch image instead of pinning it in every AHB slot.
            let old = old
                .map(|s| s.extent)
                .filter(|&s| texels(s) <= (256 << 10).max(4 * texels(want)))
                .unwrap_or_default();
            let grow = |n: u32, previous: u32| {
                if n <= previous {
                    previous
                } else {
                    n.next_power_of_two()
                }
            };
            vk::Extent2D {
                width: grow(want.width, old.width),
                height: grow(want.height, old.height),
            }
        };
        let cached_current = capacity(current_needed, self.current.as_ref());
        let mut cached_bases = clip_sizes;
        let mut cached_count = 0;
        let mut cached_texels = texels(cached_current);
        for (i, size) in cached_bases[..clip_count.max(self.clip_bases.len())]
            .iter_mut()
            .enumerate()
        {
            *size = capacity(*size, self.clip_bases.get(i));
            if size.width == 0 {
                break;
            }
            cached_texels += texels(*size);
            cached_count += 1;
        }
        if cached_texels <= budget {
            current_needed = cached_current;
            clip_sizes = cached_bases;
            clip_count = cached_count;
        }
        self.clip_bases.truncate(clip_count);
        for (i, size) in clip_sizes.into_iter().take(clip_count).enumerate() {
            if self.clip_bases.get(i).is_some_and(|s| s.extent == size) {
                continue;
            }
            let copy = SceneCopy::new(&self.inner, self.target, size, self.transfer_copy)?;
            if i == self.clip_bases.len() {
                self.clip_bases.push(copy);
            } else {
                self.clip_bases[i] = copy;
            }
        }
        if needed.width > 0 && !self.scratch.as_ref().is_some_and(|s| s.covers_work(needed)) {
            // This slot is retired. Release both old images before allocating their
            // replacements, using only this frame's aspect ratio and requirements.
            self.scratch = None;
            // Power-of-two backing sizes give normalized sampler coordinates an exact
            // binary scale, so adding another effect cannot change the first effect's
            // 8-bit rounding when the shared scratch grows. Also amortizes small resizes.
            needed.width = needed.width.next_power_of_two();
            needed.height = needed.height.next_power_of_two();
            self.scratch = Some(super::Binding::new(
                &self.inner.blur,
                self.target,
                self.target,
                needed,
            )?);
        }
        if current_needed.width == 0 {
            if self
                .current
                .as_ref()
                .is_some_and(|s| texels(s.extent) > (256 << 10))
            {
                self.current = None;
            }
        } else if !self
            .current
            .as_ref()
            .is_some_and(|s| s.extent == current_needed)
        {
            self.current = Some(SceneCopy::new(
                &self.inner,
                self.target,
                current_needed,
                self.transfer_copy,
            )?);
        }
        let r = &self.inner;
        let d = &r.device;
        let background = frame.opaque_background();
        let clear_color = background.unwrap_or([0.; 4]);
        let start = |pass, area| {
            // Direct library callers can supply regular quads extending past an
            // edge. LOAD may cover the whole framebuffer, never a larger renderArea.
            let area = if super::geometry::contains(self.target.area, area) {
                area
            } else {
                self.target.area
            };
            d.cmd_begin_render_pass(
                cmd,
                &vk::RenderPassBeginInfo::default()
                    .framebuffer(self.fb)
                    .render_pass(pass)
                    .render_area(area)
                    .clear_values(&[vk::ClearValue {
                        color: vk::ClearColorValue {
                            float32: clear_color,
                        },
                    }]),
                vk::SubpassContents::INLINE,
            );
        };
        // Accumulate adjacent solids/textures/cached-backdrops in a single render pass;
        // uncached backdrop and vibrant-mask records end only this batch. The next batch
        // LOADs the result.
        start(r.clear, self.target.area);
        let mut open = true;
        let mut open_area = self.target.area;
        let mut groups = [None; 4];
        let mut batches = self.batches.iter().peekable();
        let backdrop_decisions = &self.backdrop_decisions;
        let mut decision_cursor = 0usize;
        let is_hit_backdrop = |idx: usize| -> bool {
            backdrop_decisions
                .binary_search_by_key(&idx, |&(k, _)| k)
                .ok()
                .is_some_and(|pos| matches!(backdrop_decisions[pos].1, CacheLookup::Hit { .. }))
        };
        let coalesce_area = |start_idx: usize| -> vk::Rect2D {
            frame.paint[start_idx..]
                .iter()
                .enumerate()
                .map_while(|(off, draw)| {
                    let idx = start_idx + off;
                    match draw {
                        Paint::Solid(area, _) | Paint::Image(area, ..) => Some(*area),
                        Paint::Backdrop(plan) if is_hit_backdrop(idx) => Some(plan.draw_rect()),
                        _ => None,
                    }
                })
                .reduce(union)
                .unwrap()
        };
        // A replacing blur that is the first draw and covers the whole in-bounds render
        // area defines every pixel before any following blended draw; LOAD buys nothing.
        let replaces_area = |plan: &Plan, area: vk::Rect2D| {
            area == plan.draw_rect()
                && super::geometry::contains(self.target.area, area)
                && plan.replaces_draw_rect()
        };
        let mut batch_end = 0;
        let mut atlas_y = 0;
        let mut bound = vk::Pipeline::null();
        // Nine-slice and tiled layers can issue adjacent image draws with new
        // destination/UV constants but the same sampled texture.
        let mut bound_image = None;
        let bind = |bound: &mut vk::Pipeline, pipeline| {
            if *bound != pipeline {
                d.cmd_bind_pipeline(cmd, vk::PipelineBindPoint::GRAPHICS, pipeline);
                *bound = pipeline;
            }
        };
        for (i, draw) in frame
            .paint
            .iter()
            .enumerate()
            .skip(usize::from(background.is_some()))
        {
            if open && i == batch_end && batch_end != 0 {
                d.cmd_end_render_pass(cmd);
                open = false;
            }
            if batches.peek().is_some_and(|b| b.start == i) {
                let batch = batches.next().unwrap();
                let draws = &frame.paint[batch.start..batch.end];
                if open {
                    d.cmd_end_render_pass(cmd);
                }
                self.current.as_mut().unwrap().capture_regions(
                    r,
                    cmd,
                    self.target,
                    draws.iter().filter_map(|draw| match draw {
                        Paint::VibrantMask(area, ..) => Some(*area),
                        _ => None,
                    }),
                );
                // LOAD preserves the untouched holes between disjoint scissor rectangles.
                let area = draws
                    .iter()
                    .filter_map(Paint::quad_area)
                    .reduce(union)
                    .unwrap();
                start(if draws.len() == 1 { r.replace } else { r.load }, area);
                open = true;
                open_area = area;
                batch_end = batch.end;
                atlas_y = 0;
            }
            if let Paint::BeginClip(area, quad, id, _) = draw {
                if open {
                    d.cmd_end_render_pass(cmd);
                    open = false;
                }
                self.clip_bases[depth].capture(r, cmd, self.target, *area);
                groups[depth] = Some((*area, quad, *id));
                depth += 1;
                continue;
            }
            if let Paint::EndClip = draw {
                if open {
                    d.cmd_end_render_pass(cmd);
                    open = false;
                }
                depth -= 1;
                let (area, quad, id) = groups[depth].take().unwrap();
                let before = &self.clip_bases[depth];
                let after = self.current.as_mut().unwrap();
                after.capture(r, cmd, self.target, area);
                start(r.replace, area);
                viewport(d, cmd, area);
                let params = [
                    quad.dst,
                    [
                        area.offset.x as f32,
                        area.offset.y as f32,
                        quad.opacity,
                        if quad.uv[2] < 0. { 1. } else { 0. },
                    ],
                ];
                push(d, cmd, r.clip_layout, super::FS, &params);
                d.cmd_bind_descriptor_sets(
                    cmd,
                    vk::PipelineBindPoint::GRAPHICS,
                    r.clip_layout,
                    0,
                    &[p.textures[&id].set, before.read_set, after.read_set],
                    &[],
                );
                bind(&mut bound, r.clip);
                bound_image = None;
                d.cmd_draw(cmd, 3, 1, 0, 0);
                d.cmd_end_render_pass(cmd);
                continue;
            }
            if let Paint::Backdrop(plan) = draw {
                let (dec_idx, decision) = &backdrop_decisions[decision_cursor];
                debug_assert_eq!(*dec_idx, i);
                decision_cursor += 1;
                match *decision {
                    CacheLookup::Hit { read_set } => {
                        // TBDR GMEM coalescing: keep the active render pass open when it
                        // already covers `plan.draw_rect()` (zero compute, zero barriers,
                        // zero GMEM store/load flush).
                        if !open || !super::geometry::contains(open_area, plan.draw_rect()) {
                            if open {
                                d.cmd_end_render_pass(cmd);
                            }
                            super::transition(
                                d,
                                cmd,
                                self.target.image,
                                State::color(),
                                State::color(),
                            );
                            let area = coalesce_area(i);
                            let pass = if replaces_area(plan, area) {
                                r.replace
                            } else {
                                r.load
                            };
                            start(pass, area);
                            open = true;
                            open_area = area;
                        }
                        r.blur.draw_cached_inline(cmd, plan, read_set);
                    }
                    CacheLookup::MissPopulate { image, read_set } => {
                        if open {
                            d.cmd_end_render_pass(cmd);
                        }
                        self.scratch.as_ref().unwrap().record_compute_and_copy(
                            cmd,
                            plan,
                            State::color(),
                            State::color(),
                            image,
                        )?;
                        let mut area = plan.draw_rect();
                        if i + 1 < frame.paint.len() {
                            for (off, next) in frame.paint[i + 1..].iter().enumerate() {
                                let next_idx = i + 1 + off;
                                match next {
                                    Paint::Solid(a, _) | Paint::Image(a, ..) => {
                                        area = union(area, *a);
                                    }
                                    Paint::Backdrop(next_plan) if is_hit_backdrop(next_idx) => {
                                        area = union(area, next_plan.draw_rect());
                                    }
                                    _ => break,
                                }
                            }
                        }
                        let pass = if replaces_area(plan, area) {
                            r.replace
                        } else {
                            r.load
                        };
                        start(pass, area);
                        open = true;
                        open_area = area;
                        r.blur.draw_cached_inline(cmd, plan, read_set);
                    }
                    CacheLookup::MissUncached => {
                        if open {
                            d.cmd_end_render_pass(cmd);
                            open = false;
                        }
                        self.scratch.as_ref().unwrap().record(
                            cmd,
                            plan,
                            State::color(),
                            State::color(),
                        )?;
                    }
                }
                bound = vk::Pipeline::null(); // blur recorded its own graphics pipeline
                bound_image = None;
                continue;
            }
            if let Paint::VibrantMask(area, quad, id, _, matrix) = draw {
                let v = self.current.as_mut().unwrap();
                if !self.transfer_copy {
                    if open {
                        d.cmd_end_render_pass(cmd);
                    }
                    v.capture(r, cmd, self.target, *area);
                    start(r.replace, *area);
                    open = true;
                    open_area = *area;
                    batch_end = i + 1;
                    atlas_y = 0;
                }
                viewport(d, cmd, *area);
                let vibrant = VibrantPush::new(*area, *quad, *matrix);
                push(d, cmd, r.vibrant_layout, super::FS, &vibrant);
                d.cmd_bind_descriptor_sets(
                    cmd,
                    vk::PipelineBindPoint::GRAPHICS,
                    r.vibrant_layout,
                    0,
                    &[p.textures[id].set, v.read_set],
                    &[],
                );
                bind(&mut bound, r.vibrant);
                bound_image = None;
                d.cmd_draw(cmd, 3, 1, 0, atlas_y);
                atlas_y += area.extent.height;
                continue;
            }
            if !open {
                super::transition(d, cmd, self.target.image, State::color(), State::color());
                let area = coalesce_area(i);
                start(r.load, area);
                open = true;
                open_area = area;
            }
            let (area, quad, pipeline) = match draw {
                Paint::Image(area, quad, id, _) => {
                    if bound_image != Some(*id) {
                        d.cmd_bind_descriptor_sets(
                            cmd,
                            vk::PipelineBindPoint::GRAPHICS,
                            r.layout,
                            0,
                            &[p.textures[id].set],
                            &[],
                        );
                        bound_image = Some(*id);
                    }
                    (area, quad, r.image)
                }
                Paint::Solid(area, quad) => (area, quad, r.solid),
                Paint::Backdrop(_)
                | Paint::VibrantMask(..)
                | Paint::BeginClip(..)
                | Paint::EndClip => unreachable!(),
            };
            viewport(d, cmd, *area);
            push(d, cmd, r.layout, super::FS, quad);
            bind(&mut bound, pipeline);
            d.cmd_draw(cmd, 3, 1, 0, 0);
        }
        if open {
            d.cmd_end_render_pass(cmd);
        }
        p.roi_cache
            .lock()
            .unwrap_or_else(|e| e.into_inner())
            .commit_pending();
        pending_guard.committed = true;
        Ok(())
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn clear_fold_requires_first_unclipped_opaque_solid() {
        let extent = vk::Extent2D {
            width: 5,
            height: 7,
        };
        let full = rect(extent);
        let solid = Quad {
            dst: [0., 0., 5., 7.],
            mask: [0.; 4],
            uv: [0.; 4],
            rgba: [0.2, 0.4, 0.6, 1.],
            opacity: 1.,
            radius: 0.,
        };
        let background = |first| {
            Frame {
                extent,
                paint: vec![first, Paint::Solid(full, solid)],
            }
            .opaque_background()
        };
        assert_eq!(background(Paint::Solid(full, solid)), Some(solid.rgba));
        assert_eq!(
            background(Paint::Solid(
                rect(vk::Extent2D { width: 4, ..extent }),
                solid
            )),
            None
        );
        assert_eq!(
            background(Paint::Solid(
                full,
                Quad {
                    opacity: 0.5,
                    ..solid
                }
            )),
            None
        );
        assert_eq!(
            background(Paint::Solid(
                full,
                Quad {
                    rgba: [0.5; 4],
                    ..solid
                }
            )),
            None
        );
        assert_eq!(
            background(Paint::Solid(
                full,
                Quad {
                    radius: 1.,
                    ..solid
                }
            )),
            None
        );
        assert_eq!(
            background(Paint::BeginClip(full, solid, 1, vk::ImageView::null())),
            None
        );
    }

    #[test]
    fn batch_uses_disjoint_pixel_scissors_in_paint_order() {
        let quad = Quad {
            dst: [0.; 4],
            mask: [0.; 4],
            uv: [0.; 4],
            rgba: [0.; 4],
            opacity: 1.,
            radius: 0.,
        };
        let area = |x| vk::Rect2D {
            offset: vk::Offset2D { x, y: 1 },
            extent: vk::Extent2D {
                width: 10,
                height: 8,
            },
        };
        let icon = |x| Paint::VibrantMask(area(x), quad, 1, vk::ImageView::null(), [0.; 20]);
        let mut icons: Vec<_> = (0..11).map(|i| icon(10 * i)).collect();
        icons.push(icon(9)); // touches the first two, not the most recent
        let batch = VibrantBatch::plan(&icons, 0, 4096);
        assert_eq!((batch.end, batch.height), (11, 88));
        assert_eq!(VibrantBatch::plan(&icons, 0, 16).end, 2);
        let draws = [icon(0), Paint::Solid(area(40), quad), icon(10), icon(45)];
        assert_eq!(VibrantBatch::plan(&draws, 0, 4096).end, 3);
    }

    #[test]
    fn vibrant_push_uv_mapping_matches_image_shader() {
        let area = vk::Rect2D {
            offset: vk::Offset2D { x: 14, y: 22 },
            extent: vk::Extent2D {
                width: 20,
                height: 15,
            },
        };
        let quad = Quad {
            dst: [-1000.5, 10.25, 1050.0, 40.0],
            mask: [12.0, 20.0, 24.0, 18.0],
            uv: [0.25, 0.125, 0.5, 0.75],
            rgba: [0.; 4],
            opacity: 0.75,
            radius: 6.0,
        };
        let mut matrix = [0.0f32; 20];
        for (i, slot) in matrix.iter_mut().enumerate() {
            *slot = (i + 1) as f32;
        }
        let push = VibrantPush::new(area, quad, matrix);
        assert_eq!(push.row0, [1.0, 2.0, 3.0, 4.0]);
        assert_eq!(push.row1, [6.0, 7.0, 8.0, 9.0]);
        assert_eq!(push.row2, [11.0, 12.0, 13.0, 14.0]);
        assert_eq!(push.row3, [16.0, 17.0, 18.0, 19.0]);
        assert_eq!(push.bias, [5.0, 10.0, 15.0, 20.0]);
        assert_eq!(push.params, [14.0, 22.0, 0.75, 6.0]);
        for (px, py) in [(14.5f64, 22.5f64), (33.5, 36.5), (21.5, 29.5)] {
            let expected_u = f64::from(quad.uv[0])
                + ((px - f64::from(quad.dst[0])) / f64::from(quad.dst[2])) * f64::from(quad.uv[2]);
            let expected_v = f64::from(quad.uv[1])
                + ((py - f64::from(quad.dst[1])) / f64::from(quad.dst[3])) * f64::from(quad.uv[3]);
            let actual_u = f64::from(push.uv_xform[0])
                + (px - f64::from(push.params[0])) * f64::from(push.uv_xform[2]);
            let actual_v = f64::from(push.uv_xform[1])
                + (py - f64::from(push.params[1])) * f64::from(push.uv_xform[3]);
            assert!(
                (actual_u - expected_u).abs() < 1e-6,
                "{actual_u} vs {expected_u}"
            );
            assert!(
                (actual_v - expected_v).abs() < 1e-6,
                "{actual_v} vs {expected_v}"
            );
        }
    }
}
