use crate::{
    cache::{Cache, Key},
    Result, Slot, Stage,
};
use ash::vk;
use metal2vulkan::{
    library::{FunctionStage, Library},
    pipeline as m, Budget,
};
use serde_json::Value;
use std::{
    ffi::{c_char, c_void, CStr, CString},
    sync::Arc,
};

extern "C" {
    fn mslc_default_options(options: *mut MslcOptions);
    fn mslc_translate(
        src: *const c_char,
        len: usize,
        options: *const c_void,
        spv: *mut *mut u8,
        size: *mut usize,
        reflection: *mut *mut u8,
        error: *mut *mut u8,
    ) -> i32;
    fn mslc_free(p: *mut c_void);
}
// Matches the pinned mslc/include/mslc/mslc.h (through maskGridSize).
#[repr(C)]
struct MslcOptions {
    stage: u32, local: [u32; 3], image_policy: u32,
    source: *const c_char, includes: *const *const c_char, include_count: usize,
    names: *const *const c_char, values: *const *const c_char, macro_count: usize,
    mask_grid_size: u32,
}
#[derive(Default)]
struct Out(*mut u8);
impl Drop for Out {
    fn drop(&mut self) {
        unsafe { mslc_free(self.0.cast()) }
    }
}
impl Out {
    fn text(&self) -> Result<&str> {
        if self.0.is_null() {
            return Err("missing compiler output".into());
        }
        Ok(unsafe { CStr::from_ptr(self.0.cast()) }.to_str()?)
    }
}

pub enum Lib {
    Msl {
        words: Arc<[u32]>,
        entries: Vec<Value>,
    },
    Air(Library),
}
impl Lib {
    pub fn source_cached(src: &[u8], cache: &Cache, key: &Key) -> Result<Self> {
        if let Some(data) = cache.load("msl-grid", key) {
            let mut c = crate::Cursor(&data);
            let decoded = (|| -> Result<_> {
                let len = c.u()? as usize;
                let entries = serde_json::from_slice(c.take(len)?)?;
                if c.0.len() % 4 != 0 {
                    return Err("unaligned SPIR-V".into());
                }
                Ok(Self::Msl {
                    words: words(c.0),
                    entries,
                })
            })();
            if let Ok(lib) = decoded {
                eprintln!("cache hit: msl SPIR-V");
                return Ok(lib);
            }
        }
        let lib = Self::source(src)?;
        if let Self::Msl { words, entries } = &lib {
            let reflection = serde_json::to_vec(entries)?;
            let mut bytes = (reflection.len() as u32).to_le_bytes().to_vec();
            bytes.extend(reflection);
            bytes.extend(words.iter().flat_map(|w| w.to_le_bytes()));
            cache.save("msl-grid", key, &bytes);
        }
        Ok(lib)
    }
    pub fn source(src: &[u8]) -> Result<Self> {
        let lowered = sksl::lower_sksl_msl(src);
        let src = lowered.as_deref().unwrap_or(src);
        let mut spv = Out::default();
        let mut reflection = Out::default();
        let mut diag = Out::default();
        let mut n = 0;
        let rc = unsafe {
            let mut opts = std::mem::MaybeUninit::uninit();
            mslc_default_options(opts.as_mut_ptr());
            let mut opts = opts.assume_init();
            opts.mask_grid_size = 1;
            mslc_translate(
                src.as_ptr().cast(),
                src.len(),
                (&opts as *const MslcOptions).cast(),
                &mut spv.0,
                &mut n,
                &mut reflection.0,
                &mut diag.0,
            )
        };
        if rc != 0 {
            return Err(format!("mslc: {}", diag.text().unwrap_or("compiler failed")).into());
        }
        let json: Value = serde_json::from_str(reflection.text()?)?;
        if json["reflection_version"] != 2 || n % 4 != 0 || (n != 0 && spv.0.is_null()) {
            return Err("invalid mslc output".into());
        }
        let bytes = if n > 0 {
            unsafe { std::slice::from_raw_parts(spv.0, n) }
        } else {
            &[]
        };
        Ok(Self::Msl {
            words: words(bytes),
            entries: json["entry_points"]
                .as_array()
                .ok_or("missing entry points")?
                .clone(),
        })
    }
    pub fn ty(&self, name: &str) -> Result<u32> {
        Ok(match self {
            Self::Air(lib) => match lib
                .functions()
                .find(|i| i.name == name)
                .ok_or("unknown AIR function")?
                .stage
            {
                FunctionStage::Vertex => 1,
                FunctionStage::Fragment => 2,
                FunctionStage::Kernel => 3,
                _ => return Err("unsupported AIR stage".into()),
            },
            Self::Msl { entries, .. } => match entries
                .iter()
                .find(|e| e["name"] == name)
                .and_then(|e| e["stage"].as_str())
            {
                Some("vertex") => 1,
                Some("fragment") => 2,
                Some("compute") => 3,
                _ => return Err("unknown MSL function".into()),
            },
        })
    }
}
fn words(bytes: &[u8]) -> Arc<[u32]> {
    bytes
        .chunks_exact(4)
        .map(|w| u32::from_le_bytes(w.try_into().unwrap()))
        .collect()
}
pub struct Module {
    pub words: Arc<[u32]>,
    pub name: CString,
    pub stage: Stage,
}
pub(crate) fn entry_interface<'a>(name: &[u8], operands: &'a [u32]) -> Option<&'a [u32]> {
    let end = operands.iter().position(|w| w.to_le_bytes().contains(&0))?;
    let encoded = operands[..=end]
        .iter()
        .flat_map(|w| w.to_le_bytes())
        .take_while(|&b| b != 0);
    encoded
        .eq(name.iter().copied())
        .then_some(&operands[end + 1..])
}
impl Module {
    // VertexInput reflection names each location but doesn't include the numeric
    // type mslc actually emitted (e.g. ushort2 is carried as a uint vector).
    pub(crate) fn vertex_types(&self) -> Result<Vec<(u32, metal2vulkan::vk::NumericType)>> {
        use metal2vulkan::vk::NumericType;
        use std::collections::HashMap;
        let mut types = HashMap::new();
        let mut locations = HashMap::new();
        let mut interface = &[][..];
        let mut result = Vec::new();
        let mut code = &self.words[5..]; // instruction lengths verified by check_msl_module
        while !code.is_empty() {
            let n = (code[0] >> 16) as usize;
            match (code[0] as u16, &code[1..n]) {
                (15, [0, _, rest @ ..]) => {
                    if let Some(vars) = entry_interface(self.name.to_bytes(), rest) {
                        interface = vars;
                    }
                }
                (71, [id, 30, loc]) => {
                    locations.insert(*id, *loc);
                }
                (21, [id, 32, signed]) => {
                    let ty = if *signed == 0 { NumericType::Uint } else { NumericType::Sint };
                    types.insert(*id, ty);
                }
                (22, [id, 32]) => {
                    types.insert(*id, NumericType::Float);
                }
                (23, [id, ty, _]) | (32, [id, 1, ty]) => {
                    if let Some(&class) = types.get(ty) {
                        types.insert(*id, class);
                    }
                }
                (59, [ty, id, 1, ..]) if interface.contains(id) => {
                    if let Some(&loc) = locations.get(id) {
                        result.push((loc, *types.get(ty).ok_or("unsupported vertex input type")?));
                    }
                }
                _ => (),
            }
            code = &code[n..];
        }
        Ok(result)
    }

