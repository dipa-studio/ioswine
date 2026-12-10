use super::*;
use crate::{compute087::Dispatch, shaders::Lib};
use metal2vulkan::metal::{format as mfmt, sampler::SamplerWord, TextureType};
use metal2vulkan::pipeline as m;
use std::{ffi::CString, sync::Arc};
use vk::DescriptorType as Ty;

// A ragged 3-D AIR grid alone can use eight full/edge specializations.
const MAX_VARIANTS: usize = 16;
/// Insert without clearing the hot set on overflow: evict one entry, preferring one
/// no in-progress dispatch still holds.
fn insert_variant<K: Clone + Eq + std::hash::Hash, V>(cache: &mut HashMap<K, Rc<V>>, key: K, v: Rc<V>) {
    if cache.len() >= MAX_VARIANTS && !cache.contains_key(&key) {
        let victim = cache
            .iter()
            .find(|(_, v)| Rc::strong_count(v) == 1)
            .or_else(|| cache.iter().next())
            .map(|(key, _)| key.clone());
        if let Some(victim) = victim {
            cache.remove(&victim);
        }
    }
    cache.insert(key, v);
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
struct TextureBinding {
    texture_type: TextureType,
    sampled_type: m::SampledType,
    depth_compare: bool,
    storage: bool,
    reads: bool,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) struct ComputeTextureMeta {
    pub texture_type: TextureType,
    pub width: u32,
    pub height: u32,
    pub depth: u32,
    pub array_length: u32,
    pub mip_levels: u32,
    pub metal_format: u32,
    pub sampled_type: m::SampledType,
    pub depth_compare: bool,
    pub storage: bool,
}

#[derive(Clone, Copy, PartialEq, Eq)]
pub(crate) struct ResolvedImageLayout {
    pub image_type: vk::ImageType,
    pub create_flags: vk::ImageCreateFlags,
    pub view_type: vk::ImageViewType,
    pub extent: vk::Extent3D,
    pub array_layers: u32,
    pub mip_levels: u32,
    pub format: vk::Format,
    pub aspect: vk::ImageAspectFlags,
    pub bpp: u32,
}

fn validate_texture_descriptor(
    texture_type: TextureType,
    sampled_type: m::SampledType,
    depth_compare: bool,
    slot_storage: bool,
    access: m::TextureAccess,
    ty: Ty,
) -> Result<TextureBinding> {
    let supported_type = matches!(
        texture_type,
        TextureType::Type1D
            | TextureType::Type1DArray
            | TextureType::Type2D
            | TextureType::Type2DArray
            | TextureType::Type3D
            | TextureType::Cube
            | TextureType::CubeArray
    );
    let supported_sampled = matches!(
        sampled_type,
        m::SampledType::Float | m::SampledType::Sint | m::SampledType::Uint
    );
    let storage = ty == Ty::STORAGE_IMAGE;
    let compare_ok = !depth_compare
        || (!storage
            && !slot_storage
            && sampled_type == m::SampledType::Float
            && matches!(
                texture_type,
                TextureType::Type2D
                    | TextureType::Type2DArray
                    | TextureType::Cube
                    | TextureType::CubeArray
            ));
    if !supported_type || !supported_sampled || !compare_ok {
        return Err(format!(
            "unsupported AIR kernel texture type: {:?} sampled={:?} depth_compare={} storage={}",
            texture_type, sampled_type, depth_compare, slot_storage
        )
        .into());
    }
    Ok(TextureBinding {
        texture_type,
        sampled_type,
        depth_compare,
        storage,
        reads: !storage || access.read || access.sample,
    })
}

fn validate_air_texture(slot: Option<&m::SlotInterface>, ty: Ty) -> Result<TextureBinding> {
    let Some(m::SlotInterface::Texture(t)) = slot else {
        return Err("missing AIR kernel texture slot metadata".into());
    };
    validate_texture_descriptor(
        t.texture_type,
        t.sampled_type,
        t.depth_compare,
        t.storage,
        t.access,
        ty,
    )
}

fn metal_format_layout(
    metal: u32,
    sampled_type: m::SampledType,
    depth_compare: bool,
) -> Result<(vk::Format, vk::ImageAspectFlags, u32)> {
    use vk::{Format as F, ImageAspectFlags as A};
    if depth_compare {
        return match metal {
            252 => Ok((F::D32_SFLOAT, A::DEPTH, 4)),
            260 => Ok((F::D32_SFLOAT_S8_UINT, A::DEPTH, 4)),
            _ => Err("depth-compare sampling requires a depth pixel format".into()),
        };
    }
    match sampled_type {
        m::SampledType::Float => match metal {
            10 => Ok((F::R8_UNORM, A::COLOR, 1)),
            30 => Ok((F::R8G8_UNORM, A::COLOR, 2)),
            70 => Ok((F::R8G8B8A8_UNORM, A::COLOR, 4)),
            80 => Ok((F::B8G8R8A8_UNORM, A::COLOR, 4)),
            115 => Ok((F::R16G16B16A16_SFLOAT, A::COLOR, 8)),
            252 => Ok((F::D32_SFLOAT, A::DEPTH, 4)),
            260 => Ok((F::D32_SFLOAT_S8_UINT, A::DEPTH, 4)),
            _ => Err("unsupported float compute texture format".into()),
        },
        m::SampledType::Sint => match metal {
            10 => Ok((F::R8_SINT, A::COLOR, 1)),
            30 => Ok((F::R8G8_SINT, A::COLOR, 2)),
            70 | 80 => Ok((F::R8G8B8A8_SINT, A::COLOR, 4)),
            115 => Ok((F::R16G16B16A16_SINT, A::COLOR, 8)),
            _ => Err("unsupported signed-int compute texture format".into()),
        },
        m::SampledType::Uint => match metal {
            10 => Ok((F::R8_UINT, A::COLOR, 1)),
            30 => Ok((F::R8G8_UINT, A::COLOR, 2)),
            70 | 80 => Ok((F::R8G8B8A8_UINT, A::COLOR, 4)),
            115 => Ok((F::R16G16B16A16_UINT, A::COLOR, 8)),
            252 => Ok((F::R32_UINT, A::COLOR, 4)),
            253 => Ok((F::S8_UINT, A::STENCIL, 1)),
            _ => Err("unsupported unsigned-int compute texture format".into()),
        },
        _ => Err("unsupported compute sampled type".into()),
    }
}

impl ComputeTextureMeta {
    fn from_resident(obj: &images087::Image087, tb: TextureBinding) -> Result<Self> {
        let [width, height] = obj.size(0);
        let (depth, array_length) = match tb.texture_type {
            TextureType::Type1D => {
                if height != 1 || obj.layers != 1 {
                    return Err("invalid 1D compute texture dimensions".into());
                }
                (1, 1)
            }
            TextureType::Type1DArray => {
                if height != 1 || obj.layers == 0 {
                    return Err("invalid 1D-array compute texture dimensions".into());
                }
                (1, obj.layers)
            }
            TextureType::Type2D => {
                if obj.layers != 1 {
                    return Err("invalid 2D compute texture layer count".into());
                }
                (1, 1)
            }
            TextureType::Type2DArray => {
                if obj.layers == 0 {
                    return Err("invalid 2D-array compute texture layer count".into());
                }
                (1, obj.layers)
            }
            TextureType::Type3D => {
                if obj.layers == 0 {
                    return Err("invalid 3D compute texture depth".into());
                }
                (obj.layers, 1)
            }
            TextureType::Cube => {
                if width != height || obj.layers != 6 {
                    return Err("invalid cube compute texture dimensions or face count".into());
                }
                (1, 1)
            }
            TextureType::CubeArray => {
                if width != height || obj.layers < 6 || obj.layers % 6 != 0 {
                    return Err("invalid cube-array compute texture dimensions or face count".into());
                }
                (1, obj.layers / 6)
            }
            _ => return Err("unsupported compute texture type".into()),
        };
        Ok(Self {
            texture_type: tb.texture_type,
            width,
            height,
            depth,
            array_length,
            mip_levels: obj.levels,
            metal_format: obj.metal,
            sampled_type: tb.sampled_type,
            depth_compare: tb.depth_compare,
            storage: tb.storage,
        })
    }

    /// Decode a 0x870c compute texture binding record:
    /// - 3-word legacy form: `[1, slot, handle]` -> `(slot, handle, Type2D, depth=1, array_length=1)`
    /// - 6-word extended form: `[1, slot, handle, mtl_texture_type, depth, array_length]`
    #[allow(dead_code)]
    pub(crate) fn decode_wire_texture_binding(
        words: &[u32],
    ) -> Result<(u32, u32, TextureType, u32, u32)> {
        if words.len() != 3 && words.len() != 6 {
            return Err("invalid compute texture wire record length".into());
        }
        if words[0] != 1 || words[1] >= 128 || words[2] == 0 {
            return Err("invalid compute texture wire header".into());
        }
        let (slot, handle) = (words[1], words[2]);
        if words.len() == 3 {
            return Ok((slot, handle, TextureType::Type2D, 1, 1));
        }
        let texture_type = TextureType::try_from(words[3])
            .map_err(|_| "unknown MTLTextureType in compute wire binding")?;
        let depth = words[4];
        let array_length = words[5];
        if depth == 0 || array_length == 0 {
            return Err("zero depth or arrayLength in compute texture wire binding".into());
        }
        match texture_type {
            TextureType::Type1D | TextureType::Type2D | TextureType::Cube
                if depth != 1 || array_length != 1 =>
            {
                return Err("non-arrayed 1D/2D/Cube texture requires depth=1, arrayLength=1".into());
            }
            TextureType::Type1DArray | TextureType::Type2DArray | TextureType::CubeArray
                if depth != 1 =>
            {
                return Err("arrayed 1D/2D/Cube texture requires depth=1".into());
            }
            TextureType::Type3D if array_length != 1 => {
                return Err("3D texture requires arrayLength=1".into());
            }
            TextureType::Type1D
            | TextureType::Type1DArray
            | TextureType::Type2D
            | TextureType::Type2DArray
            | TextureType::Type3D
            | TextureType::Cube
            | TextureType::CubeArray => Ok((slot, handle, texture_type, depth, array_length)),
            _ => Err("unsupported MTLTextureType in compute texture wire binding".into()),
        }
    }

    pub(crate) fn resolve_vulkan(&self) -> Result<ResolvedImageLayout> {
        if self.width == 0 || self.height == 0 || self.depth == 0 || self.array_length == 0 || self.mip_levels == 0 {
            return Err("zero dimension in compute texture metadata".into());
        }
        let (image_type, create_flags) = mfmt::image_type(self.texture_type)
            .ok_or("compute texture type has no VkImageType")?;
        let view_type = mfmt::image_view_type(self.texture_type)
            .ok_or("compute texture type has no VkImageViewType")?;
        let (image_type, create_flags, view_type) = (
            vk::ImageType::from(image_type),
            vk::ImageCreateFlags::from(create_flags),
            vk::ImageViewType::from(view_type),
        );
        let (extent, array_layers) = match self.texture_type {
            TextureType::Type1D => {
                if self.height != 1 || self.depth != 1 || self.array_length != 1 {
                    return Err("invalid 1D compute texture extent".into());
                }
                (vk::Extent3D { width: self.width, height: 1, depth: 1 }, 1)
            }
            TextureType::Type1DArray => {
                if self.height != 1 || self.depth != 1 {
                    return Err("invalid 1D-array compute texture extent".into());
                }
                (
                    vk::Extent3D { width: self.width, height: 1, depth: 1 },
                    self.array_length,
                )
            }
            TextureType::Type2D => {
                if self.depth != 1 || self.array_length != 1 {
                    return Err("invalid 2D compute texture extent".into());
                }
                (
                    vk::Extent3D { width: self.width, height: self.height, depth: 1 },
                    1,
                )
            }
            TextureType::Type2DArray => {
                if self.depth != 1 {
                    return Err("invalid 2D-array compute texture extent".into());
                }
                (
                    vk::Extent3D { width: self.width, height: self.height, depth: 1 },
                    self.array_length,
                )
            }
            TextureType::Type3D => {
                if self.array_length != 1 {
                    return Err("invalid 3D compute texture array length".into());
                }
                (
                    vk::Extent3D {
                        width: self.width,
                        height: self.height,
                        depth: self.depth,
                    },
                    1,
                )
            }
            TextureType::Cube => {
                if self.width != self.height || self.depth != 1 || self.array_length != 1 {
                    return Err("invalid cube compute texture extent".into());
                }
                (
                    vk::Extent3D { width: self.width, height: self.height, depth: 1 },
                    6,
                )
            }
            TextureType::CubeArray => {
                if self.width != self.height || self.depth != 1 {
                    return Err("invalid cube-array compute texture extent".into());
                }
                let layers = self
                    .array_length
                    .checked_mul(6)
                    .ok_or("cube-array layer count overflow")?;
                (
                    vk::Extent3D { width: self.width, height: self.height, depth: 1 },
                    layers,
                )
            }
            _ => return Err("unsupported compute texture type".into()),
        };
        let (format, aspect, bpp) =
            metal_format_layout(self.metal_format, self.sampled_type, self.depth_compare)?;
        Ok(ResolvedImageLayout {
            image_type,
            create_flags,
            view_type,
            extent,
            array_layers,
            mip_levels: self.mip_levels,
            format,
            aspect,
            bpp,
        })
    }
}

fn msl_image_bindings(words: &[u32], name: &str) -> HashMap<(u32, u32), TextureBinding> {
    let mut interface = std::collections::HashSet::new();
    let mut scalars = HashMap::<u32, m::SampledType>::new();
    let mut images = HashMap::<u32, TextureBinding>::new();
    let mut ptrs = HashMap::<u32, TextureBinding>::new();
    let mut vars = Vec::<(u32, TextureBinding)>::new();
    let mut sets = HashMap::new();
    let mut bindings = HashMap::new();
    let mut code = words.get(5..).unwrap_or_default();
    while let Some(&head) = code.first() {
        let n = (head >> 16) as usize;
        if n == 0 || n > code.len() {
            break;
        }
        match (head as u16, &code[1..n]) {
            (15, [5, _, rest @ ..]) => {
                if let Some(iv) = crate::shaders::entry_interface(name.as_bytes(), rest) {
                    interface.extend(iv.iter().copied());
                }
            }
            (21, [id, _, signed]) => {
                scalars.insert(
                    *id,
                    if *signed == 0 {
                        m::SampledType::Uint
                    } else {
                        m::SampledType::Sint
                    },
                );
            }
            (22, [id, _]) => {
                scalars.insert(*id, m::SampledType::Float);
            }
            (25, [id, ty, dim, depth, arrayed, ms, sampled, ..]) if *ms == 0 => {
                let texture_type = match (*dim, *arrayed) {
                    (0, 0) => Some(TextureType::Type1D),
                    (0, 1) => Some(TextureType::Type1DArray),
                    (1, 0) => Some(TextureType::Type2D),
                    (1, 1) => Some(TextureType::Type2DArray),
                    (2, 0) => Some(TextureType::Type3D),
                    (3, 0) => Some(TextureType::Cube),
                    (3, 1) => Some(TextureType::CubeArray),
                    _ => None,
                };
                if let (Some(texture_type), Some(&sampled_type)) = (texture_type, scalars.get(ty)) {
                    let storage = *sampled == 2;
                    images.insert(
                        *id,
                        TextureBinding {
                            texture_type,
                            sampled_type,
                            depth_compare: *depth == 1,
                            storage,
                            reads: true,
                        },
                    );
                }
            }
            (32, [id, 0, ty]) => {
                if let Some(&tb) = images.get(ty) {
                    ptrs.insert(*id, tb);
                }
            }
            (59, [ty, id, 0, ..]) if interface.contains(id) => {
                if let Some(&tb) = ptrs.get(ty) {
                    vars.push((*id, tb));
                }
            }
            (71, [id, 33, slot]) => {
                bindings.insert(*id, *slot);
            }
            (71, [id, 34, set]) => {
                sets.insert(*id, *set);
            }
            _ => (),
        }
        code = &code[n..];
    }
    vars.into_iter()
        .filter_map(|(id, tb)| Some(((*sets.get(&id)?, *bindings.get(&id)?), tb)))
        .collect()
}

struct Descriptor {
    set: u32,
    binding: u32,
    ty: Ty,
    slots: Vec<u32>,
    texture: Option<TextureBinding>,
    compare_sampler: bool,
}
enum Source {
    Msl {
        mask: Option<[u32; 3]>,
        shared: Vec<(u32, u32, u32)>,
    },
    Air {
        specs: Vec<m::SpecConstant>,
        fields: Vec<m::PlacedField>,
    },
}
pub(crate) struct Kernel {
    source: Source,
    words: Arc<[u32]>,
    name: CString,
    bindings: Vec<Descriptor>,
    sets: Vec<vk::DescriptorSetLayout>,
    layout: vk::PipelineLayout,
    push: u32,
    pub info: [u32; 3],
    fixed_samplers: HashMap<(u32, u32), vk::Sampler>,
    constant_buffers: HashMap<(u32, u32), Buffer>,
    buffer_minimums: HashMap<u32, u64>,
    variants: std::cell::RefCell<HashMap<Vec<(u32, u32)>, Rc<Variant>>>,
    _resources: Scope,
}
struct Variant {
    handle: vk::Pipeline,
    _scope: Scope,
}
impl Kernel {
    pub fn writable_textures(&self) -> [u32; 4] {
        let mut mask = [0; 4];
        for b in &self.bindings {
            if b.ty == Ty::STORAGE_IMAGE {
                let slot = b.slots[0] as usize;
                mask[slot / 32] |= 1 << (slot % 32);
            }
        }
        mask
    }
}
fn number(value: &serde_json::Value) -> Result<u32> {
    Ok(value
        .as_u64()
        .and_then(|n| n.try_into().ok())
        .ok_or("invalid MSL reflection integer")?)
}
// Workgroup variables of this SPIR-V 1.5 entry are in its interface. A
// specialization-sized array is a dynamic [[threadgroup(n)]] allocation.
fn static_shared(words: &[u32], name: &str) -> Result<u32> {
    let mut types = HashMap::<u32, (u32, u32)>::new();
    let mut constants = HashMap::new();
    let mut interface = &[][..];
    let mut bytes = 0u32;
    let mut code = &words[5..];
    while !code.is_empty() {
        let n = (code[0] >> 16) as usize;
        let op = code[0] as u16;
        match (op, &code[1..n]) {
            (15, [5, _, rest @ ..]) => {
                if let Some(vars) = crate::shaders::entry_interface(name.as_bytes(), rest) {
                    interface = vars
                }
            }
            (20, [id]) => {
                types.insert(*id, (4, 4));
            }
            (21 | 22, [id, bits, ..]) if matches!(*bits, 8 | 16 | 32 | 64) => {
                types.insert(*id, (bits / 8, bits / 8));
            }
            (23, [id, ty, lanes @ 2..=4]) => {
                if let Some(&(size, _)) = types.get(ty) {
                    let stride = size * if *lanes == 3 { 4 } else { *lanes };
                    types.insert(*id, (stride, stride));
                }
            }
            (43, [_, id, value]) => {
                constants.insert(*id, *value);
            }
            (28, [id, elem, count]) => {
                if let Some(&(size, align)) = types.get(elem) {
                    let count = constants.get(count).copied().unwrap_or(0);
                    if let Some(n) = size.checked_mul(count) {
                        types.insert(*id, (n, align));
                    }
                }
            }
            (32, [id, 4, ty]) => {
                if let Some(layout) = types.get(ty).copied() {
                    types.insert(*id, layout);
                }
            }
            (59, [ty, id, 4, ..]) if interface.contains(id) => {
                let &(size, align) = types
                    .get(ty)
                    .ok_or("unsupported static threadgroup layout")?;
                bytes = bytes
                    .checked_next_multiple_of(align)
                    .and_then(|b| b.checked_add(size))
                    .ok_or("static threadgroup allocation overflow")?;
            }
            _ => (),
        }
        code = &code[n..];
    }
    Ok(bytes
        .checked_next_multiple_of(16)
        .ok_or("static threadgroup allocation overflow")?)
}
struct AdaptedTexture {
    src_image: vk::Image,
    src_format: vk::Format,
    src_aspect: vk::ImageAspectFlags,
    src_layers: u32,
    dst_image: vk::Image,
    layout: ResolvedImageLayout,
    read_in: bool,
    write_out: bool,
    staging: Option<Buffer>,
}

impl Gpu {
    unsafe fn prepare_compute_texture_view(
        &self,
        scope: &mut Scope,
        obj: &images087::Image087,
        tb: TextureBinding,
        adapted: &mut Vec<AdaptedTexture>,
    ) -> Result<vk::ImageView> {
        let meta = ComputeTextureMeta::from_resident(obj, tb)?;
        let layout = meta.resolve_vulkan()?;
        let storage = tb.storage;
        if storage && obj.usage & 512 == 0 {
            return Err("invalid compute storage image".into());
        }
        // Fast zero-copy path for flat 2D / 2D-array when the resident image
        // already has the exact Vulkan image type, format, and aspect needed.
        if layout.image_type == vk::ImageType::TYPE_2D
            && layout.create_flags.is_empty()
            && layout.format == obj.format
            && layout.aspect == obj.aspect
        {
            if !storage {
                if layout.view_type == vk::ImageViewType::TYPE_2D {
                    if let Some(v) = obj.sampled {
                        return Ok(v);
                    }
                } else if layout.view_type == vk::ImageViewType::TYPE_2D_ARRAY {
                    if let Some(v) = obj.sampled_array {
                        return Ok(v);
                    }
                }
            } else {
                let range = vk::ImageSubresourceRange::default()
                    .aspect_mask(layout.aspect)
                    .level_count(1)
                    .layer_count(layout.array_layers);
                let v = self.device.create_image_view(
                    &vk::ImageViewCreateInfo::default()
                        .image(obj.image)
                        .view_type(layout.view_type)
                        .format(layout.format)
                        .subresource_range(range),
                    None,
                )?;
                scope.own(move |d| d.destroy_image_view(v, None));
                return Ok(v);
            }
        }
        if !storage && !tb.depth_compare && obj.aspect == vk::ImageAspectFlags::COLOR && obj.usage & 1 == 0 {
            return Err("invalid compute sampled image".into());
        }
        let read_in = tb.reads;
        let write_out = storage;
        if read_in && obj.usage & 8 == 0 {
            return Err("adapted compute texture requires transfer-src usage".into());
        }
        if write_out && obj.usage & 16 == 0 {
            return Err("adapted compute storage texture requires transfer-dst usage".into());
        }
        let usage = vk::ImageUsageFlags::TRANSFER_SRC
            | vk::ImageUsageFlags::TRANSFER_DST
            | if storage {
                vk::ImageUsageFlags::STORAGE
            } else {
                vk::ImageUsageFlags::SAMPLED
            };
        let props = self
            ._instance
            .0
            .get_physical_device_image_format_properties(
                self.physical,
                layout.format,
                layout.image_type,
                vk::ImageTiling::OPTIMAL,
                usage,
                layout.create_flags,
            )
            .map_err(|_| "unsupported adapted compute texture format/type")?;
        if layout.extent.width > props.max_extent.width
            || layout.extent.height > props.max_extent.height
            || layout.extent.depth > props.max_extent.depth
            || layout.mip_levels > props.max_mip_levels
            || layout.array_layers > props.max_array_layers
        {
            return Err("adapted compute texture exceeds Vulkan limits".into());
        }
        let d = &self.device;
        let dst_image = d.create_image(
            &vk::ImageCreateInfo::default()
                .flags(layout.create_flags)
                .image_type(layout.image_type)
                .format(layout.format)
                .extent(layout.extent)
                .mip_levels(layout.mip_levels)
                .array_layers(layout.array_layers)
                .samples(vk::SampleCountFlags::TYPE_1)
                .usage(usage),
            None,
        )?;
        scope.own(move |d| d.destroy_image(dst_image, None));
        let (mem, _) = self.allocate(scope, d.get_image_memory_requirements(dst_image), false, false)?;
        d.bind_image_memory(dst_image, mem, 0)?;
        let range = vk::ImageSubresourceRange::default()
            .aspect_mask(layout.aspect)
            .level_count(if storage { 1 } else { layout.mip_levels })
            .layer_count(layout.array_layers);
        let view = d.create_image_view(
            &vk::ImageViewCreateInfo::default()
                .image(dst_image)
                .view_type(layout.view_type)
                .format(layout.format)
                .subresource_range(range),
            None,
        )?;
        scope.own(move |d| d.destroy_image_view(view, None));
        let direct_copy = layout.image_type != vk::ImageType::TYPE_1D
            && obj.format == layout.format
            && obj.aspect == layout.aspect;
        let staging = if !direct_copy && (read_in || write_out) {
            let slices = if layout.image_type == vk::ImageType::TYPE_3D {
                layout.extent.depth.min(obj.layers)
            } else {
                layout.array_layers.min(obj.layers)
            };
            let bytes = (layout.extent.width as usize)
                .checked_mul(layout.extent.height as usize)
                .and_then(|v| v.checked_mul(slices as usize))
                .and_then(|v| v.checked_mul(layout.bpp as usize))
                .ok_or("adapted compute texture staging size overflow")?;
            Some(self.buffer(
                scope,
                vk::BufferUsageFlags::TRANSFER_SRC | vk::BufferUsageFlags::TRANSFER_DST,
                bytes.max(16),
                None,
            )?)
        } else {
            None
        };
        adapted.push(AdaptedTexture {
            src_image: obj.image,
            src_format: obj.format,
            src_aspect: obj.aspect,
            src_layers: obj.layers,
            dst_image,
            layout,
            read_in,
            write_out,
            staging,
        });
        Ok(view)
    }

    unsafe fn record_adapted_copy(
        &self,
        cmd: vk::CommandBuffer,
        a: &AdaptedTexture,
        to_adapted: bool,
    ) {
        let d = &self.device;
        let layout = a.layout;
        let direct_copy = layout.image_type != vk::ImageType::TYPE_1D
            && a.src_format == layout.format
            && a.src_aspect == layout.aspect;
        let levels = if to_adapted { layout.mip_levels } else { 1 };
        for level in 0..levels {
            let mw = (layout.extent.width >> level).max(1);
            let mh = (layout.extent.height >> level).max(1);
            if direct_copy {
                if layout.image_type == vk::ImageType::TYPE_3D {
                    let md = (layout.extent.depth >> level).max(1).min(a.src_layers);
                    // Disjoint one-slice regions: one vkCmdCopyImage per mip and direction.
                    let (src, dst) = if to_adapted {
                        (a.src_image, a.dst_image)
                    } else {
                        (a.dst_image, a.src_image)
                    };
                    let mut copies = Vec::with_capacity(md as usize);
                    for z in 0..md {
                        let res_sub = vk::ImageSubresourceLayers::default()
                            .aspect_mask(a.src_aspect)
                            .mip_level(level)
                            .base_array_layer(z)
                            .layer_count(1);
                        let adp_sub = vk::ImageSubresourceLayers::default()
                            .aspect_mask(layout.aspect)
                            .mip_level(level)
                            .base_array_layer(0)
                            .layer_count(1);
                        let ext = vk::Extent3D { width: mw, height: mh, depth: 1 };
                        copies.push(if to_adapted {
                            vk::ImageCopy::default()
                                .src_subresource(res_sub)
                                .src_offset(vk::Offset3D { x: 0, y: 0, z: 0 })
                                .dst_subresource(adp_sub)
                                .dst_offset(vk::Offset3D { x: 0, y: 0, z: z as i32 })
                                .extent(ext)
                        } else {
                            vk::ImageCopy::default()
                                .src_subresource(adp_sub)
                                .src_offset(vk::Offset3D { x: 0, y: 0, z: z as i32 })
                                .dst_subresource(res_sub)
                                .dst_offset(vk::Offset3D { x: 0, y: 0, z: 0 })
                                .extent(ext)
                        });
                    }
                    d.cmd_copy_image(cmd, src, images087::GENERAL, dst, images087::GENERAL, &copies);
                } else {
                    let layers = layout.array_layers.min(a.src_layers);
                    let sub = vk::ImageSubresourceLayers::default()
                        .aspect_mask(layout.aspect)
                        .mip_level(level)
                        .base_array_layer(0)
                        .layer_count(layers);
                    let copy = vk::ImageCopy::default()
                        .src_subresource(sub)
                        .dst_subresource(sub)
                        .extent(vk::Extent3D { width: mw, height: mh, depth: 1 });
                    let (src, dst) = if to_adapted {
                        (a.src_image, a.dst_image)
                    } else {
                        (a.dst_image, a.src_image)
                    };
                    d.cmd_copy_image(cmd, src, images087::GENERAL, dst, images087::GENERAL, &[copy]);
                }
            } else if let Some(buf) = a.staging {
                let is_3d = layout.image_type == vk::ImageType::TYPE_3D;
                let slices = if is_3d {
                    (layout.extent.depth >> level).max(1).min(a.src_layers)
                } else {
                    layout.array_layers.min(a.src_layers)
                };
                let res_copy = vk::BufferImageCopy::default()
                    .buffer_offset(0)
                    .image_subresource(
                        vk::ImageSubresourceLayers::default()
                            .aspect_mask(layout.aspect)
                            .mip_level(level)
                            .base_array_layer(0)
                            .layer_count(slices),
                    )
                    .image_extent(vk::Extent3D { width: mw, height: mh, depth: 1 });
                let adp_copy = vk::BufferImageCopy::default()
                    .buffer_offset(0)
                    .image_subresource(
                        vk::ImageSubresourceLayers::default()
                            .aspect_mask(layout.aspect)
                            .mip_level(level)
                            .base_array_layer(0)
                            .layer_count(if is_3d { 1 } else { slices }),
                    )
                    .image_extent(vk::Extent3D {
                        width: mw,
                        height: mh,
                        depth: if is_3d { slices } else { 1 },
                    });
                if to_adapted {
                    d.cmd_copy_image_to_buffer(cmd, a.src_image, images087::GENERAL, buf.h, &[res_copy]);
                    self.resident_barrier(cmd);
                    d.cmd_copy_buffer_to_image(cmd, buf.h, a.dst_image, images087::GENERAL, &[adp_copy]);
                } else {
                    d.cmd_copy_image_to_buffer(cmd, a.dst_image, images087::GENERAL, buf.h, &[adp_copy]);
                    self.resident_barrier(cmd);
                    d.cmd_copy_buffer_to_image(cmd, buf.h, a.src_image, images087::GENERAL, &[res_copy]);
                }
            }
        }
    }

    unsafe fn compare_sampler(&self, scope: &mut Scope) -> Result<vk::Sampler> {
        let info = vk::SamplerCreateInfo::default()
            .min_filter(vk::Filter::LINEAR)
            .mag_filter(vk::Filter::LINEAR)
            .mipmap_mode(vk::SamplerMipmapMode::NEAREST)
            .address_mode_u(vk::SamplerAddressMode::CLAMP_TO_EDGE)
            .address_mode_v(vk::SamplerAddressMode::CLAMP_TO_EDGE)
            .address_mode_w(vk::SamplerAddressMode::CLAMP_TO_EDGE)
            .compare_enable(true)
            .compare_op(vk::CompareOp::LESS_OR_EQUAL);
        let h = self.device.create_sampler(&info, None)?;
        scope.own(move |d| d.destroy_sampler(h, None));
        Ok(h)
    }

    pub(crate) fn kernel(&self, lib: &Lib, name: &str) -> Result<Kernel> {
        if !self.compute_queue || lib.ty(name)? != 3 {
            return Err("expected compute kernel and queue".into());
        }
        let mut bindings = vec![];
        let mut push = 0;
        let d = &self.device;
        let mut scope = Scope::new(d);
        let mut fixed_samplers = HashMap::new();
        let mut constant_buffers = HashMap::new();
        let mut buffer_minimums = HashMap::new();
        let mut info = [
            self.limits.max_compute_work_group_invocations.min(1024),
            self.subgroup_size,
            0,
        ];
        let (words, entry, source) = match lib {
            Lib::Msl { words, entries } => {
                crate::shaders::check_module(words, &self.scalar, true)?;
                info[2] = static_shared(words, name)?;
                if info[2] > self.limits.max_compute_shared_memory_size {
                    return Err("kernel static threadgroup memory exceeds device limit".into());
                }
                let msl_images = msl_image_bindings(words, name);
                let e = entries
                    .iter()
                    .find(|e| e["name"] == name)
                    .ok_or("missing kernel")?;
                if !e["embedded_samplers"].as_array().is_some_and(Vec::is_empty) {
                    return Err("embedded compute samplers unsupported".into());
                }
                let mut slots = vec![];
                let mut shared = vec![];
                for b in e["bindings"].as_array().ok_or("missing kernel bindings")? {
                    let slot = number(&b["metal_index"])?;
                    if b["kind"] == "ThreadgroupMemory" && slot < 31 {
                        let elem = number(&b["element_size"])?;
                        if elem == 0 {
                            return Err("invalid threadgroup element size".into());
                        }
                        shared.push((slot, number(&b["spec_id"])?, elem));
                        continue;
                    }
                    let set = number(&b["descriptor"]["set"])?;
                    let binding = number(&b["descriptor"]["binding"])?;
                    if set != 0 {
                        return Err("invalid kernel set".into());
                    }
                    let (ty, texture) = match b["kind"].as_str() {
                        Some("Buffer")
                            if slot < 31 && binding == 0 && b["member"] == slots.len() =>
                        {
                            slots.push(slot);
                            continue;
                        }
                        Some("Sampler") if slot < 16 => (Ty::SAMPLER, None),
                        Some("Texture") if slot < 128 => {
                            let (ty, reads) = match b["texture_access"].as_str() {
                                Some("Read" | "Sample") => (Ty::SAMPLED_IMAGE, true),
                                Some("Write") => (Ty::STORAGE_IMAGE, false),
                                Some("ReadWrite") => (Ty::STORAGE_IMAGE, true),
                                _ => return Err("invalid compute image access".into()),
                            };
                            let mut tb = msl_images.get(&(set, binding)).copied().unwrap_or(
                                TextureBinding {
                                    texture_type: TextureType::Type2D,
                                    sampled_type: m::SampledType::Float,
                                    depth_compare: false,
                                    storage: ty == Ty::STORAGE_IMAGE,
                                    reads,
                                },
                            );
                            tb.storage = ty == Ty::STORAGE_IMAGE;
                            tb.reads = reads;
                            (ty, Some(tb))
                        }
                        _ => return Err("unsupported MSL compute binding".into()),
                    };
                    bindings.push(Descriptor {
                        set,
                        binding,
                        ty,
                        slots: vec![slot],
                        texture,
                        compare_sampler: false,
                    });
                }
                if !slots.is_empty() {
                    bindings.push(Descriptor {
                        set: 0,
                        binding: 0,
                        ty: Ty::UNIFORM_BUFFER,
                        slots,
                        texture: None,
                        compare_sampler: false,
                    })
                }
                let mask = e
                    .get("grid_size_spec_ids")
                    .map(|v| serde_json::from_value(v.clone()))
                    .transpose()?;
                (words.clone(), name.to_owned(), Source::Msl { mask, shared })
            }
            Lib::Air(lib) => {
                let desc = m::ComputePipelineDescriptor::new(m::StageSource::Function(
                    m::FunctionDescriptor::new(lib.function(name)?),
                ));
                let p = self
                    .compiler
                    .compile_compute_pipeline(&desc, &metal2vulkan::Budget::standard())?;
                self.compiler
                    .profile()
                    .check(&p.requirements)
                    .map_err(|e| format!("AIR kernel requirements: {e:?}"))?;
                if p.interface.needs_handle_translation
                    || p.interface.needs_pointer_translation
                    || p.stage.required_subgroup_size.is_some()
                    || p.stage.stage_flags.as_raw() != 0
                {
                    return Err("unsupported AIR compute interface".into());
                }
                for set in &p.layout.sets {
                    for b in &set.bindings {
                        let ty: Ty = b.ty.into();
                        if b.count != 1
                            || b.flags.as_raw() != 0
                            || set.flags.as_raw() != 0
                            || !b.immutable_samplers.is_empty()
                        {
                            return Err("unsupported AIR kernel layout".into());
                        }
                        if let Some(desc) = b.immutable_sampler {
                            if desc.max_anisotropy.is_some()
                                || desc.ycbcr.is_some()
                                || desc.border_components.is_some()
                                || desc.reduction
                                    != metal2vulkan::vk::SamplerReductionMode::WEIGHTED_AVERAGE
                            {
                                return Err("unsupported constexpr sampler".into());
                            }
                            let (mut reduction, mut border) =
                                (Default::default(), Default::default());
                            let info = metal2vulkan::ash_interop::sampler_create_info(
                                &desc,
                                &mut reduction,
                                &mut border,
                            );
                            let sampler = unsafe { d.create_sampler(&info, None)? };
                            scope.own(move |d| unsafe { d.destroy_sampler(sampler, None) });
                            fixed_samplers.insert((set.set, b.binding), sampler);
                        }
                        let mut extra = None;
                        let mut texture = None;
                        let mut compare_sampler = false;
                        let slot = match (b.source, ty) {
                            (
                                m::BindingSource::Synthetic {
                                    binding: m::SyntheticBinding::ConstantBlob,
                                    ..
                                },
                                Ty::STORAGE_BUFFER | Ty::UNIFORM_BUFFER,
                            ) => {
                                let bytes = p
                                    .stage
                                    .constant_blob
                                    .as_deref()
                                    .ok_or("missing AIR constant data")?;
                                let (usage, max) = if ty == Ty::STORAGE_BUFFER {
                                    (
                                        vk::BufferUsageFlags::STORAGE_BUFFER,
                                        self.limits.max_storage_buffer_range,
                                    )
                                } else {
                                    (
                                        vk::BufferUsageFlags::UNIFORM_BUFFER,
                                        self.limits.max_uniform_buffer_range,
                                    )
                                };
                                if bytes.is_empty() || bytes.len() > max as usize {
                                    return Err("invalid AIR constant buffer size".into());
                                }
                                let buf = unsafe {
                                    self.buffer(&mut scope, usage, bytes.len(), Some(bytes))?
                                };
                                constant_buffers.insert((set.set, b.binding), buf);
                                0
                            }
                            (m::BindingSource::Buffer(s), Ty::STORAGE_BUFFER) if s.index < 31 => {
                                if let Some(m::SlotInterface::Buffer(buf)) =
                                    p.interface.slots.get(&s)
                                {
                                    if let m::Window::Bounded { start, len } = buf.window {
                                        let end = u64::try_from(start)?
                                            .checked_add(len)
                                            .ok_or("AIR buffer window overflow")?;
                                        buffer_minimums.insert(s.index, end);
                                    }
                                }
                                s.index
                            }
                            (
                                m::BindingSource::Texture(s)
                                | m::BindingSource::SeparateTexture { texture: s, .. },
                                Ty::STORAGE_IMAGE | Ty::SAMPLED_IMAGE,
                            ) if s.index < 128 => {
                                texture = Some(validate_air_texture(p.interface.slots.get(&s), ty)?);
                                s.index
                            }
                            (m::BindingSource::Sampler(s), Ty::SAMPLER) if s.index < 16 => {
                                compare_sampler = matches!(
                                    p.interface.slots.get(&s),
                                    Some(m::SlotInterface::Sampler(sm)) if sm.compare
                                );
                                s.index
                            }
                            (
                                m::BindingSource::SeparateSampler { stage, sampler },
                                Ty::SAMPLER,
                            ) => match sampler.sampler {
                                m::SamplerRef::Slot(i) if i < 16 => {
                                    let sref = m::SlotRef {
                                        stage,
                                        class: m::SlotClass::Sampler,
                                        index: i,
                                    };
                                    compare_sampler = matches!(
                                        p.interface.slots.get(&sref),
                                        Some(m::SlotInterface::Sampler(sm)) if sm.compare
                                    );
                                    i
                                }
                                _ if b.immutable_sampler.is_some() => 0,
                                _ => return Err("unsupported AIR sampler".into()),
                            },
                            (
                                m::BindingSource::CombinedTextureSampler { texture: tex_slot, sampler },
                                Ty::COMBINED_IMAGE_SAMPLER,
                            ) if tex_slot.index < 128 => {
                                if b.immutable_sampler.is_none() {
                                    let m::SamplerRef::Slot(i) = sampler.sampler else {
                                        return Err("invalid combined sampler".into());
                                    };
                                    extra = Some(i);
                                }
                                let tb = validate_air_texture(p.interface.slots.get(&tex_slot), ty)?;
                                compare_sampler = tb.depth_compare;
                                texture = Some(tb);
                                tex_slot.index
                            }
                            other => {
                                return Err(format!(
                                    "unsupported AIR compute descriptor {:?}",
                                    other.0
                                )
                                .into())
                            }
                        };
                        bindings.push(Descriptor {
                            set: set.set,
                            binding: b.binding,
                            ty,
                            slots: std::iter::once(slot).chain(extra).collect(),
                            texture,
                            compare_sampler,
                        });
                    }
                }
                let mut fields = vec![];
                for placement in &p.interface.push {
                    if placement.argument_table_size != 0 {
                        return Err("AIR compute argument table unsupported".into());
                    }
                    if let Some((0, n)) = placement.push_range {
                        push = n
                    }
                    for f in &placement.fields {
                        if !matches!(
                            f.field,
                            m::PushField::SlotBindOffset(_)
                                | m::PushField::DispatchRegion
                                | m::PushField::TailWord
                        ) || !matches!(f.loc,m::PushLoc::Push{offset} if offset.checked_add(f.size).is_some_and(|end|end<=push))
                        {
                            return Err(
                                format!("unsupported AIR compute push {:?}", f.field).into()
                            );
                        }
                        fields.push(*f);
                    }
                }
                info = [
                    p.metal_info.max_total_threads_per_threadgroup,
                    p.metal_info.thread_execution_width,
                    p.metal_info.static_threadgroup_memory_length,
                ];
                (
                    p.stage.spirv,
                    p.stage.entry_point,
                    Source::Air {
                        specs: p.stage.specialization.constants,
                        fields,
                    },
                )
            }
        };
        let mut sets = vec![];
        for i in 0..bindings.iter().map(|b| b.set + 1).max().unwrap_or(0) {
            let items: Vec<_> = bindings
                .iter()
                .filter(|b| b.set == i)
                .map(|b| {
                    vk::DescriptorSetLayoutBinding::default()
                        .binding(b.binding)
                        .descriptor_count(1)
                        .descriptor_type(b.ty)
                        .stage_flags(vk::ShaderStageFlags::COMPUTE)
                })
                .collect();
            let set = unsafe {
                d.create_descriptor_set_layout(
                    &vk::DescriptorSetLayoutCreateInfo::default().bindings(&items),
                    None,
                )?
            };
            scope.own(move |d| unsafe { d.destroy_descriptor_set_layout(set, None) });
            sets.push(set);
        }
        let ranges: Vec<_> = (push != 0)
            .then(|| {
                vk::PushConstantRange::default()
                    .size(push)
                    .stage_flags(vk::ShaderStageFlags::COMPUTE)
            })
            .into_iter()
            .collect();
        let layout = unsafe {
            d.create_pipeline_layout(
                &vk::PipelineLayoutCreateInfo::default()
                    .set_layouts(&sets)
                    .push_constant_ranges(&ranges),
                None,
            )?
        };
        scope.own(move |d| unsafe { d.destroy_pipeline_layout(layout, None) });
        let k = Kernel {
            source,
            words,
            name: CString::new(entry)?,
            bindings,
            sets,
            layout,
            push,
            info,
            fixed_samplers,
            constant_buffers,
            buffer_minimums,
            variants: Default::default(),
            _resources: scope,
        };
        // Verify driver acceptance before returning an MTLComputePipelineState.
        self.compute_variant(&k, [1; 3], None, false, &HashMap::new(), &HashMap::new())?;
        Ok(k)
    }

    fn compute_variant(
        &self,
        k: &Kernel,
        local: [u32; 3],
        grid: Option<[u32; 3]>,
        multi: bool,
        shared: &HashMap<u32, u32>,
        formats: &HashMap<u32, u32>,
    ) -> Result<Rc<Variant>> {
        let mut constants = vec![];
        match &k.source {
            Source::Msl { mask, shared: args } => {
                // Vulkan 1.2 has no LocalSizeId without maintenance4. Convert
                // the mode to LocalSize and specialize its builtin operands too.
                constants.extend((0..3).map(|i| (i as u32, local[i])));
                if let Some(grid) = grid {
                    let ids = mask.ok_or("nonuniform workgroups require a maskable MSL kernel")?;
                    constants.extend(ids.into_iter().zip(grid));
                }
                for &(slot, id, elem) in args {
                    constants.push((
                        id,
                        shared
                            .get(&slot)
                            .copied()
                            .unwrap_or(0)
                            .div_ceil(elem)
                            .max(1),
                    ));
                }
            }
            Source::Air { specs, .. } => {
                let sizes = m::threadgroup_constants(local);
                for c in specs {
                    let v = if let Some((_, v)) = sizes.iter().find(|(key, _)| *key == c.key) {
                        *v as u32
                    } else {
                        match c.key {
                            m::SpecKey::MultiRegion => u32::from(multi),
                            m::SpecKey::TgLength(slot) => shared.get(&slot).copied().unwrap_or(0),
                            m::SpecKey::SparseTexture(_)
                            | m::SpecKey::NearestPixelSampler(_)
                            | m::SpecKey::SamplerAnisotropy(_)
                            | m::SpecKey::SamplerMinLevel(_)
                            | m::SpecKey::OffsetBaseAxes(_) => 0,
                            m::SpecKey::SamplerState { fields, .. }
                                if fields
                                    & !(SamplerWord::PIXEL_COORDINATES
                                        | SamplerWord::CUBIC
                                        | SamplerWord::ANISOTROPIC
                                        | SamplerWord::REDUCTION)
                                    == 0 =>
                            {
                                0
                            }
                            m::SpecKey::OutOfBoundsAlpha(s) => {
                                u32::from(matches!(formats.get(&s.index), Some(10 | 30)))
                            }
                            m::SpecKey::ConstantLanes(s) => match formats.get(&s.index) {
                                Some(10) => 0x8e,
                                Some(30) => 0x8c,
                                _ => 0,
                            },
                            other => {
                                return Err(format!(
                                    "unsupported AIR compute specialization: {other:?}"
                                )
                                .into())
                            }
                        }
                    };
                    constants.push((c.id, v));
                }
            }
        }
        if let Some(v) = k.variants.borrow().get(&constants) {
            return Ok(v.clone());
        }
        let key = constants.clone();
        let code = match k.source {
            Source::Air { .. } => {
                let words = m::specialize(
                    &k.words,
                    &constants
                        .iter()
                        .map(|&(i, v)| (i, v as u64))
                        .collect::<Vec<_>>(),
                )?;
                constants.clear();
                words
            }
            Source::Msl { .. } => {
                let mut code = k.words.to_vec();
                let mut pos = 5;
                while pos < code.len() {
                    let n = (code[pos] >> 16) as usize;
                    if code[pos] as u16 == 331 && n == 6 && code[pos + 2] == 38 {
                        code[pos] = (6 << 16) | 16;
                        code[pos + 2] = 17;
                        code[pos + 3..pos + 6].copy_from_slice(&local)
                    }
                    pos += n;
                }
                code
            }
        };
        let entries: Vec<_> = constants
            .iter()
            .enumerate()
            .map(|(i, (id, _))| {
                vk::SpecializationMapEntry::default()
                    .constant_id(*id)
                    .size(4)
                    .offset(i as u32 * 4)
            })
            .collect();
        let bytes: Vec<_> = constants
            .iter()
            .flat_map(|(_, v)| v.to_le_bytes())
            .collect();
        let spec = vk::SpecializationInfo::default()
            .map_entries(&entries)
            .data(&bytes);
        let d = &self.device;
        unsafe {
            let module =
                d.create_shader_module(&vk::ShaderModuleCreateInfo::default().code(&code), None)?;
            let stage = vk::PipelineShaderStageCreateInfo::default()
                .stage(vk::ShaderStageFlags::COMPUTE)
                .module(module)
                .name(&k.name)
                .specialization_info(&spec);
            let result = d.create_compute_pipelines(
                self.pipelines.handle,
                &[vk::ComputePipelineCreateInfo::default()
                    .layout(k.layout)
                    .stage(stage)],
                None,
            );
            d.destroy_shader_module(module, None);
            let p = result.map_err(|(ps, e)| {
                for p in ps {
                    d.destroy_pipeline(p, None)
                }
                e
            })?[0];
            self.pipelines.dirty.set(true);
            let mut scope = Scope::new(d);
            scope.own(move |d| d.destroy_pipeline(p, None));
            let variant = Rc::new(Variant {
                handle: p,
                _scope: scope,
            });
            insert_variant(&mut k.variants.borrow_mut(), key, variant.clone());
            Ok(variant)
        }
    }

    pub(crate) fn dispatch_compute(
        &self,
        k: &Kernel,
        dispatch: &Dispatch,
        resources: &HashMap<u32, Resource>,
    ) -> Result<Vec<u8>> {
        let groups = dispatch.groups();
        let invocations = dispatch
            .local
            .iter()
            .try_fold(1u32, |a, b| a.checked_mul(*b))
            .ok_or("workgroup overflow")?;
        let shared = dispatch
            .shared
            .values()
            .try_fold(k.info[2], |a, b| a.checked_add(*b))
            .ok_or("threadgroup memory overflow")?;
        if invocations > k.info[0]
            || shared > self.limits.max_compute_shared_memory_size
            || (0..3).any(|i| {
                dispatch.local[i] > self.limits.max_compute_work_group_size[i]
                    || groups[i] > self.limits.max_compute_work_group_count[i]
            })
        {
            return Err("dispatch exceeds device limits".into());
        }
        let grid = if dispatch.mode == 1 {
            dispatch.extent
        } else {
            let mut size = [0; 3];
            for i in 0..3 {
                size[i] = groups[i]
                    .checked_mul(dispatch.local[i])
                    .ok_or("compute grid overflow")?
            }
            size
        };
        let ragged = (0..3).any(|i| grid[i] % dispatch.local[i] != 0);
        let d = &self.device;
        let mut scope = Scope::new(d);
        let mut formats = HashMap::new();
        for (&slot, &handle) in &dispatch.textures {
            formats.insert(
                slot,
                images087::Image087::get(resources, [handle, 0, 0])?.metal,
            );
        }
        for handle in dispatch.samplers.values() {
            if !matches!(
                resources.get(handle).map(|r| &r.object),
                Some(Sampled::Sampler(_))
            ) {
                return Err("invalid compute sampler handle".into());
            }
        }
        for (slot, min) in &k.buffer_minimums {
            let (root, offset) = dispatch.buffers.get(slot).ok_or("missing AIR buffer")?;
            if (dispatch.data[root].len() as u64) - u64::from(*offset) < *min {
                return Err("undersized AIR compute buffer".into());
            }
        }
        let multi = ragged && matches!(k.source, Source::Air { .. });
        let mut regions = vec![([0; 3], dispatch.local, groups)];
        // Metal's edge workgroups have fewer actual threads. AIR exposes a
        // region base and nominal group size, so split full/edge runs per axis.
        if multi {
            for i in 0..3 {
                let rem = grid[i] % dispatch.local[i];
                if rem == 0 {
                    continue;
                }
                let full = grid[i] / dispatch.local[i];
                let mut tails = vec![];
                for (base, local, count) in &mut regions {
                    count[i] = full;
                    let mut tail = (*base, *local, *count);
                    tail.0[i] = full;
                    tail.1[i] = rem;
                    tail.2[i] = 1;
                    tails.push(tail)
                }
                regions.retain(|r| !r.2.contains(&0));
                regions.extend(tails);
            }
        }
        let mut variants = vec![];
        for (base, local, count) in regions {
            let pipeline = self.compute_variant(
                k,
                local,
                (ragged && !multi).then_some(grid),
                multi,
                &dispatch.shared,
                &formats,
            )?;
            variants.push((base, count, pipeline));
        }
        let mut buffers = HashMap::new();
        unsafe {
            // Every root is read back for the reply: prefer HOST_CACHED memory.
            for (&slot, &bytes) in &dispatch.data {
                let buf = self.buffer_for(
                    &mut scope,
                    vk::BufferUsageFlags::STORAGE_BUFFER
                        | vk::BufferUsageFlags::SHADER_DEVICE_ADDRESS,
                    bytes.len(),
                    Some(bytes),
                    true,
                )?;
                buffers.insert(slot, buf);
            }
            let mut sets = vec![];
            if !k.sets.is_empty() {
                let mut counts = HashMap::new();
                for b in &k.bindings {
                    *counts.entry(b.ty).or_insert(0) += 1;
                }
                let sizes: Vec<_> = counts
                    .into_iter()
                    .map(|(ty, descriptor_count)| vk::DescriptorPoolSize {
                        ty,
                        descriptor_count,
                    })
                    .collect();
                let pool = d.create_descriptor_pool(
                    &vk::DescriptorPoolCreateInfo::default()
                        .max_sets(k.sets.len() as u32)
                        .pool_sizes(&sizes),
                    None,
                )?;
                scope.own(move |d| d.destroy_descriptor_pool(pool, None));
                sets = d.allocate_descriptor_sets(
                    &vk::DescriptorSetAllocateInfo::default()
                        .descriptor_pool(pool)
                        .set_layouts(&k.sets),
                )?;
            }
            let mut push = vec![0; k.push as usize];
            if let Source::Air { fields, .. } = &k.source {
                for f in fields {
                    let m::PushLoc::Push { offset } = f.loc else {
                        return Err("invalid push placement".into());
                    };
                    let dest = &mut push[offset as usize..(offset + f.size) as usize];
                    match f.field {
                        m::PushField::DispatchRegion => dest.copy_from_slice(
                            &m::region_bytes([0; 3], grid, dispatch.local)
                                .ok_or("invalid nominal size")?,
                        ),
                        m::PushField::SlotBindOffset(s) => {
                            let (_, off) =
                                dispatch.buffers.get(&s.index).ok_or("unbound AIR buffer")?;
                            dest.copy_from_slice(&off.to_le_bytes());
                        }
                        _ => (),
                    }
                }
            }
            let mut adapted = vec![];
            for b in &k.bindings {
                let write = vk::WriteDescriptorSet::default()
                    .dst_set(sets[b.set as usize])
                    .dst_binding(b.binding)
                    .descriptor_type(b.ty);
                let slot = b.slots[0];
                if matches!(b.ty, Ty::STORAGE_BUFFER | Ty::UNIFORM_BUFFER) {
                    let buf = if let Some(buf) = k.constant_buffers.get(&(b.set, b.binding)) {
                        *buf
                    } else if b.ty == Ty::UNIFORM_BUFFER {
                        let mut addresses = vec![];
                        for slot in &b.slots {
                            let (root, offset) =
                                dispatch.buffers.get(slot).ok_or("missing compute buffer")?;
                            let address = d.get_buffer_device_address(
                                &vk::BufferDeviceAddressInfo::default().buffer(buffers[root].h),
                            );
                            addresses.extend((address + u64::from(*offset)).to_le_bytes());
                        }
                        self.buffer(
                            &mut scope,
                            vk::BufferUsageFlags::UNIFORM_BUFFER,
                            addresses.len(),
                            Some(&addresses),
                        )?
                    } else {
                        let (root, off) =
                            dispatch.buffers.get(&slot).ok_or("missing AIR buffer")?;
                        if *off != 0
                            && !matches!(&k.source,Source::Air{fields,..} if fields.iter().any(|f|matches!(f.field,m::PushField::SlotBindOffset(s) if s.index==slot)))
                        {
                            return Err("AIR buffer offset not representable".into());
                        }
                        let buf = buffers[root];
                        if buf.n > u64::from(self.limits.max_storage_buffer_range) {
                            return Err("AIR buffer exceeds descriptor range".into());
                        }
                        buf
                    };
                    d.update_descriptor_sets(
                        &[write.buffer_info(&[vk::DescriptorBufferInfo::default()
                            .buffer(buf.h)
                            .range(buf.n)])],
                        &[],
                    );
                } else {
                    let mut image = vk::DescriptorImageInfo::default();
                    if let Some(s) = k.fixed_samplers.get(&(b.set, b.binding)) {
                        image = image.sampler(*s);
                    } else if matches!(b.ty, Ty::SAMPLER | Ty::COMBINED_IMAGE_SAMPLER) {
                        let id = dispatch
                            .samplers
                            .get(b.slots.last().unwrap())
                            .ok_or("unbound compute sampler")?;
                        let Some(Sampled::Sampler(s)) = resources.get(id).map(|r| &r.object) else {
                            return Err("unknown compute sampler".into());
                        };
                        let sampler = if b.compare_sampler {
                            self.compare_sampler(&mut scope)?
                        } else {
                            *s
                        };
                        image = image.sampler(sampler);
                    }
                    if b.ty != Ty::SAMPLER {
                        let id = *dispatch
                            .textures
                            .get(&slot)
                            .ok_or("unbound compute texture")?;
                        let obj = images087::Image087::get(resources, [id, 0, 0])?;
                        let tb = b.texture.unwrap_or(TextureBinding {
                            texture_type: TextureType::Type2D,
                            sampled_type: m::SampledType::Float,
                            depth_compare: false,
                            storage: b.ty == Ty::STORAGE_IMAGE,
                            reads: b.ty != Ty::STORAGE_IMAGE,
                        });
                        let view =
                            self.prepare_compute_texture_view(&mut scope, obj, tb, &mut adapted)?;
                        image = image.image_view(view).image_layout(images087::GENERAL);
                    }
                    d.update_descriptor_sets(&[write.image_info(&[image])], &[]);
                }
            }
            let indirect = if dispatch.mode == 2 {
                let bytes: Vec<_> = groups.into_iter().flat_map(u32::to_le_bytes).collect();
                Some(self.buffer(
                    &mut scope,
                    vk::BufferUsageFlags::INDIRECT_BUFFER,
                    12,
                    Some(&bytes),
                )?)
            } else {
                None
            };
            let cmd = self.begin087(&mut scope)?;
            if !adapted.is_empty() {
                for a in &adapted {
                    let range = vk::ImageSubresourceRange::default()
                        .aspect_mask(a.layout.aspect)
                        .level_count(a.layout.mip_levels)
                        .layer_count(a.layout.array_layers);
                    d.cmd_pipeline_barrier(
                        cmd,
                        vk::PipelineStageFlags::TOP_OF_PIPE,
                        vk::PipelineStageFlags::ALL_COMMANDS,
                        vk::DependencyFlags::empty(),
                        &[],
                        &[],
                        &[vk::ImageMemoryBarrier::default()
                            .image(a.dst_image)
                            .subresource_range(range)
                            .old_layout(U)
                            .new_layout(images087::GENERAL)
                            .src_queue_family_index(vk::QUEUE_FAMILY_IGNORED)
                            .dst_queue_family_index(vk::QUEUE_FAMILY_IGNORED)
                            .dst_access_mask(
                                vk::AccessFlags::MEMORY_READ | vk::AccessFlags::MEMORY_WRITE,
                            )],
                    );
                    if a.read_in {
                        self.record_adapted_copy(cmd, a, true);
                    }
                }
                self.resident_barrier(cmd);
            }
            if !sets.is_empty() {
                d.cmd_bind_descriptor_sets(
                    cmd,
                    vk::PipelineBindPoint::COMPUTE,
                    k.layout,
                    0,
                    &sets,
                    &[],
                );
            }
            for &(base, count, ref pipeline) in &variants {
                if multi {
                    if let Source::Air { fields, .. } = &k.source {
                        for f in fields {
                            if let (m::PushField::DispatchRegion, m::PushLoc::Push { offset }) =
                                (f.field, f.loc)
                            {
                                push[offset as usize..(offset + 32) as usize].copy_from_slice(
                                    &m::region_bytes(base, grid, dispatch.local)
                                        .ok_or("invalid nominal size")?,
                                );
                            }
                        }
                    }
                }
                d.cmd_bind_pipeline(cmd, vk::PipelineBindPoint::COMPUTE, pipeline.handle);
                if !push.is_empty() {
                    d.cmd_push_constants(cmd, k.layout, vk::ShaderStageFlags::COMPUTE, 0, &push);
                }
                if let Some(buf) = indirect {
                    d.cmd_dispatch_indirect(cmd, buf.h, 0)
                } else {
                    d.cmd_dispatch(cmd, count[0], count[1], count[2])
                }
            }
            self.resident_barrier(cmd);
            if adapted.iter().any(|a| a.write_out) {
                for a in &adapted {
                    if a.write_out {
                        self.record_adapted_copy(cmd, a, false);
                    }
                }
                self.resident_barrier(cmd);
            }
            d.cmd_pipeline_barrier(
                cmd,
                vk::PipelineStageFlags::COMPUTE_SHADER,
                vk::PipelineStageFlags::HOST,
                vk::DependencyFlags::empty(),
                &[vk::MemoryBarrier::default()
                    .src_access_mask(vk::AccessFlags::SHADER_WRITE)
                    .dst_access_mask(vk::AccessFlags::HOST_READ)],
                &[],
                &[],
            );
            self.finish(cmd, &mut scope)?;
        }
        let mut reply = vec![];
        for root in dispatch.data.keys() {
            reply.extend(self.read_buffer(buffers[root])?);
        }
        Ok(reply)
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn variant_cache_evicts_one_unused_entry_instead_of_clearing() {
        let mut cache = HashMap::new();
        let held: Vec<_> = (0..MAX_VARIANTS as u32 - 1).map(Rc::new).collect();
        for (i, v) in held.iter().enumerate() {
            insert_variant(&mut cache, i as u32, v.clone());
        }
        insert_variant(&mut cache, 100, Rc::new(100));
        assert_eq!(cache.len(), MAX_VARIANTS);
        // Full: the only entry without an outside owner (100) is the one evicted.
        insert_variant(&mut cache, 200, Rc::new(200));
        assert_eq!(cache.len(), MAX_VARIANTS);
        assert!(!cache.contains_key(&100) && cache.contains_key(&200));
        assert!((0..MAX_VARIANTS as u32 - 1).all(|k| cache.contains_key(&k)));
        // Replacing an existing key never evicts another.
        insert_variant(&mut cache, 0, held[0].clone());
        assert_eq!(cache.len(), MAX_VARIANTS);
        assert!(cache.contains_key(&200));
    }

    #[test]
    fn compute_texture_validation_supports_1d_2darray_3d_cube_int_uint_and_compare() -> Result<()> {
        let rw = m::TextureAccess::new(false, true, true);
        let ro = m::TextureAccess::new(true, true, false);
        for tex_ty in [
            TextureType::Type1D,
            TextureType::Type1DArray,
            TextureType::Type2D,
            TextureType::Type2DArray,
            TextureType::Type3D,
            TextureType::Cube,
            TextureType::CubeArray,
        ] {
            for sampled in [m::SampledType::Float, m::SampledType::Sint, m::SampledType::Uint] {
                let s = validate_texture_descriptor(tex_ty, sampled, false, false, ro, Ty::SAMPLED_IMAGE)?;
                assert_eq!(s.texture_type, tex_ty);
                assert_eq!(s.sampled_type, sampled);
                assert!(!s.storage && s.reads);
                let w = validate_texture_descriptor(tex_ty, sampled, false, true, rw, Ty::STORAGE_IMAGE)?;
                assert_eq!(w.texture_type, tex_ty);
                assert!(w.storage && w.reads);
            }
        }
        // Depth-compare is accepted on sampled 2D/2DArray/Cube/CubeArray float textures
        // and rejected on storage images, 3D/1D textures, and integer sampled types.
        for tex_ty in [
            TextureType::Type2D,
            TextureType::Type2DArray,
            TextureType::Cube,
            TextureType::CubeArray,
        ] {
            let cmp = validate_texture_descriptor(
                tex_ty,
                m::SampledType::Float,
                true,
                false,
                ro,
                Ty::COMBINED_IMAGE_SAMPLER,
            )?;
            assert!(cmp.depth_compare);
            assert!(validate_texture_descriptor(
                tex_ty,
                m::SampledType::Float,
                true,
                true,
                rw,
                Ty::STORAGE_IMAGE,
            )
            .is_err());
        }
        assert!(validate_texture_descriptor(
            TextureType::Type3D,
            m::SampledType::Float,
            true,
            false,
            ro,
            Ty::SAMPLED_IMAGE,
        )
        .is_err());
        assert!(validate_texture_descriptor(
            TextureType::Type2D,
            m::SampledType::Uint,
            true,
            false,
            ro,
            Ty::SAMPLED_IMAGE,
        )
        .is_err());
        assert!(validate_texture_descriptor(
            TextureType::TextureBuffer,
            m::SampledType::Float,
            false,
            false,
            ro,
            Ty::SAMPLED_IMAGE,
        )
        .is_err());
        assert!(validate_texture_descriptor(
            TextureType::Type2DMultisample,
            m::SampledType::Float,
            false,
            false,
            ro,
            Ty::SAMPLED_IMAGE,
        )
        .is_err());
        Ok(())
    }

    #[test]
    fn compute_3d_lut_wire_decode_and_vulkan_view_resolution() -> Result<()> {
        // Legacy 3-word 0x870c record remains backward-compatible as flat 2D.
        assert_eq!(
            ComputeTextureMeta::decode_wire_texture_binding(&[1, 3, 42])?,
            (3, 42, TextureType::Type2D, 1, 1)
        );
        // Extended 6-word 3D LUT record (MTLTextureType3D = 7, depth = 33, arrayLength = 1).
        assert_eq!(
            ComputeTextureMeta::decode_wire_texture_binding(&[1, 0, 99, 7, 33, 1])?,
            (0, 99, TextureType::Type3D, 33, 1)
        );
        // Extended 2D-array and CubeArray records.
        assert_eq!(
            ComputeTextureMeta::decode_wire_texture_binding(&[1, 2, 77, 3, 1, 8])?,
            (2, 77, TextureType::Type2DArray, 1, 8)
        );
        assert_eq!(
            ComputeTextureMeta::decode_wire_texture_binding(&[1, 4, 88, 6, 1, 2])?,
            (4, 88, TextureType::CubeArray, 1, 2)
        );
        // Reject malformed wire records.
        assert!(ComputeTextureMeta::decode_wire_texture_binding(&[1, 0, 99, 7, 0, 1]).is_err());
        assert!(ComputeTextureMeta::decode_wire_texture_binding(&[1, 0, 99, 7, 33, 2]).is_err());
        assert!(ComputeTextureMeta::decode_wire_texture_binding(&[1, 0, 99, 2, 2, 1]).is_err());
        assert!(ComputeTextureMeta::decode_wire_texture_binding(&[1, 0, 99, 99, 1, 1]).is_err());
        assert!(ComputeTextureMeta::decode_wire_texture_binding(&[1, 0]).is_err());

        // Resolve 33x33x33 RGBA16Float 3D LUT (YouTube tonemap_3d_lut / GenerateLUT).
        let lut = ComputeTextureMeta {
            texture_type: TextureType::Type3D,
            width: 33,
            height: 33,
            depth: 33,
            array_length: 1,
            mip_levels: 1,
            metal_format: 115, // RGBA16Float
            sampled_type: m::SampledType::Float,
            depth_compare: false,
            storage: false,
        };
        let resolved = lut.resolve_vulkan()?;
        assert!(resolved.image_type == vk::ImageType::TYPE_3D);
        assert!(resolved.view_type == vk::ImageViewType::TYPE_3D);
        assert!(resolved.extent == vk::Extent3D { width: 33, height: 33, depth: 33 });
        assert_eq!(resolved.array_layers, 1);
        assert!(resolved.format == vk::Format::R16G16B16A16_SFLOAT);
        assert_eq!(resolved.bpp, 8);

        // CubeArray + Sint + DepthCompare resolutions.
        let cube_arr = ComputeTextureMeta {
            texture_type: TextureType::CubeArray,
            width: 16,
            height: 16,
            depth: 1,
            array_length: 2,
            mip_levels: 1,
            metal_format: 70,
            sampled_type: m::SampledType::Sint,
            depth_compare: false,
            storage: false,
        }
        .resolve_vulkan()?;
        assert!(cube_arr.image_type == vk::ImageType::TYPE_2D);
        assert!(cube_arr.create_flags == vk::ImageCreateFlags::CUBE_COMPATIBLE);
        assert!(cube_arr.view_type == vk::ImageViewType::CUBE_ARRAY);
        assert_eq!(cube_arr.array_layers, 12);
        assert!(cube_arr.format == vk::Format::R8G8B8A8_SINT);

        let depth_cmp = ComputeTextureMeta {
            texture_type: TextureType::Type2D,
            width: 8,
            height: 8,
            depth: 1,
            array_length: 1,
            mip_levels: 1,
            metal_format: 260, // Depth32Float_Stencil8
            sampled_type: m::SampledType::Float,
            depth_compare: true,
            storage: false,
        }
        .resolve_vulkan()?;
        assert!(depth_cmp.format == vk::Format::D32_SFLOAT_S8_UINT);
        assert!(depth_cmp.aspect == vk::ImageAspectFlags::DEPTH);
        Ok(())
    }

    #[test]
    fn vulkan_3d_adapted_copy_places_every_slice_and_mip() -> Result<()> {
        let gpu = Gpu::open()?;
        // 8x8, 8 layers, 2 mips RGBA8 resident -> sampled TYPE_3D (8^3 + 4^3).
        let mut resources = HashMap::new();
        resources.insert(1, gpu.image087([70, 8, 8, 2, 8, 1, 1 | 8 | 16, 2], 64 << 20)?);
        let marker = |level: u8, z: u8, w: u8| -> Vec<u8> {
            (0..w * w).flat_map(|i| [i, z, level, 0x80 | z]).collect()
        };
        for z in 0..8u8 {
            gpu.transfer087(&resources, [1, 0, z as u32], [0, 0, 8, 8], Some(&marker(0, z, 8)))?;
            gpu.transfer087(&resources, [1, 1, z as u32], [0, 0, 4, 4], Some(&marker(1, z, 4)))?;
        }
        unsafe {
            let mut scope = Scope::new(&gpu.device);
            let mut adapted = vec![];
            let obj = images087::Image087::get(&resources, [1, 0, 0])?;
            let tb = TextureBinding {
                texture_type: TextureType::Type3D,
                sampled_type: m::SampledType::Float,
                depth_compare: false,
                storage: false,
                reads: true,
            };
            gpu.prepare_compute_texture_view(&mut scope, obj, tb, &mut adapted)?;
            let a = &adapted[0];
            assert!(a.layout.image_type == vk::ImageType::TYPE_3D);
            assert_eq!(a.layout.mip_levels, 2);
            let out = gpu.buffer(&mut scope, vk::BufferUsageFlags::TRANSFER_DST, 2048 + 256, None)?;
            let cmd = gpu.begin087(&mut scope)?;
            gpu.device.cmd_pipeline_barrier(
                cmd,
                vk::PipelineStageFlags::TOP_OF_PIPE,
                vk::PipelineStageFlags::ALL_COMMANDS,
                vk::DependencyFlags::empty(),
                &[],
                &[],
                &[vk::ImageMemoryBarrier::default()
                    .image(a.dst_image)
                    .subresource_range(
                        vk::ImageSubresourceRange::default()
                            .aspect_mask(a.layout.aspect)
                            .level_count(2)
                            .layer_count(1),
                    )
                    .old_layout(U)
                    .new_layout(images087::GENERAL)
                    .src_queue_family_index(vk::QUEUE_FAMILY_IGNORED)
                    .dst_queue_family_index(vk::QUEUE_FAMILY_IGNORED)
                    .dst_access_mask(vk::AccessFlags::MEMORY_READ | vk::AccessFlags::MEMORY_WRITE)],
            );
            gpu.record_adapted_copy(cmd, a, true);
            gpu.resident_barrier(cmd);
            let copy = |level: u32, w: u32, offset: u64| {
                vk::BufferImageCopy::default()
                    .buffer_offset(offset)
                    .image_subresource(
                        vk::ImageSubresourceLayers::default()
                            .aspect_mask(a.layout.aspect)
                            .mip_level(level)
                            .layer_count(1),
                    )
                    .image_extent(vk::Extent3D { width: w, height: w, depth: w })
            };
            gpu.device.cmd_copy_image_to_buffer(
                cmd,
                a.dst_image,
                images087::GENERAL,
                out.h,
                &[copy(0, 8, 0), copy(1, 4, 2048)],
            );
            gpu.device.cmd_pipeline_barrier(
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
            gpu.finish(cmd, &mut scope)?;
            let got = gpu.read_buffer(out)?;
            let want: Vec<u8> = (0..8u8)
                .flat_map(|z| marker(0, z, 8))
                .chain((0..4u8).flat_map(|z| marker(1, z, 4)))
                .collect();
            assert_eq!(got, want);
        }
        Ok(())
    }

    #[test]
    fn vulkan_3d_lut_and_non2d_texture_views_roundtrip() -> Result<()> {
        let gpu = Gpu::open()?;
        // 1. 33x33x33 RGBA16Float 3D LUT stored in resident 2D-layered Image087 -> adapted TYPE_3D VkImage + VkImageView.
        let lut_res = gpu.image087([115, 33, 33, 1, 33, 1, 1 | 8 | 16 | 512, 2], 64 << 20)?;
        let mut resources = HashMap::new();
        resources.insert(1, lut_res);

        let make_slice = |z: u8| -> Vec<u8> {
            let mut out = Vec::with_capacity(33 * 33 * 8);
            for y in 0..33u8 {
                for x in 0..33u8 {
                    // Valid finite f16-like bit patterns uniquely tagging (x, y, z).
                    out.extend_from_slice(&[x, 0x3c, y, 0x3c, z, 0x3c, 0x00, 0x3c]);
                }
            }
            out
        };
        for z in [0u32, 16, 32] {
            let data = make_slice(z as u8);
            gpu.transfer087(&resources, [1, 0, z], [0, 0, 33, 33], Some(&data))?;
        }

        // Round-trip through real TYPE_3D VkImage (read_in + write_out) on Vulkan!
        unsafe {
            let mut scope = Scope::new(&gpu.device);
            let mut adapted = vec![];
            let obj = images087::Image087::get(&resources, [1, 0, 0])?;
            let tb_3d = TextureBinding {
                texture_type: TextureType::Type3D,
                sampled_type: m::SampledType::Float,
                depth_compare: false,
                storage: true,
                reads: true,
            };
            let view = gpu.prepare_compute_texture_view(&mut scope, obj, tb_3d, &mut adapted)?;
            assert!(view != vk::ImageView::null());
            assert_eq!(adapted.len(), 1);
            assert!(adapted[0].layout.image_type == vk::ImageType::TYPE_3D);
            assert!(adapted[0].layout.view_type == vk::ImageViewType::TYPE_3D);
            assert!(adapted[0].layout.extent == vk::Extent3D { width: 33, height: 33, depth: 33 });
            let cmd = gpu.begin087(&mut scope)?;
            let range = vk::ImageSubresourceRange::default()
                .aspect_mask(adapted[0].layout.aspect)
                .level_count(1)
                .layer_count(1);
            gpu.device.cmd_pipeline_barrier(
                cmd,
                vk::PipelineStageFlags::TOP_OF_PIPE,
                vk::PipelineStageFlags::ALL_COMMANDS,
                vk::DependencyFlags::empty(),
                &[],
                &[],
                &[vk::ImageMemoryBarrier::default()
                    .image(adapted[0].dst_image)
                    .subresource_range(range)
                    .old_layout(U)
                    .new_layout(images087::GENERAL)
                    .src_queue_family_index(vk::QUEUE_FAMILY_IGNORED)
                    .dst_queue_family_index(vk::QUEUE_FAMILY_IGNORED)
                    .dst_access_mask(vk::AccessFlags::MEMORY_READ | vk::AccessFlags::MEMORY_WRITE)],
            );
            gpu.record_adapted_copy(cmd, &adapted[0], true);
            gpu.resident_barrier(cmd);
            gpu.record_adapted_copy(cmd, &adapted[0], false);
            gpu.resident_barrier(cmd);
            gpu.finish(cmd, &mut scope)?;
        }
        for z in [0u32, 16, 32] {
            let got = gpu.transfer087(&resources, [1, 0, z], [0, 0, 33, 33], None)?;
            assert_eq!(got, make_slice(z as u8), "3D LUT slice z={z} mismatch");
        }

        // 2. 1D + Uint staging-buffer adaptation, Cube CUBE_COMPATIBLE view, 2D-Array storage view, and compare sampler.
        resources.insert(2, gpu.image087([70, 16, 1, 1, 1, 1, 1 | 8 | 16 | 512, 2], 64 << 20)?);
        let row1d: Vec<u8> = (0..64u8).collect();
        gpu.transfer087(&resources, [2, 0, 0], [0, 0, 16, 1], Some(&row1d))?;
        resources.insert(3, gpu.image087([70, 4, 4, 1, 6, 1, 1 | 8 | 16 | 512, 2], 64 << 20)?);
        resources.insert(4, gpu.image087([70, 4, 4, 1, 3, 1, 1 | 8 | 16 | 512, 2], 64 << 20)?);
        unsafe {
            let mut scope = Scope::new(&gpu.device);
            let mut adapted = vec![];
            // 1D Uint storage (exercises staging buffer path for 2D <-> 1D + UNORM <-> UINT!)
            let obj1d = images087::Image087::get(&resources, [2, 0, 0])?;
            let v1d = gpu.prepare_compute_texture_view(
                &mut scope,
                obj1d,
                TextureBinding {
                    texture_type: TextureType::Type1D,
                    sampled_type: m::SampledType::Uint,
                    depth_compare: false,
                    storage: true,
                    reads: true,
                },
                &mut adapted,
            )?;
            assert!(v1d != vk::ImageView::null());
            assert_eq!(adapted.len(), 1);
            assert!(adapted[0].staging.is_some());

            // Cube sampled (exercises CUBE_COMPATIBLE image + CUBE view!)
            let obj_cube = images087::Image087::get(&resources, [3, 0, 0])?;
            let vcube = gpu.prepare_compute_texture_view(
                &mut scope,
                obj_cube,
                TextureBinding {
                    texture_type: TextureType::Cube,
                    sampled_type: m::SampledType::Float,
                    depth_compare: false,
                    storage: false,
                    reads: true,
                },
                &mut adapted,
            )?;
            assert!(vcube != vk::ImageView::null());
            assert_eq!(adapted.len(), 2);
            assert!(adapted[1].layout.view_type == vk::ImageViewType::CUBE);

            // 2D-Array storage (zero-copy direct view on resident image!)
            let obj_arr = images087::Image087::get(&resources, [4, 0, 0])?;
            let varr = gpu.prepare_compute_texture_view(
                &mut scope,
                obj_arr,
                TextureBinding {
                    texture_type: TextureType::Type2DArray,
                    sampled_type: m::SampledType::Float,
                    depth_compare: false,
                    storage: true,
                    reads: true,
                },
                &mut adapted,
            )?;
            assert!(varr != vk::ImageView::null());
            assert_eq!(adapted.len(), 2); // zero-copy: no extra adapted image added!

            // Execute 1D Uint staging round-trip on GPU!
            let cmd = gpu.begin087(&mut scope)?;
            let r1d = vk::ImageSubresourceRange::default()
                .aspect_mask(vk::ImageAspectFlags::COLOR)
                .level_count(1)
                .layer_count(1);
            gpu.device.cmd_pipeline_barrier(
                cmd,
                vk::PipelineStageFlags::TOP_OF_PIPE,
                vk::PipelineStageFlags::ALL_COMMANDS,
                vk::DependencyFlags::empty(),
                &[],
                &[],
                &[vk::ImageMemoryBarrier::default()
                    .image(adapted[0].dst_image)
                    .subresource_range(r1d)
                    .old_layout(U)
                    .new_layout(images087::GENERAL)
                    .src_queue_family_index(vk::QUEUE_FAMILY_IGNORED)
                    .dst_queue_family_index(vk::QUEUE_FAMILY_IGNORED)
                    .dst_access_mask(vk::AccessFlags::MEMORY_READ | vk::AccessFlags::MEMORY_WRITE)],
            );
            gpu.record_adapted_copy(cmd, &adapted[0], true);
            gpu.resident_barrier(cmd);
            gpu.record_adapted_copy(cmd, &adapted[0], false);
            gpu.resident_barrier(cmd);
            gpu.finish(cmd, &mut scope)?;

            // Depth-compare sampler creation succeeds on Vulkan.
            let cmp = gpu.compare_sampler(&mut scope)?;
            assert!(cmp != vk::Sampler::null());
        }
        assert_eq!(
            gpu.transfer087(&resources, [2, 0, 0], [0, 0, 16, 1], None)?,
            row1d
        );
        Ok(())
    }
}
