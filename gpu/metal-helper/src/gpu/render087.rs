use super::images087::{Image087, GENERAL};
use super::*;
use crate::wire087::{Raster, Render};

#[derive(Hash, PartialEq, Eq, Clone, Copy)]
pub(super) struct VariantKey {
    raster: Raster,
    primitive: u32,
    resolve: bool,
    /// Pass color formats by slot (0 = unused); the trimmed length is the subpass color count.
    colors: [u32; 8],
}
pub(super) struct Variant {
    handle: vk::Pipeline,
    _objects: Scope,
}
fn stencil(
    [enabled, compare, fail, depth_fail, pass, read, write]: [u32; 7],
) -> vk::StencilOpState {
    if enabled == 0 {
        return vk::StencilOpState::default().compare_op(vk::CompareOp::ALWAYS);
    }
    // Both enums have identical values in Metal and Vulkan; checked in the wire decoder.
    vk::StencilOpState::default()
        .compare_op(vk::CompareOp::from_raw(compare as i32))
        .fail_op(vk::StencilOp::from_raw(fail as i32))
        .depth_fail_op(vk::StencilOp::from_raw(depth_fail as i32))
        .pass_op(vk::StencilOp::from_raw(pass as i32))
        .compare_mask(read)
        .write_mask(write)
}
fn load(n: u32) -> vk::AttachmentLoadOp {
    [
        vk::AttachmentLoadOp::DONT_CARE,
        vk::AttachmentLoadOp::LOAD,
        vk::AttachmentLoadOp::CLEAR,
    ][n as usize]
}
fn store(n: u32) -> vk::AttachmentStoreOp {
    if n & 1 != 0 {
        vk::AttachmentStoreOp::STORE
    } else {
        vk::AttachmentStoreOp::DONT_CARE
    }
}
fn attachment(image: &Image087) -> vk::AttachmentDescription {
    vk::AttachmentDescription::default()
        .format(image.format)
        .samples(image.samples)
        .initial_layout(GENERAL)
        .final_layout(GENERAL)
        .load_op(load(0))
        .store_op(store(0))
        .stencil_load_op(load(0))
        .stencil_store_op(store(0))
}
impl Gpu {
    unsafe fn variant087(
        &self,
        p: &Pipeline,
        key: VariantKey,
        pass: vk::RenderPass,
    ) -> Result<Rc<Variant>> {
        let mut variants = p.variants.borrow_mut();
        if let Some(v) = variants.get(&key) {
            return Ok(v.clone());
        }
        let [_, depth, stencil_fmt, samples] = p.targets.ok_or("expected resident pipeline")?;
        let raster = key.raster;
        if raster.fill != 0 && !self.line_fill {
            return Err("line fill unsupported".into());
        }
        let stages: Vec<_> = p
            .program
            .modules
            .iter()
            .zip(&p.modules)
            .map(|(m, &h)| {
                vk::PipelineShaderStageCreateInfo::default()
                    .module(h)
                    .name(&m.name)
                    .stage(m.stage.flags())
            })
            .collect();
        let topology = match key.primitive {
            // Vulkan requires the vertex shader to write PointSize. Only admit an
            // explicit point-size output from the selected compiler interface.
            0 if p
                .program
                .modules
                .iter()
                .any(|m| m.stage == crate::Stage::Vertex && m.writes_point_size()) =>
            {
                vk::PrimitiveTopology::POINT_LIST
            }
            0 => return Err("point list requires a point-size vertex output".into()),
            1 => vk::PrimitiveTopology::LINE_LIST,
            2 => vk::PrimitiveTopology::LINE_STRIP,
            3 => vk::PrimitiveTopology::TRIANGLE_LIST,
            _ => vk::PrimitiveTopology::TRIANGLE_STRIP,
        };
        let ia = vk::PipelineInputAssemblyStateCreateInfo::default().topology(topology);
        let mut divisors = vk::PipelineVertexInputDivisorStateCreateInfoKHR::default();
        let vi = p.program.vertex_input.state(&mut divisors);
        let viewport = vk::PipelineViewportStateCreateInfo::default()
            .viewport_count(1)
            .scissor_count(1);
        let rs = vk::PipelineRasterizationStateCreateInfo::default()
            .line_width(1.)
            .cull_mode(vk::CullModeFlags::from_raw(raster.cull))
            .front_face(if raster.winding == 0 {
                vk::FrontFace::CLOCKWISE
            } else {
                vk::FrontFace::COUNTER_CLOCKWISE
            })
            .polygon_mode(if raster.fill == 0 {
                vk::PolygonMode::FILL
            } else {
                vk::PolygonMode::LINE
            });
        let ms = vk::PipelineMultisampleStateCreateInfo::default()
            .rasterization_samples(vk::SampleCountFlags::from_raw(samples));
        let ds = vk::PipelineDepthStencilStateCreateInfo::default()
            .depth_test_enable(depth != 0 && (raster.compare != 7 || raster.write))
            .depth_write_enable(depth != 0 && raster.write)
            .depth_compare_op(vk::CompareOp::from_raw(raster.compare as i32))
            .stencil_test_enable(stencil_fmt != 0 && raster.faces.iter().any(|f| f[0] != 0))
            .front(stencil(raster.faces[0]))
            .back(stencil(raster.faces[1]));
        // Pass slots without a pipeline format keep their contents (Vulkan would leave
        // an unwritten output undefined).
        let count = 8 - key.colors.iter().rev().take_while(|&&f| f == 0).count();
        let attachments: Vec<_> = (0..count)
            .map(|i| {
                if key.colors[i] != 0 && p.colors[i] != 0 {
                    p.blends[i]
                } else {
                    vk::PipelineColorBlendAttachmentState::default()
                }
            })
            .collect();
        let blend = vk::PipelineColorBlendStateCreateInfo::default().attachments(&attachments);
        let dynamic = vk::PipelineDynamicStateCreateInfo::default().dynamic_states(&[
            vk::DynamicState::VIEWPORT,
            vk::DynamicState::SCISSOR,
            vk::DynamicState::BLEND_CONSTANTS,
            vk::DynamicState::STENCIL_REFERENCE,
        ]);
        let info = vk::GraphicsPipelineCreateInfo::default()
            .stages(&stages)
            .vertex_input_state(&vi)
            .input_assembly_state(&ia)
            .viewport_state(&viewport)
            .rasterization_state(&rs)
            .multisample_state(&ms)
            .depth_stencil_state(&ds)
            .color_blend_state(&blend)
            .dynamic_state(&dynamic)
            .layout(p.layout)
            .render_pass(pass);
        let handle = self
            .device
            .create_graphics_pipelines(self.pipelines.handle, &[info], None)
            .map_err(|(partial, e)| {
                for h in partial {
                    self.device.destroy_pipeline(h, None);
                }
                e
            })?[0];
        let mut objects = Scope::new(&self.device);
        objects.own(move |d| d.destroy_pipeline(handle, None));
        let v = Rc::new(Variant {
            handle,
            _objects: objects,
        });
        if variants.len() >= 64 {
            variants.retain(|_, v| Rc::strong_count(v) > 1);
        }
        if variants.len() < 64 {
            variants.insert(key, v.clone());
        }
        self.pipelines.dirty.set(true);
        Ok(v)
    }
    pub fn render087(
        &self,
        p: &Render,
        psos: &HashMap<u32, Rc<Pipeline>>,
        resources: &HashMap<u32, Resource>,
    ) -> Result<()> {
        let (depth, stencil) = (p.depth_ref, p.stencil_ref);
        let [dl, ds, sl, ss] = p.ds_actions;
        if p.w > self.limits.max_framebuffer_width
            || p.h > self.limits.max_framebuffer_height
            || p.colors.len() > self.limits.max_color_attachments as usize
            || p.colors[0].image[0] == 0
            || p.colors.iter().any(|t| {
                t.load > 2 || t.store > 3 || (t.store >= 2) != (t.resolve[0] != 0)
            })
            || dl > 2
            || ds > 1
            || sl > 2
            || ss > 1
            || (depth[0] == 0 && (dl != 0 || ds != 0))
            || (stencil[0] == 0 && (sl != 0 || ss != 0))
            || (depth[0] != 0 && stencil[0] != 0 && depth != stencil)
            || p
                .colors
                .iter()
                .flat_map(|t| [t.image, t.resolve])
                .chain([depth, stencil])
                .any(|r| r[0] == 0 && r != [0; 3])
        {
            return Err("invalid attachment references/load/store".into());
        }
        let get = |r, role, load, store| -> Result<&Image087> {
            let i = Image087::get(resources, r)?;
            if i.size(r[1]) != [p.w, p.h]
                || i.usage & role == 0
                || (i.storage == 3 && (load == 1 || store & 1 != 0))
            {
                return Err("attachment extent, usage or memoryless action mismatch".into());
            }
            Ok(i)
        };
        let c = get(p.colors[0].image, 2, p.colors[0].load, p.colors[0].store)?;
        let mut targets = [c.metal, 0, 0, c.samples.as_raw()];
        let mut formats = [0u32; 8];
        let mut desc = vec![];
        let mut images = vec![];
        let mut clears = vec![];
        let unused = vk::AttachmentReference::default()
            .attachment(vk::ATTACHMENT_UNUSED)
            .layout(vk::ImageLayout::UNDEFINED);
        let mut color_refs = vec![unused; p.colors.len()];
        let mut resolve_refs = vec![unused; p.colors.len()];
        for (slot, t) in p.colors.iter().enumerate() {
            if t.image[0] == 0 {
                continue;
            }
            let i = get(t.image, 2, t.load, t.store)?;
            if i.samples != c.samples
                || p.colors[..slot]
                    .iter()
                    .flat_map(|u| [u.image, u.resolve])
                    .any(|r| r == t.image)
            {
                return Err("incompatible or aliased color attachment".into());
            }
            formats[slot] = i.metal;
            color_refs[slot] = vk::AttachmentReference::default()
                .attachment(desc.len() as u32)
                .layout(COLOR);
            desc.push(attachment(i).load_op(load(t.load)).store_op(store(t.store)));
            images.push((i, t.image));
            clears.push(vk::ClearValue {
                color: vk::ClearColorValue { float32: t.clear },
            });
        }
        let resolving = p.colors.iter().any(|t| t.resolve[0] != 0);
        for (slot, t) in p.colors.iter().enumerate() {
            if t.resolve[0] == 0 {
                continue;
            }
            let src = Image087::get(resources, t.image)?;
            let dst = get(t.resolve, 2, 0, 1)?;
            if src.samples != vk::SampleCountFlags::TYPE_4
                || dst.samples != vk::SampleCountFlags::TYPE_1
                || dst.format != src.format
                || images.iter().any(|(_, r)| *r == t.resolve)
            {
                return Err("invalid multisample resolve".into());
            }
            resolve_refs[slot] = vk::AttachmentReference::default()
                .attachment(desc.len() as u32)
                .layout(COLOR);
            desc.push(attachment(dst).store_op(store(1)));
            images.push((dst, t.resolve));
            clears.push(vk::ClearValue::default());
        }
        let mut sub = vk::SubpassDescription::default()
            .pipeline_bind_point(GRAPHICS)
            .color_attachments(&color_refs);
        if resolving {
            sub = sub.resolve_attachments(&resolve_refs);
        }
        let ds_ref = vk::AttachmentReference::default()
            .attachment(desc.len() as u32)
            .layout(vk::ImageLayout::DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
        if depth[0] != 0 || stencil[0] != 0 {
            let r = if depth[0] != 0 { depth } else { stencil };
            let i = Image087::get(resources, r)?;
            if depth[0] != 0 {
                get(depth, 4, dl, ds)?;
                targets[1] = i.metal;
            }
            if stencil[0] != 0 {
                get(stencil, 4, sl, ss)?;
                targets[2] = i.metal;
            }
            if i.samples != c.samples
                || (depth[0] != 0 && !i.aspect.contains(vk::ImageAspectFlags::DEPTH))
                || (stencil[0] != 0 && !i.aspect.contains(vk::ImageAspectFlags::STENCIL))
            {
                return Err("incompatible depth/stencil attachment".into());
            }
            // Preserve a packed aspect not addressed by this encoder.
            let preserve_depth = depth[0] == 0 && i.storage != 3;
            let preserve_stencil = stencil[0] == 0 && i.storage != 3;
            desc.push(
                attachment(i)
                    .load_op(load(if preserve_depth { 1 } else { dl }))
                    .store_op(store(if preserve_depth { 1 } else { ds }))
                    .stencil_load_op(load(if preserve_stencil { 1 } else { sl }))
                    .stencil_store_op(store(if preserve_stencil { 1 } else { ss })),
            );
            images.push((i, r));
            clears.push(vk::ClearValue {
                depth_stencil: vk::ClearDepthStencilValue {
                    depth: p.depth,
                    stencil: p.stencil,
                },
            });
            sub = sub.depth_stencil_attachment(&ds_ref);
        }
        unsafe {
            let d = &self.device;
            let mut s = Scope::new(d);
            // Let tile renderers use attachment-optimal layouts within the pass.
            // Explicit dependencies cover the implicit transitions to/from GENERAL.
            let stages = vk::PipelineStageFlags::COLOR_ATTACHMENT_OUTPUT
                | vk::PipelineStageFlags::EARLY_FRAGMENT_TESTS
                | vk::PipelineStageFlags::LATE_FRAGMENT_TESTS;
            let access = vk::AccessFlags::COLOR_ATTACHMENT_READ
                | vk::AccessFlags::COLOR_ATTACHMENT_WRITE
                | vk::AccessFlags::DEPTH_STENCIL_ATTACHMENT_READ
                | vk::AccessFlags::DEPTH_STENCIL_ATTACHMENT_WRITE;
            let dependencies = [
                vk::SubpassDependency::default()
                    .src_subpass(vk::SUBPASS_EXTERNAL)
                    .dst_subpass(0)
                    .src_stage_mask(vk::PipelineStageFlags::ALL_COMMANDS)
                    .dst_stage_mask(stages)
                    .src_access_mask(vk::AccessFlags::MEMORY_WRITE)
                    .dst_access_mask(access),
                vk::SubpassDependency::default()
                    .src_subpass(0)
                    .dst_subpass(vk::SUBPASS_EXTERNAL)
                    .src_stage_mask(stages)
                    .dst_stage_mask(vk::PipelineStageFlags::ALL_COMMANDS)
                    .src_access_mask(access)
                    .dst_access_mask(vk::AccessFlags::MEMORY_READ | vk::AccessFlags::MEMORY_WRITE),
            ];
            let pass = d.create_render_pass(
                &vk::RenderPassCreateInfo::default()
                    .attachments(&desc)
                    .dependencies(&dependencies)
                    .subpasses(std::slice::from_ref(&sub)),
                None,
            )?;
            s.own(move |d| d.destroy_render_pass(pass, None));
            let views = images
                .iter()
                .map(|(i, r)| {
                    i.view(
                        self,
                        &mut s,
                        vk::ImageSubresourceRange::default()
                            .aspect_mask(i.aspect)
                            .base_mip_level(r[1])
                            .level_count(1)
                            .base_array_layer(r[2])
                            .layer_count(1),
                    )
                })
                .collect::<Result<Vec<_>>>()?;
            let fb = d.create_framebuffer(
                &vk::FramebufferCreateInfo::default()
                    .render_pass(pass)
                    .attachments(&views)
                    .width(p.w)
                    .height(p.h)
                    .layers(1),
                None,
            )?;
            s.own(move |d| d.destroy_framebuffer(fb, None));
            let cmd = self.begin087(&mut s)?;
            let area = vk::Rect2D::default().extent(vk::Extent2D {
                width: p.w,
                height: p.h,
            });
            d.cmd_begin_render_pass(
                cmd,
                &vk::RenderPassBeginInfo::default()
                    .render_pass(pass)
                    .framebuffer(fb)
                    .render_area(area)
                    .clear_values(&clears),
                vk::SubpassContents::INLINE,
            );
            for draw in &p.draws {
                let pipeline = psos.get(&draw.pso).ok_or("unknown pipeline")?;
                if pipeline.targets.is_none_or(|t| t[1..] != targets[1..])
                    || pipeline.colors[0] != formats[0]
                    || (1..8).any(|i| {
                        pipeline.colors[i] != 0 && formats[i] != 0 && pipeline.colors[i] != formats[i]
                    })
                {
                    return Err("pipeline attachment mismatch".into());
                }
                let ext = draw.extended.as_ref().unwrap();
                if ext.index_kind != 0 && ext.instances != 0 {
                    let width = 2 * ext.index_kind as usize;
                    for bytes in ext.indices.chunks_exact(width) {
                        let index = if width == 2 {
                            u32::from(u16::from_le_bytes(bytes.try_into()?))
                        } else {
                            u32::from_le_bytes(bytes.try_into()?)
                        };
                        if index > self.limits.max_draw_indexed_index_value
                            || index.checked_add_signed(ext.base_vertex).is_none()
                        {
                            return Err("indexed vertex outside device/address range".into());
                        }
                    }
                }
                for id in draw.textures.values().chain(ext.textures.values()) {
                    if p.refs().any(|r| r[0] == *id) {
                        return Err("sampled attachment alias".into());
                    }
                    match resources.get(id).map(|r| &r.object) {
                        Some(Sampled::Image(..)) => (),
                        Some(Sampled::Resident(i)) if i.usage & 1 != 0 => (),
                        _ => return Err("invalid texture binding".into()),
                    }
                }
                for id in draw.samplers.values().chain(ext.samplers.values()) {
                    if !matches!(
                        resources.get(id).map(|r| &r.object),
                        Some(Sampled::Sampler(_))
                    ) {
                        return Err("invalid sampler binding".into());
                    }
                }
                let variant = self.variant087(
                    pipeline,
                    VariantKey {
                        raster: ext.raster,
                        primitive: draw.primitive,
                        resolve: resolving,
                        colors: formats,
                    },
                    pass,
                )?;
                let handle = variant.handle;
                s.own(move |_| drop(variant));
                self.draw(
                    &mut s,
                    cmd,
                    pipeline,
                    draw,
                    resources,
                    0,
                    None,
                    Some(handle),
                )?;
            }
            d.cmd_end_render_pass(cmd);
            self.finish(cmd, &mut s)
        }
    }
}