    pub fn writes_point_size(&self) -> bool {
        // A direct store by this entry, rather than a decoration on another
        // entry's output or an unused member of gl_PerVertex.
        let mut entry = None;
        let mut selected = false;
        let mut point = None;
        let mut interface = &[][..];
        let mut code = self.words.get(5..).unwrap_or_default();
        while let Some(&head) = code.first() {
            let n = (head >> 16) as usize;
            if n == 0 || n > code.len() {
                return false;
            }
            match (head as u16, &code[1..n]) {
                (15, [0, id, rest @ ..]) => {
                    if let Some(vars) = entry_interface(self.name.to_bytes(), rest) {
                        entry = Some(*id);
                        interface = vars;
                    }
                }
                (71, [id, 11, 1]) if interface.contains(id) => point = Some(*id),
                (54, [_, id, ..]) => selected = entry == Some(*id),
                (56, []) => selected = false,
                (62, [ptr, ..]) if selected && point == Some(*ptr) => return true,
                _ => (),
            }
            code = &code[n..];
        }
        false
    }
}
pub struct Binding {
    pub arrayed: bool,
    // AIR exposes a proven byte window for statically-addressed storage bindings.
    pub min_bytes: u64,
    pub set: u32,
    pub binding: u32,
    pub slots: Vec<Slot>,
    pub ty: vk::DescriptorType,
}
pub struct Program {
    pub vertex_locations: u32,
    pub vertex_input: crate::gpu::pipeline::VertexInput,
    pub modules: Vec<Module>,
    pub bindings: Vec<Binding>,
    pub push: Vec<vk::PushConstantRange>,
}
impl Program {
    pub fn compile(
        gpu: &crate::Gpu,
        vs: &Lib,
        vname: &str,
        fs: &Lib,
        fname: &str,
        colors: &crate::wire087::Colors,
        targets: crate::wire087::Targets,
        key: &Key,
    ) -> Result<Self> {
        if vs.ty(vname)? != 1 || fs.ty(fname)? != 2 {
            return Err("incorrect render shader stage".into());
        }
        match (vs, fs) {
            (Lib::Air(v), Lib::Air(f)) => Self::air(gpu, v, vname, f, fname, colors, targets, key),
            (Lib::Msl { .. }, Lib::Msl { .. }) => {
                Self::msl(
                    &gpu.scalar,
                    [(vs, vname, Stage::Vertex), (fs, fname, Stage::Fragment)],
                )
            }
            _ => Err("mixed compiler stage interfaces unsupported".into()),
        }
    }
    fn msl(
        features: &crate::gpu::ScalarFeatures,
        stages: [(&Lib, &str, Stage); 2],
    ) -> Result<Self> {
        let mut modules = vec![];
        let mut vertex_locations = 0u32;
        let mut bindings = vec![];
        let mut varyings = std::collections::HashMap::new();
        for (lib, name, stage) in stages {
            let Lib::Msl { entries, words } = lib else {
                unreachable!()
            };
            check_msl_module(words, features)?;
            let arrays = array_bindings(words, name, stage);
            let entry = entries
                .iter()
                .find(|e| e["name"] == name)
                .ok_or("unknown MSL entry")?;
            if !entry["embedded_samplers"]
                .as_array()
                .is_some_and(Vec::is_empty)
            {
                return Err("embedded samplers unsupported".into());
            }
            let set = stage as u32 - 1;
            let mut slots = Vec::new();
            for b in entry["bindings"].as_array().ok_or("missing MSL bindings")? {
                if b["kind"] == "VertexInput" && stage == Stage::Vertex {
                    let location = b["location"].as_u64().filter(|&n| n < 31)
                        .ok_or("invalid vertex location")?;
                    vertex_locations |= 1 << location;
                    continue;
                }
                if matches!(b["kind"].as_str(), Some("StageInput" | "StageOutput")) {
                    let location = b["location"].as_u64().ok_or("missing varying location")?;
                    let varying = (b["name"].as_str(), b["type"].as_str());
                    match stage {
                        Stage::Vertex => {
                            varyings.insert(location, varying);
                        }
                        Stage::Fragment if varyings.get(&location) != Some(&varying) => {
                            return Err("incompatible stage varying".into())
                        }
                        _ => (),
                    }
                    continue;
                }
                if b["descriptor"]["set"] != set {
                    return Err("invalid MSL descriptor set".into());
                }
                let binding = b["descriptor"]["binding"]
                    .as_u64()
                    .and_then(|v| u32::try_from(v).ok())
                    .ok_or("missing MSL binding")?;
                let index = b["metal_index"]
                    .as_u64()
                    .ok_or("invalid Metal resource index")?;
                let ty = match b["kind"].as_str() {
                    Some("Buffer") if index < 31 && binding == 0 && b["member"] == slots.len() => {
                        slots.push(Slot(stage, index as u32));
                        continue;
                    }
                    Some("Texture")
                        if index < 128
                            && matches!(b["texture_access"].as_str(), Some("Sample" | "Read")) =>
                    {
                        vk::DescriptorType::SAMPLED_IMAGE
                    }
                    Some("Sampler") if index < 16 => vk::DescriptorType::SAMPLER,
                    _ => return Err(format!("unsupported MSL binding: {b}").into()),
                };
                bindings.push(Binding {
                    arrayed: arrays.contains(&(set, binding)),
                    min_bytes: 0,
                    set,
                    binding,
                    slots: vec![Slot(stage, index as u32)],
                    ty,
                });
            }
            if !slots.is_empty() {
                bindings.push(Binding {
                    arrayed: false,
                    min_bytes: 0,
                    set,
                    binding: 0,
                    slots,
                    ty: vk::DescriptorType::UNIFORM_BUFFER,
                })
            }
            modules.push(Module {
                words: words.clone(),
                name: CString::new(name)?,
                stage,
            });
        }
        Ok(Self {
            vertex_input: Default::default(),
            vertex_locations,
            modules,
            bindings,
            push: vec![],
        })
    }
    fn air(
        gpu: &crate::Gpu,
        v: &Library,
        vname: &str,
        f: &Library,
        fname: &str,
        colors: &crate::wire087::Colors,
        targets: crate::wire087::Targets,
        key: &Key,
    ) -> Result<Self> {
        use metal2vulkan::cache::PipelineArtifact;
        let device = &gpu.compiler;
        let stage = |lib: &Library, name: &str| -> Result<_> {
            Ok(m::StageSource::Function(m::FunctionDescriptor::new(
                lib.function(name)?,
            )))
        };
        let mut desc = m::RenderPipelineDescriptor::new(stage(v, vname)?);
        desc.fragment = Some(stage(f, fname)?);
        desc.color_attachments = *colors;
        let [_, depth, stencil, samples] = targets;
        desc.raster_sample_count = samples;
        desc.depth_format = (depth != 0).then(|| depth.try_into()).transpose()?;
        desc.stencil_format = (stencil != 0).then(|| stencil.try_into()).transpose()?;
        let cached = gpu
            .cache
            .load("air", key)
            .and_then(|data| m::RenderPipeline::from_bytes(&data, device).ok());
        let p = if let Some(p) = cached {
            eprintln!("cache hit: AIR SPIR-V");
            p
        } else {
            let p = device.compile_render_pipeline(&desc, &Budget::standard())?;
            gpu.cache.save("air", key, &p.to_bytes());
            p
        };
        device
            .profile()
            .check(&p.requirements)
            .map_err(|e| format!("AIR device requirements: {e:?}"))?;
        if p.interface.needs_handle_translation
            || p.interface.needs_pointer_translation
            || p.interface.writes_memory
            || !p.vertex_input.attributes.is_empty()
        {
            return Err("unsupported AIR resource interface".into());
        }
        let mut bindings = vec![];
        for slot in p.interface.slots.values() {
            if let m::SlotInterface::Texture(tex) = slot {
                if !matches!(
                    tex.texture_type,
                    metal2vulkan::metal::TextureType::Type2D
                        | metal2vulkan::metal::TextureType::Type2DArray
                ) || tex.sampled_type != m::SampledType::Float
                    || tex.storage
                    || tex.depth_compare
                {
                    return Err("expected read-only float 2D texture".into());
                }
            }
        }
        for set in &p.layout.sets {
            for b in &set.bindings {
                let ty: vk::DescriptorType = b.ty.into();
                let (s, extra) = match (b.source, ty) {
                    (m::BindingSource::Buffer(s), vk::DescriptorType::STORAGE_BUFFER)
                        if s.index < 31 =>
                    {
                        (s, None)
                    }
                    (
                        m::BindingSource::Texture(s)
                        | m::BindingSource::SeparateTexture { texture: s, .. },
                        vk::DescriptorType::SAMPLED_IMAGE,
                    ) if s.index < 128 => (s, None),
                    (m::BindingSource::Sampler(s), vk::DescriptorType::SAMPLER) if s.index < 16 => {
                        (s, None)
                    }
                    (
                        m::BindingSource::SeparateSampler { stage, sampler },
                        vk::DescriptorType::SAMPLER,
                    ) if sampler.heap_index() == 0 => {
                        let m::SamplerRef::Slot(index) = sampler.sampler else {
                            return Err("immutable AIR sampler unsupported".into());
                        };
                        if index >= 16 {
                            return Err("invalid sampler index".into());
                        }
                        (
                            m::SlotRef {
                                stage,
                                class: m::SlotClass::Sampler,
                                index,
                            },
                            None,
                        )
                    }
                    (
                        m::BindingSource::CombinedTextureSampler { texture, sampler },
                        vk::DescriptorType::COMBINED_IMAGE_SAMPLER,
                    ) if texture.index < 128 && sampler.heap_index() == 0 => {
                        let m::SamplerRef::Slot(i) = sampler.sampler else {
                            return Err("immutable AIR sampler unsupported".into());
                        };
                        if i >= 16 {
                            return Err("invalid sampler index".into());
                        }
                        (texture, Some(i))
                    }
                    _ => return Err("unsupported AIR resource".into()),
                };
                if set.flags.as_raw() != 0
                    || b.flags.as_raw() != 0
                    || b.count != 1
                    || b.immutable_sampler.is_some()
                    || !b.immutable_samplers.is_empty()
                {
                    return Err("unsupported AIR descriptor layout".into());
                }
                let st = match s.stage {
                    m::Stage::Vertex => Stage::Vertex,
                    m::Stage::Fragment => Stage::Fragment,
                    _ => return Err("invalid AIR stage".into()),
                };
                let mut slots = vec![Slot(st, s.index)];
                if let Some(index) = extra {
                    slots.push(Slot(st, index));
                }
                bindings.push(Binding {
                    min_bytes:match p.interface.slots.get(&s){
                        Some(m::SlotInterface::Buffer(buf))=>match buf.window {
                            m::Window::Bounded{start,len}=>u64::try_from(start).ok().and_then(|offset|offset.checked_add(len)).ok_or("AIR buffer window outside inline binding")?,
                            _=>0,
                        },_=>0,
                    },
                    arrayed: matches!(p.interface.slots.get(&s),Some(m::SlotInterface::Texture(tex)) if tex.texture_type==metal2vulkan::metal::TextureType::Type2DArray),
                    set: set.set,
                    binding: b.binding,
                    slots,
                    ty,
                });
            }
        }
        for pl in &p.interface.push {
            if pl.argument_table_size != 0
                || pl.fields.iter().any(|b| {
                    !matches!(b.field, m::PushField::SlotBindOffset(_))
                        || !matches!(b.loc, m::PushLoc::Push { .. })
                })
            {
                return Err("unsupported AIR push data".into());
            }
        }
        let push = p
            .layout
            .push_constants
            .iter()
            .map(|r| vk::PushConstantRange {
                stage_flags: r.stages.into(),
                offset: r.offset,
                size: r.size,
            })
            .collect();
        let mut modules = vec![];
        for s in &p.stages {
            let stage = match vk::ShaderStageFlags::from(s.stage) {
                vk::ShaderStageFlags::VERTEX => Stage::Vertex,
                vk::ShaderStageFlags::FRAGMENT => Stage::Fragment,
                _ => return Err("unsupported AIR stage".into()),
            };
            if s.constant_blob.is_some()
                || s.required_subgroup_size.is_some()
                || s.stage_flags.as_raw() != 0
            {
                return Err("unsupported AIR specialization".into());
            }
            use metal2vulkan::metal::sampler::SamplerWord;
            let mut values = vec![];
            for c in &s.specialization.constants {
                // IWM2 only accepts normalized, single-level, isotropic samplers. Filters and
                // address modes remain dynamic VkSampler state; never bake those as zero.
                let value = match c.key {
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
                    m::SpecKey::NearestPixelSampler(_)
                    | m::SpecKey::SamplerAnisotropy(_)
                    | m::SpecKey::SamplerMinLevel(_)
                    | m::SpecKey::SparseTexture(_)
                    | m::SpecKey::OutOfBoundsAlpha(_) => 0,
                    m::SpecKey::SampleCount => u64::from(samples),
                    m::SpecKey::AmplificationCount => 1,
                    _ => return Err(format!("unsupported AIR specialization: {:?}", c.key).into()),
                };
                values.push((c.id, value));
            }
            modules.push(Module {
                words: m::specialize(&s.spirv, &values)?.into(),
                name: CString::new(s.entry_point.as_str())?,
                stage,
            });
        }
        Ok(Self {
            vertex_input: Default::default(),
            vertex_locations: 0,
            modules,
            bindings,
            push,
        })
    }
}

