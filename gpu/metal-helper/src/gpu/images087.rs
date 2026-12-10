use super::*;
use crate::wire087::{Colors, ImageRef, Targets};

pub(super) const GENERAL: vk::ImageLayout = vk::ImageLayout::GENERAL;
const FORMATS: [u32; 11] = [10, 30, 65, 70, 80, 90, 115, 252, 253, 260, 550];
/// RGB10A8_2P_XR10 (550) is GPU-only extended range; it is stored and rendered as
/// RGBA16Float, so a 550 image and a 550 pipeline target both resolve to 115.
pub fn canonical(metal: u32) -> u32 {
    if metal == 550 {
        115
    } else {
        metal
    }
}
fn format(id: u32) -> Result<(vk::Format, vk::ImageAspectFlags, u32)> {
    use vk::{Format as F, ImageAspectFlags as A};
    Ok(match id {
        10 => (F::R8_UNORM, A::COLOR, 1),
        30 => (F::R8G8_UNORM, A::COLOR, 2),
        65 => (F::R16G16_SFLOAT, A::COLOR, 4),
        70 => (F::R8G8B8A8_UNORM, A::COLOR, 4),
        80 => (F::B8G8R8A8_UNORM, A::COLOR, 4),
        90 => (F::A2B10G10R10_UNORM_PACK32, A::COLOR, 4),
        115 | 550 => (F::R16G16B16A16_SFLOAT, A::COLOR, 8),
        252 => (F::D32_SFLOAT, A::DEPTH, 0),
        253 => (F::S8_UINT, A::STENCIL, 0),
        260 => (F::D32_SFLOAT_S8_UINT, A::DEPTH | A::STENCIL, 0),
        _ => return Err("unknown Metal pixel format".into()),
    })
}
const USAGES: [vk::ImageUsageFlags; 5] = [
    vk::ImageUsageFlags::SAMPLED,
    vk::ImageUsageFlags::COLOR_ATTACHMENT,
    vk::ImageUsageFlags::DEPTH_STENCIL_ATTACHMENT,
    vk::ImageUsageFlags::TRANSFER_SRC,
    vk::ImageUsageFlags::TRANSFER_DST,
];

