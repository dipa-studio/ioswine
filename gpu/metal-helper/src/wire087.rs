//! Negotiated IWM2 resident images. All wire values are little-endian and unaligned.
use super::*;
use crate::gpu::canonical;
use metal2vulkan::pipeline::ColorAttachmentDescriptor;

pub type ImageRef = [u32; 3];
pub type Targets = [u32; 4]; // color, depth, stencil, samples

#[derive(Clone, Copy, Hash, Eq, PartialEq)]
pub struct Raster {
    pub cull: u32,
    pub winding: u32,
    pub fill: u32,
    pub compare: u32,
    pub write: bool,
    pub faces: [[u32; 7]; 2],
}
pub struct DrawState<'a> {
    pub instances: u32,
    pub first_instance: u32,
    pub base_vertex: i32,
    pub index_kind: u32,
    pub indices: &'a [u8],
    pub streams: HashMap<u32, (&'a [u8], u32)>,
    pub raster: Raster,
    pub refs: [u32; 2],
    pub textures: HashMap<u32, u32>,
    pub samplers: HashMap<u32, u32>,
}
pub type Colors = [Option<ColorAttachmentDescriptor>; 8];
pub fn single(color: ColorAttachmentDescriptor) -> Colors {
    let mut colors = [None; 8];
    colors[0] = Some(color);
    colors
}
/// One Metal color attachment slot. `image[0] == 0` marks an unused slot.
#[derive(Clone, Copy, Default)]
pub struct ColorTarget {
    pub image: ImageRef,
    pub resolve: ImageRef,
    pub load: u32,
    pub store: u32,
    pub clear: [f32; 4],
}
pub struct Render<'a> {
    pub w: u32,
    pub h: u32,
    /// Indexed by Metal color slot; slot 0 is always used and trailing unused slots are trimmed.
    pub colors: Vec<ColorTarget>,
    pub depth_ref: ImageRef,
    pub stencil_ref: ImageRef,
    pub ds_actions: [u32; 4], // depth load/store, stencil load/store
    pub depth: f32,
    pub stencil: u32,
    pub draws: Vec<Draw<'a>>,
}
impl<'a> Render<'a> {
    pub fn parse(c: Cursor<'a>) -> Result<Self> {
        Self::parse_with(c, false)
    }
    /// 0x870e: w, h, n (1..=8) and n slots of {image ref, resolve ref, load, store,
    /// clear rgba}, then the 0x8703 depth/stencil tail.
    pub fn parse_mrt(c: Cursor<'a>) -> Result<Self> {
        Self::parse_with(c, true)
    }
    fn parse_with(mut c: Cursor<'a>, mrt: bool) -> Result<Self> {
        let [w, h] = c.words()?;
        let mut colors = vec![];
        let (depth_ref, stencil_ref, ds_actions);
        if mrt {
            let n = c.u()?;
            if !(1..=8).contains(&n) {
                return Err("invalid color attachment count".into());
            }
            for _ in 0..n {
                let image = c.words()?;
                let resolve = c.words()?;
                let [load, store] = c.words()?;
                let clear = c.floats()?;
                colors.push(ColorTarget {
                    image,
                    resolve,
                    load,
                    store,
                    clear,
                });
            }
            depth_ref = c.words()?;
            stencil_ref = c.words()?;
            ds_actions = c.words()?;
        } else {
            let [color, resolve, depth, stencil] = [c.words()?, c.words()?, c.words()?, c.words()?];
            let [load, store, dl, ds, sl, ss] = c.words()?;
            colors.push(ColorTarget {
                image: color,
                resolve,
                load,
                store,
                clear: c.floats()?,
            });
            depth_ref = depth;
            stencil_ref = stencil;
            ds_actions = [dl, ds, sl, ss];
        }
        let depth = f64::from_le_bytes(c.take(8)?.try_into()?);
        let [stencil, n] = c.words()?;
        let unused = |t: &ColorTarget| {
            t.image == [0; 3] && t.resolve == [0; 3] && t.load == 0 && t.store == 0
        };
        if !(1..=16384).contains(&w)
            || !(1..=16384).contains(&h)
            || n > 1024
            || !colors.iter().all(|t| t.clear.iter().all(|v| v.is_finite()))
            || !depth.is_finite()
            || (depth_ref[0] != 0 && !(0.0..=1.0).contains(&depth))
            || (mrt
                && (colors[0].image[0] == 0
                    || colors.iter().any(|t| t.image[0] == 0 && !unused(t))))
        {
            return Err("invalid resident render pass".into());
        }
        while colors.len() > 1 && colors.last().is_some_and(unused) {
            colors.pop();
        }
        let mut draws = Vec::with_capacity(n as usize);
        for _ in 0..n {
            let size = c.u()? as usize;
            draws.push(draw(Cursor(c.take(size)?), w, h)?);
        }
        c.done()?;
        Ok(Self {
            w,
            h,
            colors,
            depth_ref,
            stencil_ref,
            ds_actions,
            depth: depth as f32,
            stencil,
            draws,
        })
    }
    /// Every attachment image reference of the pass (unused slots are skipped).
    pub fn refs(&self) -> impl Iterator<Item = ImageRef> + '_ {
        self.colors
            .iter()
            .flat_map(|t| [t.image, t.resolve])
            .chain([self.depth_ref, self.stencil_ref])
            .filter(|r| r[0] != 0)
    }
}
fn draw<'a>(mut c: Cursor<'a>, w: u32, h: u32) -> Result<Draw<'a>> {
    let [pso, primitive, index_kind, start, count, instances, first_instance, base, n] =
        c.words()?;
    const LIMIT: u32 = 16 << 20;
    let base_vertex = base as i32;
    if pso == 0
        || primitive > 4
        || count > LIMIT
        || instances > LIMIT
        || u64::from(count) * u64::from(instances) > u64::from(LIMIT)
        || first_instance
            .checked_add(instances.saturating_sub(1))
            .is_none()
    {
        return Err("invalid resident draw range".into());
    }
    match index_kind {
        0 if n == 0 && base == 0 && start.checked_add(count).is_some() => (),
        1 | 2 if start == 0 && n == count * (2 * index_kind) => (),
        _ => return Err("invalid index data".into()),
    }
    let indices = c.take(n as usize)?;
    let scissor = c.words()?;
    let [x, y, sw, sh] = scissor;
    let viewport = c.floats()?;
    let [_, _, vw, vh, near, far] = viewport;
    if x > w
        || y > h
        || sw > w - x
        || sh > h - y
        || !viewport.iter().all(|v| v.is_finite())
        || vw <= 0.
        || vh <= 0.
        || !(0.0..=1.0).contains(&near)
        || !(0.0..=1.0).contains(&far)
    {
        return Err("invalid viewport or scissor".into());
    }
    let [cull, winding, fill] = c.words()?;
    let refs = c.words()?;
    let [compare, write] = c.words()?;
    let faces = [c.words::<7>()?, c.words()?];
    if cull > 2
        || winding > 1
        || fill > 1
        || compare > 7
        || write > 1
        || faces
            .iter()
            .any(|f| f[0] > 1 || f[1..5].iter().any(|&v| v > 7))
    {
        return Err("invalid raster or depth/stencil state".into());
    }
    let raster = Raster {
        cull,
        winding,
        fill,
        compare,
        write: write != 0,
        faces,
    };
    let mut ext = DrawState {
        instances,
        first_instance,
        base_vertex,
        index_kind,
        indices,
        streams: Default::default(),
        raster,
        refs,
        textures: Default::default(),
        samplers: Default::default(),
    };
    let mut bindings = HashMap::new();
    let mut textures = HashMap::new();
    let mut samplers = HashMap::new();
    let mut blend_color = None;
    let n = c.u()?;
    if n > 351 {
        return Err("too many draw bindings".into());
    }
    for _ in 0..n {
        let [kind, slot, len] = c.words()?;
        match kind {
            8 if slot < 31 && len > 4 => {
                let offset = c.u()?;
                let bytes = c.take((len - 4) as usize)?;
                let suffix = bytes
                    .get(offset as usize..)
                    .filter(|s| !s.is_empty())
                    .ok_or("invalid vertex buffer offset")?;
                if bindings.insert(Slot(Stage::Vertex, slot), suffix).is_some() {
                    return Err("duplicate vertex buffer".into());
                }
                ext.streams.insert(slot, (bytes, offset));
            }
            1 | 2 if slot < 31 && len != 0 => {
                let stage = if kind == 1 {
                    Stage::Vertex
                } else {
                    Stage::Fragment
                };
                if bindings
                    .insert(Slot(stage, slot), c.take(len as usize)?)
                    .is_some()
                {
                    return Err("duplicate buffer".into());
                }
            }
            3 | 4 | 6 | 7 if len == 4 => {
                let (map, limit) = match kind {
                    3 => (&mut textures, 128),
                    4 => (&mut samplers, 16),
                    6 => (&mut ext.textures, 128),
                    _ => (&mut ext.samplers, 16),
                };
                let id = c.u()?;
                if id == 0 || slot >= limit || map.insert(slot, id).is_some() {
                    return Err("invalid sampled binding".into());
                }
            }
            5 if slot == 0 && len == 16 && blend_color.is_none() => {
                blend_color = Some(c.floats()?);
            }
            _ => return Err("invalid resident binding".into()),
        }
    }
    c.done()?;
    Ok(Draw {
        extended: Some(ext),
        pso,
        primitive,
        start,
        count,
        scissor,
        viewport,
        bindings,
        textures,
        samplers,
        blend_color: blend_color.unwrap_or([0.; 4]),
    })
}
pub fn blend(color: &mut ColorAttachmentDescriptor, c: &mut Cursor) -> Result<()> {
    color.blending_enabled = match c.u()? {
        0 => false,
        1 => true,
        _ => return Err("invalid blending flag".into()),
    };
    color.source_rgb_blend_factor = c.u()?.try_into()?;
    color.destination_rgb_blend_factor = c.u()?.try_into()?;
    color.rgb_blend_operation = c.u()?.try_into()?;
    color.source_alpha_blend_factor = c.u()?.try_into()?;
    color.destination_alpha_blend_factor = c.u()?.try_into()?;
    color.alpha_blend_operation = c.u()?.try_into()?;
    color.write_mask = c.u()?.try_into()?;
    Ok(())
}
impl Session {
    pub(super) fn dispatch087(&mut self, op: u32, mut c: Cursor) -> Result<Reply> {
        match op {
            0x8700 => {
                c.done()?;
                Ok(Reply::Bytes(self.gpu.caps087()))
            }
            0x8701 => {
                let desc = c.words()?;
                c.done()?;
                let id = self.id()?;
                #[cfg(target_os = "android")]
                self.reclaim_textures(true)?;
                let resource = self
                    .gpu
                    .image087(desc, TEXTURE_BUDGET - self.texture_bytes)?;
                self.texture_bytes += resource.bytes;
                self.resources.insert(id, resource);
                Ok(Reply::word(id))
            }
            0x8702 | 0x870d => {
                let params = c.0;
                // 0x8702: color, depth, stencil, samples, blend[8].
                // 0x870d: n (1..=8), depth, stencil, samples, then n x (format, blend[8]);
                // a zero format with zero blend words marks an unused slot, slot 0 is required.
                let (targets, colors) = if op == 0x8702 {
                    let mut targets: Targets = c.words()?;
                    targets[0] = canonical(targets[0]);
                    let mut color = ColorAttachmentDescriptor::new(targets[0].try_into()?);
                    blend(&mut color, &mut c)?;
                    (targets, single(color))
                } else {
                    let [n, depth, stencil, samples] = c.words()?;
                    if !(1..=8).contains(&n) {
                        return Err("invalid color attachment count".into());
                    }
                    let mut colors: Colors = [None; 8];
                    for slot in colors.iter_mut().take(n as usize) {
                        let format = c.u()?;
                        if format == 0 {
                            if c.words::<8>()? != [0; 8] {
                                return Err("unused color slot with blend state".into());
                            }
                            continue;
                        }
                        let mut color =
                            ColorAttachmentDescriptor::new(canonical(format).try_into()?);
                        blend(&mut color, &mut c)?;
                        *slot = Some(color);
                    }
                    let color = colors[0].ok_or("color attachment 0 required")?;
                    let targets = [color.pixel_format.as_raw(), depth, stencil, samples];
                    (targets, colors)
                };
                self.gpu.validate_colors(targets, &colors)?;
                let fixed = params.len() - c.0.len();
                let id = self.id()?;
                let (vk, v) = self.libs.get(&c.u()?).ok_or("unknown vertex library")?;
                let (fk, f) = self.libs.get(&c.u()?).ok_or("unknown fragment library")?;
                let [nv, nf] = c.words()?;
                let vn = std::str::from_utf8(c.take(nv as usize)?)?;
                let fnm = std::str::from_utf8(c.take(nf as usize)?)?;
                let trailer = c.0;
                let input = self.gpu.vertex_input(&mut c)?;
                c.done()?;
                let tag: &[u8] = if op == 0x8702 {
                    b"metal-087-v1"
                } else {
                    b"metal-mrt-v1"
                };
                let key = cache::key(&[
                    tag,
                    vk,
                    fk,
                    &params[..fixed],
                    vn.as_bytes(),
                    fnm.as_bytes(),
                    trailer,
                ]);
                let p = if let Some(p) = self.psos.values().find(|p| p.key == key) {
                    p.clone()
                } else {
                    let mut program =
                        Program::compile(&self.gpu, v, vn, f, fnm, &colors, targets, &key)?;
                    program.vertex_input = input;
                    Rc::new(self.gpu.pipeline(program, colors, key, Some(targets))?)
                };
                self.psos.insert(id, p);
                Ok(Reply::word(id))
            }
            0x8703 | 0x870e => {
                let render = if op == 0x8703 {
                    Render::parse(c)?
                } else {
                    Render::parse_mrt(c)?
                };
                self.gpu.render087(&render, &self.psos, &self.resources)?;
                Ok(Reply::Empty)
            }
            0x8704 | 0x8707 => {
                let r = c.words()?;
                let region = c.words()?;
                let bytes = if op == 0x8704 {
                    let n = c.u()? as usize;
                    Some(c.take(n)?)
                } else {
                    None
                };
                c.done()?;
                self.gpu
                    .transfer087(&self.resources, r, region, bytes)
                    .map(Reply::Bytes)
            }
            0x8705 => {
                let src = c.words()?;
                let xy = c.words()?;
                let dst = c.words()?;
                let dst_xy = c.words()?;
                let wh = c.words()?;
                c.done()?;
                self.gpu
                    .copy087(&self.resources, src, xy, dst, dst_xy, wh)?;
                Ok(Reply::Empty)
            }
            0x8706 => {
                let id = c.u()?;
                c.done()?;
                self.gpu.mips087(&self.resources, id)?;
                Ok(Reply::Empty)
            }
            0x870a => {
                let [min, mag, s, t, mip] = c.words()?;
                let lod = c.floats()?;
                c.done()?;
                let id = self.id()?;
                let sampler = self.gpu.sampler_lod(min, mag, s, t, mip, lod)?;
                self.resources.insert(id, sampler);
                Ok(Reply::word(id))
            }
            0x8708 => Err("MSL compile options not supported by this compiler".into()),
            #[cfg(target_os = "android")]
            0x8709 => {
                let r = c.words()?;
                c.done()?;
                scanout_frame(&mut self.scanout, |output| {
                    output.present087(&self.gpu, &self.resources, r)
                })?;
                Ok(Reply::Empty)
            }
            _ => Err("resident presentation requires scanout".into()),
        }
    }
}