// mslc's JSON includes the Metal slot and descriptor number but not the image
// dimension. Follow the selected entry's UniformConstant variables to OpTypeImage.
fn array_bindings(
    words: &[u32],
    name: &str,
    stage: Stage,
) -> std::collections::HashSet<(u32, u32)> {
    use std::collections::{HashMap, HashSet};
    let mut interface = HashSet::new();
    let mut array_types = HashSet::new();
    let mut arrays = Vec::new();
    let mut sets = HashMap::new();
    let mut bindings = HashMap::new();
    let model = if stage == Stage::Vertex { 0 } else { 4 };
    let mut code = &words[5..];
    // check_msl_module already checked every instruction length.
    while !code.is_empty() {
        let n = (code[0] >> 16) as usize;
        match (code[0] as u16, &code[1..n]) {
            (15, [exec, _, rest @ ..]) if *exec == model => {
                if let Some(vars) = entry_interface(name.as_bytes(), rest) {
                    interface.extend(vars.iter().copied());
                }
            }
            (25, [id, _, 1, _, 1, ..]) => {
                array_types.insert(*id);
            }
            (32, [id, 0, ty]) if array_types.contains(ty) => {
                array_types.insert(*id);
            }
            (59, [ty, id, 0, ..]) if array_types.contains(ty) && interface.contains(id) => {
                arrays.push(*id)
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
    arrays
        .into_iter()
        .filter_map(|id| Some((*sets.get(&id)?, *bindings.get(&id)?)))
        .collect()
}

// mslc emits one module per translation unit. Only admit capabilities enabled
// on our logical device and shaders that don't write back to bound buffers:
// v1 snapshots them, so acknowledging such writes would silently lose data.
fn check_msl_module(words: &[u32], features: &crate::gpu::ScalarFeatures) -> Result<()> {
    check_module(words, features, false)
}
pub(crate) fn check_module(words: &[u32], features: &crate::gpu::ScalarFeatures, compute: bool) -> Result<()> {
    use std::collections::HashSet;
    let mut local_types = HashSet::new();
    let mut float_types = HashSet::new();
    let mut local_pointers = HashSet::new();
    let mut code = words.get(5..).ok_or("missing SPIR-V header")?;
    while !code.is_empty() {
        let n = (code[0] >> 16) as usize;
        if n == 0 || n > code.len() {
            return Err("invalid SPIR-V instruction".into());
        }
        let operands = &code[1..n];
        match (code[0] as u16, operands) {
            (22, [id, 32]) => {
                float_types.insert(*id);
            }
            // Only float sampled 2D/2D-array images, without comparison or multisampling.
            (25, [_, ty, 1, 0 | 2, arrayed @ (0 | 1), 0, 1, 0]) if float_types.contains(ty) && (!compute || *arrayed==0) => (),
            (25, [_, ty, 1, 0, 0, 0, 2, 0]) if compute && float_types.contains(ty) => (),
            (25, _) => return Err("unsupported MSL image type".into()),
            (17, [1 | 5347 | 4466]) => (), // Shader, PhysicalStorageBufferAddresses, SignedZeroInfNanPreserve
            (17, [9]) if features.float16 => (),
            (17, [55]) if compute && features.storage_read => (),
            (17, [56]) if compute && features.storage_write => (),
            (17, [22]) if features.int16 => (),
            (17, [39]) if features.int8 => (),
            (17, [4433]) if features.storage16 => (),
            (17, [4434]) if features.uniform16 => (),
            (17, [4436]) if features.io16 => (),
            (17, [4448]) if features.storage8 => (),
            (17, [4449]) if features.uniform8 => (),
            (17, [other]) => return Err(format!("unsupported SPIR-V capability {other}").into()),
            (16, [_, 4461, width]) if *width != 32 && !(*width == 16 && features.preserve16) => {
                return Err("unsupported float control width".into())
            }
            (32, [id, 3 | 6 | 7, _]) => {
                local_types.insert(*id);
            } // Output, Private, Function storage classes
            (55 | 59 | 65 | 66 | 67 | 83 | 169 | 245, [ty, id, ..]) if local_types.contains(ty) => {
                local_pointers.insert(*id);
            }
            (62, [dst, ..]) if !compute && !local_pointers.contains(dst) => {
                return Err("external shader stores require writable buffer transport".into())
            }
            (63 | 64 | 227..=242 | 318 | 319, _) if !compute => {
                return Err("shader memory copies and atomics unsupported".into())
            }
            _ => (),
        }
        code = &code[n..];
    }
    Ok(())
}

/// Token- and brace-aware pre-lowering for Skia/Skiko `SkSL::MetalCodeGenerator` output.
/// Lowers value-struct pointer fields (`struct Globals { constant T* ...; }`) and
/// combined `struct sampler2D { texture2d<...> tex; sampler smp; }` wrappers that
/// `mslc` rejects, while leaving non-SkSL shaders byte-for-byte untouched.
mod sksl {
    use std::collections::HashMap;

    #[derive(Clone, Copy, PartialEq, Eq, Debug)]
    enum Kind {
        Ident,
        Arrow,
        Punct(char),
        Other,
    }

    #[derive(Clone, Copy, Debug)]
    struct Tok {
        kind: Kind,
        start: usize,
        end: usize,
    }
    impl Tok {
        fn text<'a>(&self, src: &'a str) -> &'a str {
            &src[self.start..self.end]
        }
        fn is_ident(&self, src: &str, name: &str) -> bool {
            self.kind == Kind::Ident && self.text(src) == name
        }
        fn is_punct(&self, ch: char) -> bool {
            self.kind == Kind::Punct(ch)
        }
    }

    fn tokenize(src: &str) -> Vec<Tok> {
        let b = src.as_bytes();
        let n = b.len();
        let mut out = Vec::new();
        let mut i = 0;
        let mut line_start = true;
        while i < n {
            let c = b[i];
            if c.is_ascii_whitespace() {
                if c == b'\n' {
                    line_start = true;
                }
                i += 1;
                continue;
            }
            if c == b'/' && i + 1 < n && b[i + 1] == b'/' {
                i += 2;
                while i < n && b[i] != b'\n' {
                    i += 1;
                }
                continue;
            }
            if c == b'/' && i + 1 < n && b[i + 1] == b'*' {
                i += 2;
                while i + 1 < n && !(b[i] == b'*' && b[i + 1] == b'/') {
                    if b[i] == b'\n' {
                        line_start = true;
                    }
                    i += 1;
                }
                i = (i + 2).min(n);
                continue;
            }
            if line_start && c == b'#' {
                let start = i;
                while i < n && b[i] != b'\n' {
                    if b[i] == b'\\' && i + 1 < n {
                        i += 2;
                    } else {
                        i += 1;
                    }
                }
                out.push(Tok {
                    kind: Kind::Other,
                    start,
                    end: i,
                });
                line_start = true;
                continue;
            }
            line_start = false;
            if c == b'"' || c == b'\'' {
                let start = i;
                let q = c;
                i += 1;
                while i < n && b[i] != q {
                    if b[i] == b'\\' && i + 1 < n {
                        i += 2;
                    } else {
                        i += 1;
                    }
                }
                if i < n {
                    i += 1;
                }
                out.push(Tok {
                    kind: Kind::Other,
                    start,
                    end: i,
                });
                continue;
            }
            if c.is_ascii_alphabetic() || c == b'_' {
                let start = i;
                i += 1;
                while i < n && (b[i].is_ascii_alphanumeric() || b[i] == b'_') {
                    i += 1;
                }
                out.push(Tok {
                    kind: Kind::Ident,
                    start,
                    end: i,
                });
                continue;
            }
            if c == b'-' && i + 1 < n && b[i + 1] == b'>' {
                out.push(Tok {
                    kind: Kind::Arrow,
                    start: i,
                    end: i + 2,
                });
                i += 2;
                continue;
            }
            if matches!(
                c,
                b'{' | b'}' | b'(' | b')' | b'[' | b']' | b';' | b',' | b'.' | b'*' | b'&' | b'=' | b'<' | b'>'
            ) {
                out.push(Tok {
                    kind: Kind::Punct(c as char),
                    start: i,
                    end: i + 1,
                });
                i += 1;
                continue;
            }
            let start = i;
            i += 1;
            while i < n
                && !b[i].is_ascii_whitespace()
                && !matches!(
                    b[i],
                    b'{' | b'}' | b'(' | b')' | b'[' | b']' | b';' | b',' | b'.' | b'*' | b'&' | b'=' | b'<' | b'>' | b'/' | b'"' | b'\''
                )
                && !(b[i] == b'-' && i + 1 < n && b[i + 1] == b'>')
            {
                i += 1;
            }
            out.push(Tok {
                kind: Kind::Other,
                start,
                end: i,
            });
        }
        out
    }

    fn find_matching(toks: &[Tok], open_idx: usize, open: char, close: char) -> Option<usize> {
        if !toks.get(open_idx)?.is_punct(open) {
            return None;
        }
        let mut depth = 0usize;
        for (idx, t) in toks.iter().enumerate().skip(open_idx) {
            if t.is_punct(open) {
                depth += 1;
            } else if t.is_punct(close) {
                depth -= 1;
                if depth == 0 {
                    return Some(idx);
                }
            }
        }
        None
    }

    fn split_top_level(toks: &[Tok], start: usize, end: usize, sep: char) -> Vec<(usize, usize)> {
        let mut parts = Vec::new();
        let mut cur = start;
        let (mut paren, mut brace, mut bracket, mut angle) = (0usize, 0usize, 0usize, 0usize);
        for i in start..end {
            match toks[i].kind {
                Kind::Punct('(') => paren += 1,
                Kind::Punct(')') => paren = paren.saturating_sub(1),
                Kind::Punct('{') => brace += 1,
                Kind::Punct('}') => brace = brace.saturating_sub(1),
                Kind::Punct('[') => bracket += 1,
                Kind::Punct(']') => bracket = bracket.saturating_sub(1),
                Kind::Punct('<') if paren == 0 && brace == 0 && bracket == 0 => angle += 1,
                Kind::Punct('>') if paren == 0 && brace == 0 && bracket == 0 => {
                    angle = angle.saturating_sub(1)
                }
                Kind::Punct(c)
                    if c == sep && paren == 0 && brace == 0 && bracket == 0 && angle == 0 =>
                {
                    if cur < i {
                        parts.push((cur, i));
                    }
                    cur = i + 1;
                }
                _ => (),
            }
        }
        if cur < end {
            parts.push((cur, end));
        }
        parts
    }

    #[derive(Clone, Debug)]
    struct SamplerStruct {
        name: String,
        tex_type: String,
        tex_member: String,
        smp_member: String,
        tex_first: bool,
        span: (usize, usize),
    }

    #[derive(Clone, Debug)]
    enum GlobalsField {
        BufferPtr {
            addr_space: String,
            pointee_type: String,
            name: String,
        },
        Sampler {
            struct_name: String,
            name: String,
        },
        Value {
            raw: String,
        },
    }

    #[derive(Clone, Debug)]
    enum LoweredParamKind {
        GlobalsRef { var_name: String },
        SamplerVal { struct_name: String, var_name: String },
    }

    #[derive(Clone, Debug)]
    struct HelperInfo {
        /// Map from parameter index -> lowered param kind
        lowered_params: HashMap<usize, LoweredParamKind>,
    }

    #[derive(Clone, Debug)]
    struct ScopeBindings {
        globals_var: Option<String>,
        /// field name -> (target_expr, is_pointer)
        buffers: HashMap<String, (String, bool)>,
        /// field name -> (tex_expr, smp_expr, struct_name)
        samplers: HashMap<String, (String, String, String)>,
        /// direct sampler2D parameter name -> (tex_expr, smp_expr, struct_name)
        direct_samplers: HashMap<String, (String, String, String)>,
    }

    fn is_texture_type_ident(s: &str) -> bool {
        matches!(
            s,
            "texture2d" | "texture2d_array" | "texture3d" | "texturecube" | "texture1d"
        )
    }

    fn parse_sampler_struct(src: &str, toks: &[Tok], struct_kw: usize) -> Option<(SamplerStruct, usize)> {
        let name_tok = toks.get(struct_kw + 1)?;
        if name_tok.kind != Kind::Ident {
            return None;
        }
        let open = struct_kw + 2;
        if !toks.get(open)?.is_punct('{') {
            return None;
        }
        let close = find_matching(toks, open, '{', '}')?;
        let semi = close + 1;
        if !toks.get(semi)?.is_punct(';') {
            return None;
        }
        let fields = split_top_level(toks, open + 1, close, ';');
        if fields.len() != 2 {
            return None;
        }
        let mut tex_info: Option<(String, String, usize)> = None;
        let mut smp_info: Option<(String, usize)> = None;
        for (idx, (fs, fe)) in fields.into_iter().enumerate() {
            if fe - fs < 2 || toks[fe - 1].kind != Kind::Ident {
                return None;
            }
            let member = toks[fe - 1].text(src).to_string();
            let ty_first = toks[fs].text(src);
            if is_texture_type_ident(ty_first) {
                let ty_str = src[toks[fs].start..toks[fe - 2].end].trim().to_string();
                tex_info = Some((ty_str, member, idx));
            } else if ty_first == "sampler" && fe - fs == 2 {
                smp_info = Some((member, idx));
            } else {
                return None;
            }
        }
        let (tex_type, tex_member, tex_idx) = tex_info?;
        let (smp_member, _) = smp_info?;
        Some((
            SamplerStruct {
                name: name_tok.text(src).to_string(),
                tex_type,
                tex_member,
                smp_member,
                tex_first: tex_idx == 0,
                span: (toks[struct_kw].start, toks[semi].end),
            },
            semi + 1,
        ))
    }

    fn parse_globals_struct(
        src: &str,
        toks: &[Tok],
        struct_kw: usize,
        sampler_structs: &HashMap<String, SamplerStruct>,
    ) -> Option<(Vec<GlobalsField>, (usize, usize), usize)> {
        if !toks.get(struct_kw + 1)?.is_ident(src, "Globals") {
            return None;
        }
        let open = struct_kw + 2;
        let close = find_matching(toks, open, '{', '}')?;
        let semi = close + 1;
        if !toks.get(semi)?.is_punct(';') {
            return None;
        }
        let mut fields = Vec::new();
        for (fs, fe) in split_top_level(toks, open + 1, close, ';') {
            if fe <= fs {
                continue;
            }
            let first = toks[fs].text(src);
            if matches!(first, "constant" | "device" | "threadgroup") {
                if let Some(star) = (fs + 1..fe).rev().find(|&k| toks[k].is_punct('*')) {
                    if star + 1 < fe && toks[fe - 1].kind == Kind::Ident {
                        let pointee = src[toks[fs + 1].start..toks[star].start].trim().to_string();
                        fields.push(GlobalsField::BufferPtr {
                            addr_space: first.to_string(),
                            pointee_type: pointee,
                            name: toks[fe - 1].text(src).to_string(),
                        });
                        continue;
                    }
                }
            }
            if sampler_structs.contains_key(first) && fe - fs == 2 && toks[fs + 1].kind == Kind::Ident {
                fields.push(GlobalsField::Sampler {
                    struct_name: first.to_string(),
                    name: toks[fs + 1].text(src).to_string(),
                });
                continue;
            }
            fields.push(GlobalsField::Value {
                raw: src[toks[fs].start..toks[fe - 1].end].trim().to_string(),
            });
        }
        Some((fields, (toks[struct_kw].start, toks[semi].end), semi + 1))
    }

    fn parse_sample_helper(
        src: &str,
        toks: &[Tok],
        start: usize,
        sampler_structs: &HashMap<String, SamplerStruct>,
    ) -> Option<((usize, usize), Option<String>, usize)> {
        // Look ahead at depth 0 for `<ret...> (sample|sampleLod|sampleGrad) ( <SamplerStruct> ... ) { ... }`
        let mut p = start;
        let mut lparen = None;
        while p < toks.len() {
            if toks[p].is_punct(';') || toks[p].is_punct('{') || toks[p].is_punct('}') {
                return None;
            }
            if toks[p].is_punct('(') {
                lparen = Some(p);
                break;
            }
            p += 1;
        }
        let lparen = lparen?;
        if lparen == start {
            return None;
        }
        let fn_name = toks[lparen - 1].text(src);
        if !matches!(fn_name, "sample" | "sampleLod" | "sampleGrad") {
            return None;
        }
        let rparen = find_matching(toks, lparen, '(', ')')?;
        let params = split_top_level(toks, lparen + 1, rparen, ',');
        if params.is_empty() {
            return None;
        }
        let (p0s, p0e) = params[0];
        if p0e <= p0s || !sampler_structs.contains_key(toks[p0s].text(src)) {
            return None;
        }
        let lbrace = rparen + 1;
        let rbrace = find_matching(toks, lbrace, '{', '}')?;
        let mut default_bias = None;
        if fn_name == "sample" && params.len() >= 3 {
            let (p2s, p2e) = params[2];
            if let Some(eq) = (p2s..p2e).find(|&k| toks[k].is_punct('=')) {
                if eq + 1 < p2e {
                    default_bias = Some(src[toks[eq + 1].start..toks[p2e - 1].end].trim().to_string());
                }
            }
        }
        Some(((toks[start].start, toks[rbrace].end), default_bias, rbrace + 1))
    }

    struct TopFunc {
        name: String,
        is_entry: bool,
        lparen: usize,
        rparen: usize,
        lbrace: usize,
        rbrace: usize,
    }

    fn parse_top_func(src: &str, toks: &[Tok], start: usize) -> Option<(TopFunc, usize)> {
        let mut p = start;
        let mut lparen = None;
        while p < toks.len() {
            if toks[p].is_punct(';') || toks[p].is_punct('{') || toks[p].is_punct('}') {
                return None;
            }
            if toks[p].is_punct('(') {
                lparen = Some(p);
                break;
            }
            p += 1;
        }
        let lparen = lparen?;
        if lparen == start || toks[lparen - 1].kind != Kind::Ident {
            return None;
        }
        let rparen = find_matching(toks, lparen, '(', ')')?;
        let lbrace = rparen + 1;
        if !toks.get(lbrace).is_some_and(|t| t.is_punct('{')) {
            return None;
        }
        let rbrace = find_matching(toks, lbrace, '{', '}')?;
        let is_entry = (start..lparen - 1).any(|k| {
            matches!(toks[k].text(src), "vertex" | "fragment" | "kernel")
        });
        Some((
            TopFunc {
                name: toks[lparen - 1].text(src).to_string(),
                is_entry,
                lparen,
                rparen,
                lbrace,
                rbrace,
            },
            rbrace + 1,
        ))
    }

    fn find_param_is_pointer(src: &str, toks: &[Tok], lparen: usize, rparen: usize, name: &str) -> bool {
        for (ps, pe) in split_top_level(toks, lparen + 1, rparen, ',') {
            // Look for `name` as an ident before any `[[...]]` attribute.
            let mut end = pe;
            for k in ps..pe {
                if toks[k].is_punct('[') {
                    end = k;
                    break;
                }
            }
            if end > ps && toks[end - 1].is_ident(src, name) {
                return (ps..end - 1).any(|k| toks[k].is_punct('*'));
            }
        }
        false
    }

    fn parse_helper_params(
        src: &str,
        toks: &[Tok],
        func: &TopFunc,
        has_globals: bool,
        sampler_structs: &HashMap<String, SamplerStruct>,
    ) -> HashMap<usize, (LoweredParamKind, (usize, usize))> {
        let mut out = HashMap::new();
        for (idx, (ps, pe)) in split_top_level(toks, func.lparen + 1, func.rparen, ',')
            .into_iter()
            .enumerate()
        {
            if pe <= ps {
                continue;
            }
            let span = (toks[ps].start, toks[pe - 1].end);
            // Strip trailing attributes if any
            let mut end = pe;
            for k in ps..pe {
                if toks[k].is_punct('[') {
                    end = k;
                    break;
                }
            }
            if end <= ps || toks[end - 1].kind != Kind::Ident {
                continue;
            }
            let var_name = toks[end - 1].text(src).to_string();
            let ty_toks = &toks[ps..end - 1];
            if has_globals
                && ty_toks.iter().any(|t| t.is_ident(src, "Globals"))
                && ty_toks.iter().any(|t| t.is_punct('&'))
            {
                out.insert(idx, (LoweredParamKind::GlobalsRef { var_name }, span));
            } else if ty_toks.len() == 1 && sampler_structs.contains_key(ty_toks[0].text(src)) {
                out.insert(
                    idx,
                    (
                        LoweredParamKind::SamplerVal {
                            struct_name: ty_toks[0].text(src).to_string(),
                            var_name,
                        },
                        span,
                    ),
                );
            }
        }
        out
    }

    fn format_globals_expanded_params(
        fields: &[GlobalsField],
        sampler_structs: &HashMap<String, SamplerStruct>,
        keep_value_param: Option<&str>,
    ) -> String {
        let mut parts = Vec::new();
        if let Some(gvar) = keep_value_param {
            parts.push(format!("thread Globals& {gvar}"));
        }
        for f in fields {
            match f {
                GlobalsField::BufferPtr {
                    addr_space,
                    pointee_type,
                    name,
                } => {
                    parts.push(format!("{addr_space} {pointee_type}& _iw_g_{name}"));
                }
                GlobalsField::Sampler { struct_name, name } => {
                    let s = &sampler_structs[struct_name];
                    parts.push(format!("{} _iw_g_{name}_tex", s.tex_type));
                    parts.push(format!("sampler _iw_g_{name}_smp"));
                }
                GlobalsField::Value { .. } => (),
            }
        }
        parts.join(", ")
    }

    fn resolve_sampler_arg(
        src: &str,
        toks: &[Tok],
        s: usize,
        e: usize,
        scope: &ScopeBindings,
    ) -> Option<(String, String, String)> {
        // Case 1: `<globals_var> . <field>`
        if e - s == 3 && toks[s + 1].is_punct('.') && toks[s + 2].kind == Kind::Ident {
            if let Some(gvar) = &scope.globals_var {
                if toks[s].is_ident(src, gvar) {
                    return scope.samplers.get(toks[s + 2].text(src)).cloned();
                }
            }
        }
        // Case 2: direct `<s_param>`
        if e - s == 1 && toks[s].kind == Kind::Ident {
            return scope.direct_samplers.get(toks[s].text(src)).cloned();
        }
        None
    }

    fn rewrite_range(
        src: &str,
        toks: &[Tok],
        tok_start: usize,
        tok_end: usize,
        byte_start: usize,
        byte_end: usize,
        scope: &ScopeBindings,
        globals_fields: &[GlobalsField],
        sampler_structs: &HashMap<String, SamplerStruct>,
        helpers: &HashMap<String, HelperInfo>,
        default_bias: &str,
        keep_value_globals: bool,
        needs_uv_helper: &mut bool,
        skip_spans: &[(usize, usize)],
    ) -> String {
        let mut out = String::with_capacity(byte_end - byte_start);
        let mut cursor = byte_start;
        let mut i = tok_start;
        while i < tok_end {
            // Check if this token starts a skipped span (e.g. `Globals _globals{...};` or `(void)_globals;`)
            if let Some(&(_, se)) = skip_spans.iter().find(|&&(ss, _)| toks[i].start == ss) {
                if cursor < toks[i].start {
                    out.push_str(&src[cursor..toks[i].start]);
                }
                cursor = se;
                while i < tok_end && toks[i].start < se {
                    i += 1;
                }
                continue;
            }

            let prev_is_member = i > tok_start
                && (toks[i - 1].is_punct('.') || toks[i - 1].kind == Kind::Arrow);

            // 1. Free-function calls: `sample(...)`, `sampleLod(...)`, `sampleGrad(...)`
            if !prev_is_member
                && toks[i].kind == Kind::Ident
                && matches!(toks[i].text(src), "sample" | "sampleLod" | "sampleGrad")
                && i + 1 < tok_end
                && toks[i + 1].is_punct('(')
            {
                if let Some(rparen) = find_matching(toks, i + 1, '(', ')') {
                    if rparen < tok_end {
                        let args = split_top_level(toks, i + 2, rparen, ',');
                        if let Some(&(a0s, a0e)) = args.first() {
                            if let Some((tex, smp, _)) =
                                resolve_sampler_arg(src, toks, a0s, a0e, scope)
                            {
                                let fn_name = toks[i].text(src);
                                let rewrite_arg = |idx: usize, uv: &mut bool| -> String {
                                    let (as_, ae) = args[idx];
                                    rewrite_range(
                                        src,
                                        toks,
                                        as_,
                                        ae,
                                        toks[as_].start,
                                        toks[ae - 1].end,
                                        scope,
                                        globals_fields,
                                        sampler_structs,
                                        helpers,
                                        default_bias,
                                        keep_value_globals,
                                        uv,
                                        skip_spans,
                                    )
                                };
                                let replacement = match (fn_name, args.len()) {
                                    ("sample", 2) => {
                                        let p = rewrite_arg(1, needs_uv_helper);
                                        *needs_uv_helper = true;
                                        Some(format!(
                                            "{tex}.sample({smp}, _iw_sksl_uv({p}), bias({default_bias}))"
                                        ))
                                    }
                                    ("sample", 3) => {
                                        let p = rewrite_arg(1, needs_uv_helper);
                                        let b = rewrite_arg(2, needs_uv_helper);
                                        *needs_uv_helper = true;
                                        Some(format!(
                                            "{tex}.sample({smp}, _iw_sksl_uv({p}), bias({b}))"
                                        ))
                                    }
                                    ("sampleLod", 3) => {
                                        let p = rewrite_arg(1, needs_uv_helper);
                                        let lod = rewrite_arg(2, needs_uv_helper);
                                        *needs_uv_helper = true;
                                        Some(format!(
                                            "{tex}.sample({smp}, _iw_sksl_uv({p}), level({lod}))"
                                        ))
                                    }
                                    ("sampleGrad", 4) => {
                                        let p = rewrite_arg(1, needs_uv_helper);
                                        let dx = rewrite_arg(2, needs_uv_helper);
                                        let dy = rewrite_arg(3, needs_uv_helper);
                                        Some(format!(
                                            "{tex}.sample({smp}, {p}, gradient2d({dx}, {dy}))"
                                        ))
                                    }
                                    _ => None,
                                };
                                if let Some(rep) = replacement {
                                    out.push_str(&src[cursor..toks[i].start]);
                                    out.push_str(&rep);
                                    cursor = toks[rparen].end;
                                    i = rparen + 1;
                                    continue;
                                }
                            }
                        }
                    }
                }
            }

            // 2. Calls to lowered helper functions taking `thread Globals&` or `sampler2D`
            if !prev_is_member
                && toks[i].kind == Kind::Ident
                && i + 1 < tok_end
                && toks[i + 1].is_punct('(')
            {
                if let Some(hinfo) = helpers.get(toks[i].text(src)) {
                    if let Some(rparen) = find_matching(toks, i + 1, '(', ')') {
                        if rparen < tok_end {
                            let args = split_top_level(toks, i + 2, rparen, ',');
                            let mut expanded_args = Vec::new();
                            let mut any_changed = false;
                            for (aidx, &(as_, ae)) in args.iter().enumerate() {
                                match hinfo.lowered_params.get(&aidx) {
                                    Some(LoweredParamKind::GlobalsRef { .. })
                                        if ae - as_ == 1
                                            && scope
                                                .globals_var
                                                .as_deref()
                                                .is_some_and(|g| toks[as_].is_ident(src, g)) =>
                                    {
                                        any_changed = true;
                                        if keep_value_globals {
                                            expanded_args.push(toks[as_].text(src).to_string());
                                        }
                                        for f in globals_fields {
                                            match f {
                                                GlobalsField::BufferPtr { name, .. } => {
                                                    if let Some((target, is_ptr)) = scope.buffers.get(name) {
                                                        if *is_ptr {
                                                            expanded_args.push(format!("*{target}"));
                                                        } else {
                                                            expanded_args.push(target.clone());
                                                        }
                                                    }
                                                }
                                                GlobalsField::Sampler { name, .. } => {
                                                    if let Some((tex, smp, _)) = scope.samplers.get(name) {
                                                        expanded_args.push(tex.clone());
                                                        expanded_args.push(smp.clone());
                                                    }
                                                }
                                                GlobalsField::Value { .. } => (),
                                            }
                                        }
                                    }
                                    Some(LoweredParamKind::SamplerVal { .. }) => {
                                        if let Some((tex, smp, _)) =
                                            resolve_sampler_arg(src, toks, as_, ae, scope)
                                        {
                                            any_changed = true;
                                            expanded_args.push(tex);
                                            expanded_args.push(smp);
                                        } else {
                                            expanded_args.push(rewrite_range(
                                                src,
                                                toks,
                                                as_,
                                                ae,
                                                toks[as_].start,
                                                toks[ae - 1].end,
                                                scope,
                                                globals_fields,
                                                sampler_structs,
                                                helpers,
                                                default_bias,
                                                keep_value_globals,
                                                needs_uv_helper,
                                                skip_spans,
                                            ));
                                        }
                                    }
                                    _ => {
                                        expanded_args.push(rewrite_range(
                                            src,
                                            toks,
                                            as_,
                                            ae,
                                            toks[as_].start,
                                            toks[ae - 1].end,
                                            scope,
                                            globals_fields,
                                            sampler_structs,
                                            helpers,
                                            default_bias,
                                            keep_value_globals,
                                            needs_uv_helper,
                                            skip_spans,
                                        ));
                                    }
                                }
                            }
                            if any_changed {
                                out.push_str(&src[cursor..toks[i].start]);
                                out.push_str(toks[i].text(src));
                                out.push('(');
                                out.push_str(&expanded_args.join(", "));
                                out.push(')');
                                cursor = toks[rparen].end;
                                i = rparen + 1;
                                continue;
                            }
                        }
                    }
                }
            }

            // 3. Unary dereference `*_globals.<buf>` (only when NOT followed by `->`
            //    and NOT a binary multiplication after an identifier/number/`)`/`]`).
            let prev_can_multiply = i > tok_start
                && matches!(
                    toks[i - 1].kind,
                    Kind::Ident | Kind::Punct(')') | Kind::Punct(']') | Kind::Other
                );
            if !prev_can_multiply
                && toks[i].is_punct('*')
                && i + 3 < tok_end
                && toks[i + 2].is_punct('.')
                && toks[i + 3].kind == Kind::Ident
                && !(i + 4 < tok_end && toks[i + 4].kind == Kind::Arrow)
                && scope
                    .globals_var
                    .as_deref()
                    .is_some_and(|g| toks[i + 1].is_ident(src, g))
            {
                if let Some((target, is_ptr)) = scope.buffers.get(toks[i + 3].text(src)) {
                    out.push_str(&src[cursor..toks[i].start]);
                    if *is_ptr {
                        out.push('*');
                    }
                    out.push_str(target);
                    cursor = toks[i + 3].end;
                    i += 4;
                    continue;
                }
            }

            // 4. `<globals_var>.<field>->` or `<globals_var>.<sampler>.<tex|smp>`
            if !prev_is_member
                && i + 3 < tok_end
                && toks[i + 1].is_punct('.')
                && toks[i + 2].kind == Kind::Ident
                && scope
                    .globals_var
                    .as_deref()
                    .is_some_and(|g| toks[i].is_ident(src, g))
            {
                let field = toks[i + 2].text(src);
                if toks[i + 3].kind == Kind::Arrow {
                    if let Some((target, is_ptr)) = scope.buffers.get(field) {
                        out.push_str(&src[cursor..toks[i].start]);
                        out.push_str(target);
                        out.push_str(if *is_ptr { "->" } else { "." });
                        cursor = toks[i + 3].end;
                        i += 4;
                        continue;
                    }
                }
                if toks[i + 3].is_punct('.') && i + 4 < tok_end && toks[i + 4].kind == Kind::Ident {
                    if let Some((tex, smp, sname)) = scope.samplers.get(field) {
                        let s = &sampler_structs[sname];
                        let mem = toks[i + 4].text(src);
                        if mem == s.tex_member || mem == s.smp_member {
                            out.push_str(&src[cursor..toks[i].start]);
                            out.push_str(if mem == s.tex_member { tex } else { smp });
                            cursor = toks[i + 4].end;
                            i += 5;
                            continue;
                        }
                    }
                }
            }

            // 5. Direct `<s_param>.<tex|smp>`
            if !prev_is_member
                && i + 2 < tok_end
                && toks[i].kind == Kind::Ident
                && toks[i + 1].is_punct('.')
                && toks[i + 2].kind == Kind::Ident
            {
                if let Some((tex, smp, sname)) = scope.direct_samplers.get(toks[i].text(src)) {
                    let s = &sampler_structs[sname];
                    let mem = toks[i + 2].text(src);
                    if mem == s.tex_member || mem == s.smp_member {
                        out.push_str(&src[cursor..toks[i].start]);
                        out.push_str(if mem == s.tex_member { tex } else { smp });
                        cursor = toks[i + 2].end;
                        i += 3;
                        continue;
                    }
                }
            }

            i += 1;
        }
        if cursor < byte_end {
            out.push_str(&src[cursor..byte_end]);
        }
        out
    }

    pub(super) fn lower_sksl_msl(raw: &[u8]) -> Option<Vec<u8>> {
        let src = std::str::from_utf8(raw).ok()?;
        if !src.contains("struct Globals") && !src.contains("struct sampler") {
            return None;
        }
        let toks = tokenize(src);
        let mut sampler_structs: HashMap<String, SamplerStruct> = HashMap::new();
        let mut globals_fields: Vec<GlobalsField> = Vec::new();
        let mut globals_span: Option<(usize, usize)> = None;
        let mut remove_spans: Vec<(usize, usize)> = Vec::new();
        let mut default_bias = "-0.475".to_string();
        let mut funcs: Vec<TopFunc> = Vec::new();

        // Pass 1: top-level scan of structs, sample helpers, and functions.
        let mut i = 0;
        while i < toks.len() {
            if toks[i].kind == Kind::Other && toks[i].text(src).starts_with('#') {
                i += 1;
                continue;
            }
            if toks[i].is_ident(src, "using") {
                while i < toks.len() && !toks[i].is_punct(';') {
                    i += 1;
                }
                i = (i + 1).min(toks.len());
                continue;
            }
            if toks[i].is_ident(src, "struct") {
                if let Some((ss, next)) = parse_sampler_struct(src, &toks, i) {
                    remove_spans.push(ss.span);
                    sampler_structs.insert(ss.name.clone(), ss);
                    i = next;
                    continue;
                }
                if let Some((fields, span, next)) =
                    parse_globals_struct(src, &toks, i, &sampler_structs)
                {
                    globals_fields = fields;
                    globals_span = Some(span);
                    i = next;
                    continue;
                }
                // Skip any other struct definition cleanly.
                if let Some(open) = (i + 1..toks.len()).find(|&k| toks[k].is_punct('{') || toks[k].is_punct(';')) {
                    if toks[open].is_punct('{') {
                        if let Some(close) = find_matching(&toks, open, '{', '}') {
                            i = close + 1;
                            if toks.get(i).is_some_and(|t| t.is_punct(';')) {
                                i += 1;
                            }
                            continue;
                        }
                    } else {
                        i = open + 1;
                        continue;
                    }
                }
            }
            if !sampler_structs.is_empty() {
                if let Some((span, bias, next)) = parse_sample_helper(src, &toks, i, &sampler_structs)
                {
                    remove_spans.push(span);
                    if let Some(b) = bias {
                        default_bias = b;
                    }
                    i = next;
                    continue;
                }
            }
            if let Some((func, next)) = parse_top_func(src, &toks, i) {
                funcs.push(func);
                i = next;
                continue;
            }
            // Advance past any other top-level token/brace block.
            if toks[i].is_punct('{') {
                i = find_matching(&toks, i, '{', '}').map_or(i + 1, |c| c + 1);
            } else {
                i += 1;
            }
        }

        let has_lowered_globals = globals_fields
            .iter()
            .any(|f| !matches!(f, GlobalsField::Value { .. }));
        if !has_lowered_globals && sampler_structs.is_empty() {
            return None;
        }
        let keep_value_globals = globals_fields
            .iter()
            .any(|f| matches!(f, GlobalsField::Value { .. }));

        // Pass 2: collect helper functions taking `thread Globals&` or `sampler2D`.
        let mut helpers: HashMap<String, HelperInfo> = HashMap::new();
        let mut helper_param_spans: Vec<(usize, HashMap<usize, (LoweredParamKind, (usize, usize))>)> =
            Vec::new();
        for (fidx, func) in funcs.iter().enumerate() {
            if func.is_entry {
                continue;
            }
            let pmap = parse_helper_params(
                src,
                &toks,
                func,
                has_lowered_globals,
                &sampler_structs,
            );
            if !pmap.is_empty() {
                let lowered_params = pmap
                    .iter()
                    .map(|(&k, (kind, _))| (k, kind.clone()))
                    .collect();
                helpers.insert(func.name.clone(), HelperInfo { lowered_params });
                helper_param_spans.push((fidx, pmap));
            }
        }

        // Collect all top-level edits as (byte_start, byte_end, replacement).
        let mut edits: Vec<(usize, usize, String)> = Vec::new();
        let mut uv_insert_at: Option<usize> = None;
        for &(s, e) in &remove_spans {
            if uv_insert_at.is_none() {
                uv_insert_at = Some(s);
            }
            edits.push((s, e, String::new()));
        }
        if let Some((gs, ge)) = globals_span {
            if has_lowered_globals {
                if uv_insert_at.is_none() {
                    uv_insert_at = Some(gs);
                }
                if keep_value_globals {
                    let mut kept = String::from("struct Globals {\n");
                    for f in &globals_fields {
                        if let GlobalsField::Value { raw } = f {
                            kept.push_str("    ");
                            kept.push_str(raw);
                            kept.push_str(";\n");
                        }
                    }
                    kept.push_str("};");
                    edits.push((gs, ge, kept));
                } else {
                    edits.push((gs, ge, String::new()));
                }
            }
        }

        let mut needs_uv_helper = false;

        // Pass 3: rewrite helper functions taking `thread Globals&` or `sampler2D`.
        for (fidx, pmap) in helper_param_spans {
            let func = &funcs[fidx];
            let mut scope = ScopeBindings {
                globals_var: None,
                buffers: HashMap::new(),
                samplers: HashMap::new(),
                direct_samplers: HashMap::new(),
            };
            for (kind, (ps, pe)) in pmap.values() {
                match kind {
                    LoweredParamKind::GlobalsRef { var_name } => {
                        let expanded = format_globals_expanded_params(
                            &globals_fields,
                            &sampler_structs,
                            keep_value_globals.then_some(var_name.as_str()),
                        );
                        edits.push((*ps, *pe, expanded));
                        scope.globals_var = Some(var_name.clone());
                        for f in &globals_fields {
                            match f {
                                GlobalsField::BufferPtr { name, .. } => {
                                    scope
                                        .buffers
                                        .insert(name.clone(), (format!("_iw_g_{name}"), false));
                                }
                                GlobalsField::Sampler { struct_name, name } => {
                                    scope.samplers.insert(
                                        name.clone(),
                                        (
                                            format!("_iw_g_{name}_tex"),
                                            format!("_iw_g_{name}_smp"),
                                            struct_name.clone(),
                                        ),
                                    );
                                }
                                GlobalsField::Value { .. } => (),
                            }
                        }
                    }
                    LoweredParamKind::SamplerVal {
                        struct_name,
                        var_name,
                    } => {
                        let s = &sampler_structs[struct_name];
                        let tex_name = format!("{var_name}_tex");
                        let smp_name = format!("{var_name}_smp");
                        edits.push((
                            *ps,
                            *pe,
                            format!("{} {tex_name}, sampler {smp_name}", s.tex_type),
                        ));
                        scope.direct_samplers.insert(
                            var_name.clone(),
                            (tex_name, smp_name, struct_name.clone()),
                        );
                    }
                }
            }
            let body_rewritten = rewrite_range(
                src,
                &toks,
                func.lbrace + 1,
                func.rbrace,
                toks[func.lbrace].end,
                toks[func.rbrace].start,
                &scope,
                &globals_fields,
                &sampler_structs,
                &helpers,
                &default_bias,
                keep_value_globals,
                &mut needs_uv_helper,
                &[],
            );
            edits.push((toks[func.lbrace].end, toks[func.rbrace].start, body_rewritten));
        }

        // Pass 4: rewrite entry points (and any function declaring `Globals <var>{...};`).
        for func in &funcs {
            if helpers.contains_key(&func.name) {
                continue;
            }
            // Find `Globals <var> { ... };` or `Globals <var> = { ... };` inside body.
            let mut decl_info = None;
            let mut k = func.lbrace + 1;
            while k + 3 < func.rbrace {
                if toks[k].is_ident(src, "Globals") && toks[k + 1].kind == Kind::Ident {
                    let mut ob = k + 2;
                    if toks.get(ob).is_some_and(|t| t.is_punct('=')) {
                        ob += 1;
                    }
                    if toks.get(ob).is_some_and(|t| t.is_punct('{')) {
                        if let Some(cb) = find_matching(&toks, ob, '{', '}') {
                            if cb + 1 < func.rbrace && toks[cb + 1].is_punct(';') {
                                decl_info = Some((k, toks[k + 1].text(src).to_string(), ob, cb, cb + 1));
                                break;
                            }
                        }
                    }
                }
                k += 1;
            }
            let Some((decl_tok, var_name, ob, cb, semi_tok)) = decl_info else {
                continue;
            };
            let inits = split_top_level(&toks, ob + 1, cb, ',');
            if inits.len() != globals_fields.len() {
                // Unexpected initializer arity; bail out safely to avoid miscompiling.
                return None;
            }
            let mut scope = ScopeBindings {
                globals_var: Some(var_name.clone()),
                buffers: HashMap::new(),
                samplers: HashMap::new(),
                direct_samplers: HashMap::new(),
            };
            let mut kept_inits = Vec::new();
            for (field, (is, ie)) in globals_fields.iter().zip(inits.iter()) {
                match field {
                    GlobalsField::BufferPtr { name, .. } => {
                        let param_start = if toks[*is].is_punct('&') && *is + 1 < *ie {
                            *is + 1
                        } else {
                            *is
                        };
                        let param = src[toks[param_start].start..toks[*ie - 1].end]
                            .trim()
                            .to_string();
                        let is_ptr =
                            find_param_is_pointer(src, &toks, func.lparen, func.rparen, &param);
                        scope.buffers.insert(name.clone(), (param, is_ptr));
                    }
                    GlobalsField::Sampler { struct_name, name } => {
                        if !toks[*is].is_punct('{') {
                            return None;
                        }
                        let inner_cb = find_matching(&toks, *is, '{', '}')?;
                        let pair = split_top_level(&toks, *is + 1, inner_cb, ',');
                        if pair.len() != 2 {
                            return None;
                        }
                        let a = src[toks[pair[0].0].start..toks[pair[0].1 - 1].end]
                            .trim()
                            .to_string();
                        let b = src[toks[pair[1].0].start..toks[pair[1].1 - 1].end]
                            .trim()
                            .to_string();
                        let (tex, smp) = if sampler_structs[struct_name].tex_first {
                            (a, b)
                        } else {
                            (b, a)
                        };
                        scope
                            .samplers
                            .insert(name.clone(), (tex, smp, struct_name.clone()));
                    }
                    GlobalsField::Value { .. } => {
                        kept_inits.push(src[toks[*is].start..toks[*ie - 1].end].trim().to_string());
                    }
                }
            }

            let mut skip_spans = Vec::new();
            let decl_span = (toks[decl_tok].start, toks[semi_tok].end);
            if !keep_value_globals {
                skip_spans.push(decl_span);
                // Also skip `(void)_globals;` statements in the function body.
                let mut m = func.lbrace + 1;
                while m + 4 < func.rbrace {
                    if toks[m].is_punct('(')
                        && toks[m + 1].is_ident(src, "void")
                        && toks[m + 2].is_punct(')')
                        && toks[m + 3].is_ident(src, &var_name)
                        && toks[m + 4].is_punct(';')
                    {
                        skip_spans.push((toks[m].start, toks[m + 4].end));
                        m += 5;
                    } else {
                        m += 1;
                    }
                }
            }

            let mut body_rewritten = rewrite_range(
                src,
                &toks,
                func.lbrace + 1,
                func.rbrace,
                toks[func.lbrace].end,
                toks[func.rbrace].start,
                &scope,
                &globals_fields,
                &sampler_structs,
                &helpers,
                &default_bias,
                keep_value_globals,
                &mut needs_uv_helper,
                &skip_spans,
            );
            if keep_value_globals {
                // Replace the original `Globals _globals{...};` inside `body_rewritten`.
                let rel_start = decl_span.0 - toks[func.lbrace].end;
                let rel_end = decl_span.1 - toks[func.lbrace].end;
                let orig = &src[decl_span.0..decl_span.1];
                if let Some(pos) = body_rewritten
                    .get(rel_start..rel_end)
                    .filter(|s| *s == orig)
                    .map(|_| rel_start)
                    .or_else(|| body_rewritten.find(orig))
                {
                    let trimmed = format!("Globals {var_name}{{{}}};", kept_inits.join(", "));
                    body_rewritten.replace_range(pos..pos + orig.len(), &trimmed);
                }
            }
            edits.push((toks[func.lbrace].end, toks[func.rbrace].start, body_rewritten));
        }

        if needs_uv_helper {
            if let Some(pos) = uv_insert_at {
                edits.push((
                    pos,
                    pos,
                    "float2 _iw_sksl_uv(float2 p) { return p; }\nfloat2 _iw_sksl_uv(float3 p) { return p.xy / p.z; }\n"
                        .to_string(),
                ));
            }
        }

        // Apply non-overlapping edits sorted by start offset.
        edits.sort_by_key(|(s, e, _)| (*s, *e));
        let mut result = String::with_capacity(src.len() + 128);
        let mut cursor = 0;
        for (s, e, rep) in edits {
            if s < cursor {
                continue;
            }
            result.push_str(&src[cursor..s]);
            result.push_str(&rep);
            cursor = e;
        }
        result.push_str(&src[cursor..]);
        Some(result.into_bytes())
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn narrow_capabilities_follow_logical_device_features() {
        use crate::gpu::ScalarFeatures;
        let all = ScalarFeatures {
            float16: true,
            int16: true,
            int8: true,
            storage8: true,
            uniform8: true,
            storage16: true,
            uniform16: true,
            io16: true,
            preserve16: true,
            ..Default::default()
        };
        for cap in [9, 22, 39, 4433, 4434, 4436, 4448, 4449] {
            let words = [0x07230203, 0x10500, 0, 1, 0, (2 << 16) | 17, cap];
            assert!(check_msl_module(&words, &all).is_ok());
            assert!(check_msl_module(&words, &Default::default()).is_err());
        }
        let mode = [0x07230203, 0x10500, 0, 2, 0, (4 << 16) | 16, 1, 4461, 16];
        assert!(check_msl_module(&mode, &all).is_ok());
        assert!(check_msl_module(&mode, &ScalarFeatures { preserve16: false, ..all }).is_err());
    }

    fn assert_valid_spirv(words: &[u32]) {
        assert!(words.len() >= 5, "SPIR-V too short");
        assert_eq!(words[0], 0x0723_0203, "bad SPIR-V magic");
        let mut code = &words[5..];
        while !code.is_empty() {
            let n = (code[0] >> 16) as usize;
            assert!(n > 0 && n <= code.len(), "malformed SPIR-V instruction");
            code = &code[n..];
        }
        if std::path::Path::new("/usr/bin/spirv-val").is_file() {
            use std::io::Write;
            let mut child = std::process::Command::new("/usr/bin/spirv-val")
                .args(["--target-env", "vulkan1.2", "-"])
                .stdin(std::process::Stdio::piped())
                .stdout(std::process::Stdio::piped())
                .stderr(std::process::Stdio::piped())
                .spawn()
                .expect("spawn spirv-val");
            {
                let stdin = child.stdin.as_mut().unwrap();
                let bytes: Vec<u8> = words.iter().flat_map(|w| w.to_le_bytes()).collect();
                stdin.write_all(&bytes).unwrap();
            }
            let out = child.wait_with_output().unwrap();
            assert!(
                out.status.success(),
                "spirv-val failed: {}",
                String::from_utf8_lossy(&out.stderr)
            );
        }
    }

    #[test]
    fn non_sksl_shader_is_untouched() {
        let plain = br#"#include <metal_stdlib>
using namespace metal;
vertex float4 vs(uint v [[vertex_id]]) { return float4(0.0); }
fragment float4 fs(texture2d<float> t [[texture(0)]], sampler s [[sampler(0)]]) {
    return t.sample(s, float2(0.5));
}"#;
        assert!(sksl::lower_sksl_msl(plain).is_none());
        let lib = Lib::source(plain).expect("plain MSL compiles");
        assert_eq!(lib.ty("vs").unwrap(), 1);
        assert_eq!(lib.ty("fs").unwrap(), 2);
    }

    #[test]
    fn skia_vertex_globals_pointer_compiles_via_mslc() {
        let vs = br#"#include <metal_stdlib>
#include <simd/simd.h>
using namespace metal;
struct Inputs {
    float2 inPosition [[attribute(0)]];
    half4 inColor [[attribute(1)]];
};
struct Outputs {
    float4 sk_Position [[position]];
    half4 vinColor_S0 [[user(locn0)]];
    float2 vTransformedCoords_S0 [[user(locn1)]];
};
struct uniformBuffer {
    float4 sk_RTAdjust;
    float3x3 umatrix_S1;
};
struct Globals {
    constant uniformBuffer* _anonInterface0;
};
float3x2 float3x2_from_float3x3(float3x3 x0) {
    return float3x2(float2(x0[0].xy), float2(x0[1].xy), float2(x0[2].xy));
}
vertex Outputs vertexMain(Inputs _in [[stage_in]], constant uniformBuffer& _anonInterface0 [[buffer(0)]], uint sk_VertexID [[vertex_id]], uint sk_InstanceID [[instance_id]]) {
    Globals _globals{&_anonInterface0};
    (void)_globals;
    Outputs _out;
    (void)_out;
    _out.vinColor_S0 = _in.inColor;
    _out.vTransformedCoords_S0 = float3x2_from_float3x3(_globals._anonInterface0->umatrix_S1) * float3(_in.inPosition, 1.0);
    _out.sk_Position = float4(_in.inPosition * _globals._anonInterface0->sk_RTAdjust.xz + _globals._anonInterface0->sk_RTAdjust.yw, 0.0, 1.0);
    return _out;
}"#;
        let lowered = sksl::lower_sksl_msl(vs).expect("SkSL vertex lowered");
        let lowered_str = std::str::from_utf8(&lowered).unwrap();
        assert!(!lowered_str.contains("struct Globals"));
        assert!(!lowered_str.contains("_globals"));
        let lib = Lib::source(vs).expect("Skia vertex shader compiles through mslc");
        assert_eq!(lib.ty("vertexMain").unwrap(), 1);
        let Lib::Msl { words, entries } = lib else {
            unreachable!()
        };
        assert_valid_spirv(&words);
        assert_eq!(entries.len(), 1);
    }

    #[test]
    fn skia_fragment_sampler2d_and_globals_compiles_via_mslc() {
        let fs = br#"#include <metal_stdlib>
#include <simd/simd.h>
using namespace metal;
struct sampler2D {texture2d<half> tex;sampler smp;};half4 sample(sampler2D i, float2 p, float b=-0.475) { return i.tex.sample(i.smp, p, bias(b)); }half4 sample(sampler2D i, float3 p, float b=-0.475) { return i.tex.sample(i.smp, p.xy / p.z, bias(b)); }half4 sampleLod(sampler2D i, float2 p, float lod) { return i.tex.sample(i.smp, p, level(lod)); }half4 sampleLod(sampler2D i, float3 p, float lod) {return i.tex.sample(i.smp, p.xy / p.z, level(lod));}half4 sampleGrad(sampler2D i, float2 p, float2 dPdx, float2 dPdy) {return i.tex.sample(i.smp, p, gradient2d(dPdx, dPdy));}struct Inputs {
    half4 vcolor_S0 [[user(locn0) flat]];
    float2 vTransformedCoords_6_S0 [[user(locn1)]];
};
struct Outputs {
    half4 sk_FragColor [[color(0)]];
};
struct uniformBuffer {
    float4 sk_RTAdjust;
    half4 ucolor_S1_c0;
    half4 ublend_S1;
};
struct Globals {
    sampler2D uTextureSampler_0_S1;
    constant uniformBuffer* _anonInterface0;
};
fragment Outputs fragmentMain(Inputs _in [[stage_in]], texture2d<half> uTextureSampler_0_S1_Tex [[texture(0)]], sampler uTextureSampler_0_S1_Smplr [[sampler(0)]], constant uniformBuffer& _anonInterface0 [[buffer(0)]], bool _frontFacing [[front_facing]], float4 _fragCoord [[position]]) {
    Globals _globals{{uTextureSampler_0_S1_Tex, uTextureSampler_0_S1_Smplr}, &_anonInterface0};
    (void)_globals;
    Outputs _out;
    (void)_out;
    half4 _5_input = _in.vcolor_S0 * sample(_globals.uTextureSampler_0_S1, _in.vTransformedCoords_6_S0).x;
    half2 _7_d = _globals._anonInterface0->ublend_S1.xy + _globals._anonInterface0->ublend_S1.zw * half2(_5_input.w, _globals._anonInterface0->ucolor_S1_c0.w);
    _out.sk_FragColor = _globals._anonInterface0->ucolor_S1_c0 * _7_d.x + _5_input * _7_d.y;
    return _out;
}"#;
        let lib = Lib::source(fs).expect("Skia fragment+sampler2D shader compiles through mslc");
        assert_eq!(lib.ty("fragmentMain").unwrap(), 2);
        let Lib::Msl { words, entries } = lib else {
            unreachable!()
        };
        assert_valid_spirv(&words);
        let bindings = entries[0]["bindings"].as_array().unwrap();
        assert!(bindings.iter().any(|b| b["kind"] == "Texture" && b["metal_index"] == 0));
        assert!(bindings.iter().any(|b| b["kind"] == "Sampler" && b["metal_index"] == 0));
        assert!(bindings.iter().any(|b| b["kind"] == "Buffer" && b["metal_index"] == 0));
    }

    #[test]
    fn skia_helpers_float3_lod_grad_and_partial_globals_compile_via_mslc() {
        let src = br#"#include <metal_stdlib>
using namespace metal;
struct sampler2D {texture2d<float> tex;sampler smp;};
float4 sample(sampler2D i, float2 p, float b=-0.475) { return i.tex.sample(i.smp, p, bias(b)); }
float4 sample(sampler2D i, float3 p, float b=-0.475) { return i.tex.sample(i.smp, p.xy / p.z, bias(b)); }
float4 sampleLod(sampler2D i, float2 p, float lod) { return i.tex.sample(i.smp, p, level(lod)); }
float4 sampleGrad(sampler2D i, float2 p, float2 dx, float2 dy) { return i.tex.sample(i.smp, p, gradient2d(dx, dy)); }
struct U { float4 scale; float4 bias; };
struct Globals {
    sampler2D uTex;
    constant U* _u;
    float4 accum;
};
float4 helper_globals(thread Globals& _globals, float3 uvw) {
    float4 a = sample(_globals.uTex, uvw, -0.25);
    float4 b = sampleLod(_globals.uTex, uvw.xy * _globals._u->scale.xy, 0.0);
    float4 c = sampleGrad(_globals.uTex, uvw.xy, float2(0.01, 0.0), float2(0.0, 0.01));
    return (a + b + c) * _globals.accum + _globals._u->bias;
}
float4 helper_sampler(sampler2D s, float2 uv) {
    return s.tex.sample(s.smp, uv);
}
fragment float4 fragmentMain(texture2d<float> t [[texture(0)]], sampler s [[sampler(0)]], constant U& u [[buffer(0)]], float4 pos [[position]]) {
    Globals _globals{{t, s}, &u, float4(1.0)};
    return helper_globals(_globals, float3(pos.xy, 1.0)) + helper_sampler(_globals.uTex, pos.xy);
}"#;
        let lib = Lib::source(src).expect("SkSL helpers/float3/lod/grad/partial Globals compile");
        assert_eq!(lib.ty("fragmentMain").unwrap(), 2);
        let Lib::Msl { words, .. } = &lib else {
            unreachable!()
        };
        assert_valid_spirv(words);
        check_msl_module(words, &Default::default()).expect("float32 lowered SkSL shader passes check_msl_module");
    }

    #[test]
    fn skia_spotube6_corpus_all_50_compile() {
        let dir = std::env::var_os("SPOTUBE6_CORPUS").map(std::path::PathBuf::from)
            .unwrap_or_else(|| std::path::Path::new(env!("CARGO_MANIFEST_DIR"))
                .join("../../build/spotube6-shaders/corpus"));
        if !dir.is_dir() {
            return;
        }
        let mut files: Vec<_> = std::fs::read_dir(dir)
            .unwrap()
            .filter_map(|e| e.ok().map(|e| e.path()))
            .filter(|p| p.extension().and_then(|s| s.to_str()) == Some("metal"))
            .collect();
        files.sort();
        assert_eq!(files.len(), 50, "expected 50 Spotube 6.2.0 corpus shaders");
        let mut passed = 0usize;
        let mut failures = Vec::new();
        for path in &files {
            let bytes = std::fs::read(path).unwrap();
            match Lib::source(&bytes) {
                Ok(Lib::Msl { words, entries }) => {
                    assert_valid_spirv(&words);
                    assert!(!entries.is_empty(), "no entry points in {}", path.display());
                    passed += 1;
                }
                Ok(Lib::Air(_)) => unreachable!(),
                Err(e) => failures.push(format!("{}: {e}", path.display())),
            }
        }
        assert!(
            failures.is_empty(),
            "Spotube 6.2.0 corpus: {passed}/50 passed; failures:\n{}",
            failures.join("\n")
        );
    }
}