pub struct Image087 {
    pub(super) image: vk::Image,
    pub(super) format: vk::Format,
    pub(super) metal: u32,
    pub(super) aspect: vk::ImageAspectFlags,
    pub(super) samples: vk::SampleCountFlags,
    dimensions: [u32; 2],
    pub(super) levels: u32,
    pub(super) layers: u32,
    pub(super) usage: u32,
    pub(super) storage: u32,
    bpp: u32,
    pub(super) sampled: Option<vk::ImageView>,
    pub(super) sampled_array: Option<vk::ImageView>,
    #[cfg(target_os = "android")]
    pub(super) present_sampled: bool,
}
impl Image087 {
    pub(super) fn size(&self, level: u32) -> [u32; 2] {
        self.dimensions.map(|v| (v >> level).max(1))
    }
    fn layers_at(&self, r: ImageRef) -> vk::ImageSubresourceLayers {
        vk::ImageSubresourceLayers::default()
            .aspect_mask(self.aspect)
            .mip_level(r[1])
            .base_array_layer(r[2])
            .layer_count(1)
    }
    pub(super) fn get(resources: &HashMap<u32, Resource>, r: ImageRef) -> Result<&Self> {
        let Some(Sampled::Resident(i)) = resources.get(&r[0]).map(|v| &v.object) else {
            return Err("unknown resident image".into());
        };
        if r[1] >= i.levels || r[2] >= i.layers {
            return Err("image subresource out of bounds".into());
        }
        Ok(i)
    }
    fn region(&self, r: ImageRef, xy: [u32; 2], wh: [u32; 2], usage: u32) -> Result<()> {
        let [w, h] = self.size(r[1]);
        let [x, y] = xy;
        if self.samples != vk::SampleCountFlags::TYPE_1
            || self.bpp == 0
            || self.usage & usage != usage
            || x > w
            || y > h
            || wh[0] > w - x
            || wh[1] > h - y
        {
            return Err("invalid color transfer region or usage".into());
        }
        Ok(())
    }
    pub(super) unsafe fn view(
        &self,
        g: &Gpu,
        s: &mut Scope,
        range: vk::ImageSubresourceRange,
    ) -> Result<vk::ImageView> {
        self.typed_view(g, s, range, vk::ImageViewType::TYPE_2D)
    }
    unsafe fn typed_view(
        &self,
        g: &Gpu,
        s: &mut Scope,
        range: vk::ImageSubresourceRange,
        ty: vk::ImageViewType,
    ) -> Result<vk::ImageView> {
        let v = g.device.create_image_view(
            &vk::ImageViewCreateInfo::default()
                .image(self.image)
                .view_type(ty)
                .format(self.format)
                .subresource_range(range),
            None,
        )?;
        s.own(move |d| d.destroy_image_view(v, None));
        Ok(v)
    }
}
fn extent([w, h]: [u32; 2]) -> vk::Extent3D {
    vk::Extent3D {
        width: w,
        height: h,
        depth: 1,
    }
}
fn offset([x, y]: [u32; 2], z: i32) -> vk::Offset3D {
    vk::Offset3D {
        x: x as i32,
        y: y as i32,
        z,
    }
}
impl Gpu {
    fn properties087(
        &self,
        f: vk::Format,
        usage: vk::ImageUsageFlags,
    ) -> Result<vk::ImageFormatProperties> {
        Ok(unsafe {
            self._instance
                .0
                .get_physical_device_image_format_properties(
                    self.physical,
                    f,
                    vk::ImageType::TYPE_2D,
                    vk::ImageTiling::OPTIMAL,
                    usage,
                    vk::ImageCreateFlags::empty(),
                )?
        })
    }
    pub(super) fn features087(&self, f: vk::Format) -> vk::FormatFeatureFlags {
        unsafe {
            self._instance
                .0
                .get_physical_device_format_properties(self.physical, f)
                .optimal_tiling_features
        }
    }
    fn roles(&self, metal: u32, samples: u32) -> u32 {
        let roles = self
            .format_roles
            .get_or_init(|| FORMATS.map(|f| [self.query_roles(f, 1), self.query_roles(f, 4)]));
        FORMATS
            .binary_search(&metal)
            .map_or(0, |i| roles[i][usize::from(samples == 4)])
    }
    fn query_roles(&self, metal: u32, samples: u32) -> u32 {
        let (f, aspect, bpp) = format(metal).unwrap();
        let features = self.features087(f);
        let mut roles = 0;
        for (i, &role) in USAGES.iter().enumerate() {
            if (i == 1 && bpp == 0)
                || (i == 2 && bpp != 0)
                || (i >= 3 && (samples != 1 || bpp == 0))
                || (i == 0 && (bpp == 0 || samples != 1))
            {
                continue;
            }
            let count = vk::SampleCountFlags::from_raw(samples);
            if (i == 1 && !self.limits.framebuffer_color_sample_counts.contains(count))
                || (i == 2
                    && ((aspect.contains(vk::ImageAspectFlags::DEPTH)
                        && !self.limits.framebuffer_depth_sample_counts.contains(count))
                        || (aspect.contains(vk::ImageAspectFlags::STENCIL)
                            && !self
                                .limits
                                .framebuffer_stencil_sample_counts
                                .contains(count))))
            {
                continue;
            }
            if self
                .properties087(f, role)
                .is_ok_and(|p| p.sample_counts.contains(count))
            {
                roles |= 1 << i;
            }
        }
        use vk::FormatFeatureFlags as F;
        if samples == 1 && bpp != 0 && features.contains(F::STORAGE_IMAGE) {
            roles |= 512;
        }
        if roles & 1 != 0 && features.contains(F::SAMPLED_IMAGE_FILTER_LINEAR) {
            roles |= 64;
        }
        if roles & 2 != 0 && features.contains(F::COLOR_ATTACHMENT_BLEND) {
            roles |= 128;
        }
        if roles & 24 == 24
            && features.contains(F::SAMPLED_IMAGE_FILTER_LINEAR | F::BLIT_SRC | F::BLIT_DST)
        {
            roles |= 256;
        }
        roles
    }
    pub fn caps087(&self) -> Vec<u8> {
        let mut words = vec![1 | ((self.line_fill as u32) << 4), FORMATS.len() as u32];
        if self.compute_queue { words[0] |= 64; }
        #[cfg(target_os = "android")]
        if self.scanout.is_some() {
            words[0] |= 32;
        }
        for f in FORMATS {
            words.extend([f, self.roles(f, 1), self.roles(f, 4)]);
        }
        words.into_iter().flat_map(u32::to_le_bytes).collect()
    }
    pub fn validate_targets(
        &self,
        [color, depth, stencil, samples]: Targets,
        blend: bool,
    ) -> Result<()> {
        if !matches!(samples, 1 | 4)
            || format(color)?.2 == 0
            || !matches!(depth, 0 | 252 | 260)
            || !matches!(stencil, 0 | 253 | 260)
            || (depth != 0 && stencil != 0 && depth != stencil)
        {
            return Err("invalid resident pipeline attachments".into());
        }
        for (id, role) in [
            (color, if blend { 2 | 128 } else { 2 }),
            (depth, 4),
            (stencil, 4),
        ] {
            if id != 0 && self.roles(id, samples) & role != role {
                return Err("unsupported attachment sample count".into());
            }
        }
        Ok(())
    }
    /// Slot 0 is `targets[0]`; extra slots need the same color (and blend) roles.
    pub fn validate_colors(&self, targets: Targets, colors: &Colors) -> Result<()> {
        let first = colors[0].ok_or("color attachment 0 required")?;
        if first.pixel_format.as_raw() != targets[0] {
            return Err("invalid resident pipeline attachments".into());
        }
        self.validate_targets(targets, first.blending_enabled)?;
        for color in colors[1..].iter().flatten() {
            let id = color.pixel_format.as_raw();
            let role = if color.blending_enabled { 2 | 128 } else { 2 };
            if format(id)?.2 == 0 || self.roles(id, targets[3]) & role != role {
                return Err("unsupported extra color attachment".into());
            }
        }
        Ok(())
    }
    /// Keep resident subresources in GENERAL. Each command is ordered against all prior
    /// queue writes; this also covers packed depth/stencil and both sampling stages.
    pub(super) unsafe fn resident_barrier(&self, cmd: vk::CommandBuffer) {
        self.device.cmd_pipeline_barrier(
            cmd,
            vk::PipelineStageFlags::ALL_COMMANDS,
            vk::PipelineStageFlags::ALL_COMMANDS,
            vk::DependencyFlags::empty(),
            &[vk::MemoryBarrier::default()
                .src_access_mask(vk::AccessFlags::MEMORY_WRITE)
                .dst_access_mask(vk::AccessFlags::MEMORY_READ | vk::AccessFlags::MEMORY_WRITE)],
            &[],
            &[],
        );
    }
    pub(super) unsafe fn begin087(&self, s: &mut Scope) -> Result<vk::CommandBuffer> {
        let cmd = self.begin(s)?;
        self.record_uploads(cmd)?;
        self.resident_barrier(cmd);
        Ok(cmd)
    }
    pub fn image087(
        &self,
        [metal, w, h, levels, layers, samples, usage, storage]: [u32; 8],
        budget: usize,
    ) -> Result<Resource> {
        let (format, aspect, bpp) = format(metal)?;
        if w == 0
            || h == 0
            || w.max(h) > 16384
            || levels == 0
            || levels > 32 - w.max(h).leading_zeros()
            || layers == 0
            || !matches!(samples, 1 | 4)
            || (samples == 4 && (layers != 1 || levels != 1))
            || !matches!(storage, 0 | 2 | 3)
            || usage == 0
            || usage & !(31 | 512) != 0
            || usage & !self.roles(metal, samples) != 0
            || (storage == 3 && (usage & !6 != 0 || levels != 1))
            || (metal == 550 && storage == 0)
        {
            return Err("unsupported image descriptor/usage/sample count (consult CAPS)".into());
        }
        let mut flags = vk::ImageUsageFlags::empty();
        if usage & 512 != 0 { flags |= vk::ImageUsageFlags::STORAGE; }
        for (i, &role) in USAGES.iter().enumerate() {
            if usage & (1 << i) != 0 {
                flags |= role;
            }
        }
        #[cfg(target_os = "android")]
        let present_sampled = self.scanout.is_some()
            && samples == 1
            && matches!(metal, 70 | 80)
            && usage & 2 != 0
            && storage != 3
            && {
                let augmented = flags | vk::ImageUsageFlags::SAMPLED;
                if self.properties087(format, augmented).is_ok_and(|p| {
                    p.max_extent.width >= w
                        && p.max_extent.height >= h
                        && p.max_mip_levels >= levels
                        && p.max_array_layers >= layers
                }) {
                    flags = augmented;
                    true
                } else {
                    false
                }
            };
        let samples = vk::SampleCountFlags::from_raw(samples);
        let fits = |props: vk::ImageFormatProperties| {
            props.sample_counts.contains(samples)
                && w <= props.max_extent.width
                && h <= props.max_extent.height
                && layers <= props.max_array_layers
                && levels <= props.max_mip_levels
        };
        if !fits(self.properties087(format, flags)?) {
            return Err("image exceeds Vulkan format limits".into());
        }
        if storage == 3 {
            let transient = flags | vk::ImageUsageFlags::TRANSIENT_ATTACHMENT;
            if self.properties087(format, transient).is_ok_and(fits) {
                flags = transient;
            }
        }
        unsafe {
            let d = &self.device;
            let mut s = Scope::new(d);
            let image = d.create_image(
                &vk::ImageCreateInfo::default()
                    .image_type(vk::ImageType::TYPE_2D)
                    .format(format)
                    .extent(extent([w, h]))
                    .mip_levels(levels)
                    .array_layers(layers)
                    .samples(samples)
                    .usage(flags),
                None,
            )?;
            s.own(move |d| d.destroy_image(image, None));
            let req = d.get_image_memory_requirements(image);
            if req.size > budget as u64 {
                return Err("session texture memory limit".into());
            }
            let ty = (0..self.mem.memory_type_count)
                .filter(|i| req.memory_type_bits & (1 << i) != 0)
                .filter(|i| {
                    let memory = self.mem.memory_types[*i as usize].property_flags;
                    !memory.contains(vk::MemoryPropertyFlags::PROTECTED)
                        && (!memory.contains(vk::MemoryPropertyFlags::LAZILY_ALLOCATED)
                            || flags.contains(vk::ImageUsageFlags::TRANSIENT_ATTACHMENT))
                })
                .max_by_key(|i| {
                    let memory = self.mem.memory_types[*i as usize].property_flags;
                    (
                        flags.contains(vk::ImageUsageFlags::TRANSIENT_ATTACHMENT)
                            && memory.contains(vk::MemoryPropertyFlags::LAZILY_ALLOCATED),
                        memory.contains(vk::MemoryPropertyFlags::DEVICE_LOCAL),
                    )
                })
                .ok_or("no compatible image memory")?;
            let mut dedicate = vk::MemoryDedicatedAllocateInfo::default().image(image);
            let mem = d.allocate_memory(
                &vk::MemoryAllocateInfo::default()
                    .allocation_size(req.size)
                    .memory_type_index(ty)
                    .push_next(&mut dedicate),
                None,
            )?;
            s.own_memory(move |d| d.free_memory(mem, None));
            d.bind_image_memory(image, mem, 0)?;
            let mut obj = Image087 {
                image,
                format,
                metal: canonical(metal),
                aspect,
                samples,
                dimensions: [w, h],
                levels,
                layers,
                usage,
                storage,
                bpp,
                sampled: None,
                sampled_array: None,
                #[cfg(target_os = "android")]
                present_sampled,
            };
            let range = vk::ImageSubresourceRange::default()
                .aspect_mask(aspect)
                .level_count(levels)
                .layer_count(layers);
            if usage & 1 != 0 {
                if layers == 1 {
                    obj.sampled = Some(obj.view(self, &mut s, range)?);
                }
                obj.sampled_array =
                    Some(obj.typed_view(self, &mut s, range, vk::ImageViewType::TYPE_2D_ARRAY)?);
            }
            let mut flight = Scope::new(d);
            let cmd = self.begin087(&mut flight)?;
            d.cmd_pipeline_barrier(
                cmd,
                vk::PipelineStageFlags::TOP_OF_PIPE,
                vk::PipelineStageFlags::ALL_COMMANDS,
                vk::DependencyFlags::empty(),
                &[],
                &[],
                &[vk::ImageMemoryBarrier::default()
                    .image(image)
                    .subresource_range(range)
                    .old_layout(U)
                    .new_layout(GENERAL)
                    .src_queue_family_index(vk::QUEUE_FAMILY_IGNORED)
                    .dst_queue_family_index(vk::QUEUE_FAMILY_IGNORED)
                    .dst_access_mask(vk::AccessFlags::MEMORY_READ | vk::AccessFlags::MEMORY_WRITE)],
            );
            self.finish(cmd, &mut flight)?;
            Ok(Resource {
                object: Sampled::Resident(obj),
                bytes: req.size as usize,
                image: None,
                _resources: Rc::new(s),
            })
        }
    }
    pub fn transfer087(
        &self,
        resources: &HashMap<u32, Resource>,
        r: ImageRef,
        [x, y, w, h]: [u32; 4],
        input: Option<&[u8]>,
    ) -> Result<Vec<u8>> {
        self.transfer087_staged(resources, r, [x, y, w, h], input, 4 << 20, 20 << 20)
    }
    // Up to `single` bytes try one image-sized staging buffer, so a full-screen
    // transfer costs one queue drain instead of one per `slab`. Allocation
    // failure falls back to the slab before any row is copied.
    pub(super) fn transfer087_staged(
        &self,
        resources: &HashMap<u32, Resource>,
        r: ImageRef,
        [x, y, w, h]: [u32; 4],
        input: Option<&[u8]>,
        slab: usize,
        single: usize,
    ) -> Result<Vec<u8>> {
        let image = Image087::get(resources, r)?;
        image.region(r, [x, y], [w, h], if input.is_some() { 16 } else { 8 })?;
        let n = (w as usize) * (h as usize) * image.bpp as usize;
        if n > crate::MAX || input.is_some_and(|b| b.len() != n) {
            return Err("invalid transfer size".into());
        }
        if n == 0 {
            return Ok(vec![]);
        }
        // Keep only a row-aligned slab mapped, even for a 64 MiB readback.
        // Allocate the reply and all Vulkan scratch before writing the first row.
        let pitch = w as usize * image.bpp as usize;
        let mut reply = Vec::new();
        if input.is_none() {
            reply.try_reserve_exact(n)?;
        }
        unsafe {
            let d = &self.device;
            let mut s = Scope::new(d);
            let cmd = self.command_buffer(&mut s)?;
            let usage = if input.is_some() {
                vk::BufferUsageFlags::TRANSFER_SRC
            } else {
                vk::BufferUsageFlags::TRANSFER_DST
            };
            let staging = |rows: usize| -> Result<(Scope, Buffer, *mut u8)> {
                let mut bs = Scope::new(d);
                let buf = self.buffer(&mut bs, usage, rows * pitch, None)?;
                let ptr = d
                    .map_memory(buf.mem, 0, vk::WHOLE_SIZE, vk::MemoryMapFlags::empty())?
                    .cast::<u8>();
                bs.own(move |d| d.unmap_memory(buf.mem));
                Ok((bs, buf, ptr))
            };
            let whole = (n <= single).then(|| staging(h as usize)).and_then(|r| r.ok());
            let (rows_per_slab, (_staging, buf, ptr)) = match whole {
                Some(v) => (h as usize, v),
                None => {
                    let rows = (slab / pitch).clamp(1, h as usize);
                    (rows, staging(rows)?)
                }
            };
            for row in (0..h as usize).step_by(rows_per_slab) {
                let rows = rows_per_slab.min(h as usize - row);
                let size = rows * pitch;
                if let Some(bytes) = input {
                    std::ptr::copy_nonoverlapping(bytes.as_ptr().add(row * pitch), ptr, size);
                    if !buf.coherent {
                        d.flush_mapped_memory_ranges(&[mapped(buf.mem)])?;
                    }
                }
                d.begin_command_buffer(
                    cmd,
                    &vk::CommandBufferBeginInfo::default()
                        .flags(vk::CommandBufferUsageFlags::ONE_TIME_SUBMIT),
                )?;
                self.record_uploads(cmd)?;
                self.resident_barrier(cmd);
                let copy = vk::BufferImageCopy::default()
                    .image_subresource(image.layers_at(r))
                    .image_offset(offset([x, y + row as u32], 0))
                    .image_extent(extent([w, rows as u32]));
                if input.is_some() {
                    self.device
                        .cmd_copy_buffer_to_image(cmd, buf.h, image.image, GENERAL, &[copy]);
                } else {
                    self.device
                        .cmd_copy_image_to_buffer(cmd, image.image, GENERAL, buf.h, &[copy]);
                    self.device.cmd_pipeline_barrier(
                        cmd,
                        vk::PipelineStageFlags::TRANSFER,
                        vk::PipelineStageFlags::HOST,
                        vk::DependencyFlags::empty(),
                        &[vk::MemoryBarrier::default()
                            .src_access_mask(vk::AccessFlags::TRANSFER_WRITE)
                            .dst_access_mask(vk::AccessFlags::HOST_READ)],
                        &[],
                        &[],
                    );
                }
                self.finish(cmd, &mut s)?;
                if input.is_none() {
                    if !buf.coherent {
                        d.invalidate_mapped_memory_ranges(&[mapped(buf.mem)])?;
                    }
                    reply.extend_from_slice(std::slice::from_raw_parts(ptr, size));
                }
            }
        }
        Ok(reply)
    }
    pub fn copy087(
        &self,
        resources: &HashMap<u32, Resource>,
        src: ImageRef,
        xy: [u32; 2],
        dst: ImageRef,
        to: [u32; 2],
        wh: [u32; 2],
    ) -> Result<()> {
        let a = Image087::get(resources, src)?;
        let b = Image087::get(resources, dst)?;
        a.region(src, xy, wh, 8)?;
        b.region(dst, to, wh, 16)?;
        if a.format != b.format {
            return Err("copy format mismatch".into());
        }
        if wh.contains(&0) {
            return Ok(());
        }
        if src == dst && (0..2).all(|i| xy[i] < to[i] + wh[i] && to[i] < xy[i] + wh[i]) {
            return Err("overlapping texture copy".into());
        }
        unsafe {
            let mut s = Scope::new(&self.device);
            let cmd = self.begin087(&mut s)?;
            self.device.cmd_copy_image(
                cmd,
                a.image,
                GENERAL,
                b.image,
                GENERAL,
                &[vk::ImageCopy::default()
                    .src_subresource(a.layers_at(src))
                    .dst_subresource(b.layers_at(dst))
                    .src_offset(offset(xy, 0))
                    .dst_offset(offset(to, 0))
                    .extent(extent(wh))],
            );
            self.finish(cmd, &mut s)
        }
    }
    pub fn mips087(&self, resources: &HashMap<u32, Resource>, id: u32) -> Result<()> {
        let a = Image087::get(resources, [id, 0, 0])?;
        if a.usage & 24 != 24 || self.roles(a.metal, a.samples.as_raw()) & 256 == 0 {
            return Err("image cannot generate mipmaps".into());
        }
        if a.levels == 1 {
            return Ok(());
        }
        unsafe {
            let mut s = Scope::new(&self.device);
            let cmd = self.begin087(&mut s)?;
            for level in 1..a.levels {
                let layers = |l| a.layers_at([id, l, 0]).layer_count(a.layers);
                let offsets = |l| [vk::Offset3D::default(), offset(a.size(l), 1)];
                self.device.cmd_blit_image(
                    cmd,
                    a.image,
                    GENERAL,
                    a.image,
                    GENERAL,
                    &[vk::ImageBlit::default()
                        .src_subresource(layers(level - 1))
                        .dst_subresource(layers(level))
                        .src_offsets(offsets(level - 1))
                        .dst_offsets(offsets(level))],
                    vk::Filter::LINEAR,
                );
                self.resident_barrier(cmd);
            }
            self.finish(cmd, &mut s)
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn transfer087_single_staging_matches_slabbed_rows() -> Result<()> {
        let gpu = Gpu::open()?;
        let (w, h) = (37u32, 29u32);
        let mut resources = HashMap::new();
        resources.insert(1, gpu.image087([70, w, h, 1, 1, 1, 1 | 8 | 16, 2], 64 << 20)?);
        let bytes: Vec<u8> = (0..w * h * 4).map(|i| (i * 7 + i / 251) as u8).collect();
        let full = [0, 0, w, h];
        let region = [3, 5, 19, 17];
        // One 4-row slab forces eight drains; `single = 0` disables the fast path.
        let slab = 4 * w as usize * 4;
        gpu.transfer087_staged(&resources, [1, 0, 0], full, Some(&bytes), slab, 0)?;
        let whole = gpu.transfer087_staged(&resources, [1, 0, 0], full, None, slab, usize::MAX)?;
        assert_eq!(whole, bytes);
        let slabbed = gpu.transfer087_staged(&resources, [1, 0, 0], full, None, slab, 0)?;
        assert_eq!(slabbed, bytes);
        let sub: Vec<u8> = (0..19 * 17 * 4).map(|i| (255 - i % 253) as u8).collect();
        gpu.transfer087_staged(&resources, [1, 0, 0], region, Some(&sub), slab, usize::MAX)?;
        let mut expect = bytes.clone();
        for row in 0..17usize {
            let at = ((5 + row) * w as usize + 3) * 4;
            expect[at..at + 19 * 4].copy_from_slice(&sub[row * 19 * 4..][..19 * 4]);
        }
        assert_eq!(gpu.transfer087(&resources, [1, 0, 0], full, None)?, expect);
        assert_eq!(
            gpu.transfer087_staged(&resources, [1, 0, 0], region, None, slab, 0)?,
            sub
        );
        Ok(())
    }
}
