//! IWM2/20: paint real retained UIKit layer contents in the producer's order.
use super::*;
use crate::Cursor;
pub(super) use ioswine_backdrop::scene::{Canvas, Frame, Painter};
use ioswine_backdrop::{
    scene::{Paint, Quad},
    BackdropMaterial, Layer, Plan, State, Texture, MAX_SATURATION, MAX_SIGMA,
};

pub struct Packet {
    pub frame: Frame,
    pub output: u32,
    pub serial: u32,
}

fn ltrb(r: [f32; 4]) -> [f32; 4] {
    [r[0], r[1], r[0] + r[2], r[1] + r[3]]
}
fn valid_rect(r: [f32; 4]) -> bool {
    r.iter().all(|v| v.abs() <= 16_777_216.) && r[2] >= 0. && r[3] >= 0.
}
fn intersect(a: [f32; 4], b: [f32; 4]) -> [f32; 4] {
    [
        a[0].max(b[0]),
        a[1].max(b[1]),
        a[2].min(b[2]),
        a[3].min(b[3]),
    ]
}
fn scissor(bounds: [f32; 4], extent: vk::Extent2D) -> Option<vk::Rect2D> {
    // Half-open pixel-center rule even for scrolling/fractional and negative bounds.
    let [l, t, r, b] = intersect(bounds, [0., 0., extent.width as f32, extent.height as f32])
        .map(|x| (x - 0.5).ceil() as i32);
    (r > l && b > t).then(|| vk::Rect2D {
        offset: vk::Offset2D { x: l, y: t },
        extent: vk::Extent2D {
            width: (r - l) as u32,
            height: (b - t) as u32,
        },
    })
}
impl Packet {
    pub fn parse(
        mut c: Cursor,
        resources: &HashMap<u32, Resource>,
        matrices: &HashMap<u32, [f32; 20]>,
        materials: &HashMap<u32, BackdropMaterial>,
        mut paint: Vec<Paint>,
    ) -> Result<Self> {
        let (width, height, count, output, serial) =
            (c.u()?, c.u()?, c.u()? as usize, c.u()?, c.u()?);
        if !(1..=4096).contains(&width)
            || !(1..=4096).contains(&height)
            || count > 2048
            || output > 1
            || c.0.len() != count * 100
        {
            return Err("invalid layer scene header/length".into());
        }
        let extent = vk::Extent2D { width, height };
        debug_assert!(paint.is_empty());
        paint.try_reserve(count)?;
        let mut clips: [Option<vk::Rect2D>; 4] = [None; 4];
        let mut depth = 0usize;
        for _ in 0..count {
            let (kind, id) = (c.u()?, c.u()?);
            let dst = c.floats()?;
            let clip = c.floats()?;
            let mask = c.floats()?;
            let uv = c.floats()?;
            let rgba: [f32; 4] = c.floats()?;
            let [opacity, radius, sigma] = c.floats::<3>()?;
            let turned_uv = matches!(kind, 2 | 5 | 7)
                && uv[2] <= 0.
                && uv[3] <= 0.
                && valid_rect([uv[0], uv[1], -uv[2], -uv[3]]);
            if ![dst, clip, mask].into_iter().all(valid_rect)
                || !(valid_rect(uv) || turned_uv)
                || !(0.0..=1.).contains(&opacity)
                || !(0.0..=16_777_216.).contains(&radius)
                || !(0.0..=MAX_SIGMA).contains(&sigma)
            {
                return Err("invalid layer rectangle, opacity, color or filter".into());
            }
            if kind == 8 {
                if id != 0
                    || [dst, clip, mask, uv, rgba] != [[0.; 4]; 5]
                    || opacity != 1.
                    || radius != 0.
                    || sigma != 0.
                {
                    return Err("invalid clip end".into());
                }
                depth = depth.checked_sub(1).ok_or("unmatched clip end")?;
                if clips[depth].take().is_some() {
                    paint.push(Paint::EndClip);
                }
                continue;
            }
            let area = scissor(intersect(ltrb(dst), ltrb(clip)), extent);
            if let (Some(inner), Some(outer)) = (area, clips[..depth].last()) {
                if !outer.is_some_and(|p| {
                    inner.offset.x >= p.offset.x
                        && inner.offset.y >= p.offset.y
                        && inner.offset.x as u32 + inner.extent.width
                            <= p.offset.x as u32 + p.extent.width
                        && inner.offset.y as u32 + inner.extent.height
                            <= p.offset.y as u32 + p.extent.height
                }) {
                    return Err("subtree paint outside clip".into());
                }
            }
            if kind == 7 {
                if depth == clips.len()
                    || mask != [0.; 4]
                    || (uv != [0., 0., 1., 1.] && uv != [1., 1., -1., -1.])
                    || rgba != [0.; 4]
                    || sigma != 0.
                    || radius != 0.
                    || dst[2] == 0.
                    || dst[3] == 0.
                {
                    return Err("invalid clip group".into());
                }
                let Some(Sampled::Image(view, _)) = resources.get(&id).map(|r| &r.object) else {
                    return Err("missing clip coverage texture".into());
                };
                if let Some(area) = area {
                    paint.push(Paint::BeginClip(
                        area,
                        Quad {
                            dst,
                            mask,
                            uv,
                            rgba,
                            opacity,
                            radius,
                        },
                        id,
                        *view,
                    ));
                }
                clips[depth] = area;
                depth += 1;
                continue;
            }
            // Kind 5 reuses rgba as [matrix_handle, mode, 0, 0] with sigma=0: mode 1
            // (inputBackdropAware) mixes M(backdrop) in by coverage, mode 2
            // (scene-vibrant-over-v1) composites it source-over.
            let matrix = if kind == 5 {
                let handle = rgba[0];
                if !(1.0..=16_777_216.).contains(&handle)
                    || handle.fract() != 0.
                    || (rgba[1] != 1. && rgba[1] != 2.)
                    || rgba[2..] != [0., 0.]
                    || sigma != 0.
                {
                    return Err(
                        "invalid vibrant matrix handle, backdrop mode or reserved field".into(),
                    );
                }
                Some(
                    *matrices
                        .get(&(handle as u32))
                        .ok_or("missing vibrant matrix")?,
                )
            } else {
                None
            };
            // Kind 6 reuses rgba as [material_handle, 0, 0, 0] with texture=0 and uv=0.
            let material = if kind == 6 {
                let handle = rgba[0];
                if uv != [0.; 4]
                    || !(1.0..=16_777_216.).contains(&handle)
                    || handle.fract() != 0.
                    || rgba[1..] != [0.; 3]
                {
                    return Err("invalid backdrop material handle, uv or reserved field".into());
                }
                Some(
                    *materials
                        .get(&(handle as u32))
                        .ok_or("missing backdrop material")?,
                )
            } else {
                None
            };
            // Kind 4 reuses the first color word for inputAmount. It is not an
            // RGBA color: values >1 increase saturation. Old records retain their ABI.
            let saturation = if kind == 4 {
                if !(0.0..=MAX_SATURATION).contains(&rgba[0]) || rgba[1..] != [0.; 3] {
                    return Err("invalid Gaussian + colorSaturate parameters".into());
                }
                rgba[0]
            } else {
                if kind == 9 {
                    // Affine image: rgba = two pixel edge vectors of the textured
                    // parallelogram whose uv-origin corner is mask.xy.
                    let det = rgba[0] * rgba[3] - rgba[1] * rgba[2];
                    if !rgba.iter().all(|v| v.abs() <= 16_777_216.)
                        || !(det.abs() >= 1e-3)
                        || mask[2..] != [0.; 2]
                        || radius != 0.
                        || sigma != 0.
                    {
                        return Err("invalid affine image parameters".into());
                    }
                } else if matrix.is_none()
                    && material.is_none()
                    && !rgba.iter().all(|v| (0.0..=1.).contains(v))
                {
                    return Err("invalid layer color".into());
                }
                1.0
            };
            let texture = match (kind, id) {
                (2 | 5 | 9, id) if id != 0 => match resources.get(&id).map(|r| &r.object) {
                    Some(Sampled::Image(view, _)) => Some(*view),
                    _ => return Err("missing layer texture".into()),
                },
                (1, 0) => None,
                (3, 0) if rgba == [0.; 4] => None,
                (4 | 6, 0) => None,
                _ => return Err("invalid scene operation/texture handle".into()),
            };
            let Some(area) = area else {
                continue;
            };
            if opacity == 0. {
                continue;
            }
            if kind == 3 || kind == 4 || kind == 6 {
                // Mask and destination can differ: e.g. an effect inside a rounded ancestor.
                // The mask controls coverage, dst∩clip gates output, and neither clips input.
                let layer = Layer {
                    bounds: ltrb(if radius > 0. { mask } else { dst }),
                    clip: area,
                    sigma,
                    corner_radius: radius,
                    tint: [0.; 4], // classic material color is a separate SOLID record
                    opacity,
                };
                let plan = match material {
                    Some(mat) => Plan::with_backdrop_material(extent, layer, mat)?,
                    None => Plan::with_saturation(extent, layer, saturation)?,
                };
                if let Some(plan) = plan {
                    paint.push(Paint::Backdrop(plan));
                }
            } else {
                // image.frag selects the affine mapping by a negative radius.
                let radius = if kind == 9 { -1. } else { radius };
                let quad = Quad {
                    dst,
                    mask,
                    uv,
                    rgba,
                    opacity,
                    radius,
                };
                paint.push(match (texture, matrix) {
                    (Some(view), Some(matrix)) => Paint::VibrantMask(area, quad, id, view, matrix),
                    (Some(view), None) => Paint::Image(area, quad, id, view),
                    _ => Paint::Solid(area, quad),
                });
            }
        }
        if depth != 0 {
            return Err("unterminated clip group".into());
        }
        Ok(Self {
            frame: Frame { extent, paint },
            output,
            serial,
        })
    }
}

// Readback and AHB use the same RGBA8 painters/pipelines, even for systems without native
// BGRA renderable buffers. Only the explicit readback output converts rows to BGRA.
const RGBA: vk::Format = vk::Format::R8G8B8A8_UNORM;
// Only used by --ahb-scene-headless: verify the *received* gralloc allocation against
// the same production compositor's explicit offscreen output. No fixtures in op20.
#[cfg(target_os = "android")]
pub(super) fn headless_fixture(
    g: &Gpu,
    resources: &mut HashMap<u32, Resource>,
    index: u32,
) -> Result<Packet> {
    let extent = vk::Extent2D {
        width: 64,
        height: 64,
    };
    let full = vk::Rect2D::default().extent(extent);
    if !resources.contains_key(&1) {
        let pixels = (0..64 * 64)
            .flat_map(|i| {
                if ((i % 64) / 4 + (i / 64) / 4) % 2 == 0 {
                    [220, 80, 10, 255]
                } else {
                    [25, 170, 225, 255]
                }
            })
            .collect::<Vec<_>>();
        resources.insert(1, g.texture(80, 64, 64, &pixels)?);
    }
    let Sampled::Image(view, _) = resources[&1].object else {
        return Err("test texture unavailable".into());
    };
    let image = Quad {
        dst: [0., 0., 64., 64.],
        mask: [0.; 4],
        uv: [0., index as f32 / 16., 1., 0.75],
        rgba: [0.; 4],
        opacity: 1.,
        radius: 0.,
    };
    let blur = Plan::new(
        extent,
        Layer {
            bounds: [8., 12., 54., 56.],
            clip: full,
            corner_radius: 6.,
            sigma: 3.,
            tint: [0.; 4],
            opacity: 1.,
        },
    )?
    .unwrap();
    let ink = Quad {
        rgba: [0.13, 0.84, 0.42, 1.],
        ..image
    };
    let foreground = vk::Rect2D {
        offset: vk::Offset2D { x: 27, y: 18 },
        extent: vk::Extent2D {
            width: 2,
            height: 28,
        },
    };
    Ok(Packet {
        frame: Frame {
            extent,
            paint: vec![
                Paint::Image(full, image, 1, view),
                Paint::Backdrop(blur),
                Paint::Solid(foreground, ink),
            ],
        },
        output: 1,
        serial: index + 1,
    })
}
pub struct Scene {
    pub(crate) painter: Painter,
    offscreen: Option<Offscreen>,
    submissions: u64,
    pub(crate) trace: bool,
}
struct Offscreen {
    canvas: Canvas,
    tex: Texture,
    output: Buffer,
    cmd: vk::CommandBuffer,
    fence: vk::Fence,
    _scope: Scope,
}
impl Scene {
    pub fn new(g: &Gpu) -> Result<Self> {
        if !g.scene_capable {
            return Err("layer scene requires a graphics+compute queue and RGBA8 support".into());
        }
        Ok(Self {
            painter: unsafe { pipeline_cache::painter(g, RGBA)? },
            offscreen: None,
            submissions: 0,
            trace: std::env::var_os("IOSWINE_CA_SCENE_TRACE").as_deref() == Some("1".as_ref()),
        })
    }
    pub fn log_submission(&mut self, readback: bool) -> bool {
        self.submissions = self.submissions.wrapping_add(1);
        self.trace || readback || self.submissions == 1 || self.submissions % 60 == 0
    }
    /// Hashing a full readback (10 MB at 1080x2400) costs milliseconds per frame;
    /// only fingerprint pixels on the sampled cadence or with scene tracing.
    pub fn hash_pixels(&self) -> bool {
        self.trace || self.submissions == 1 || self.submissions % 60 == 0
    }
    pub fn prepare(&mut self, frame: &Frame) -> Result<()> {
        Ok(unsafe { self.painter.prepare(frame) }?)
    }
    pub fn release(&mut self, id: u32) -> Result<()> {
        Ok(unsafe { self.painter.release(id) }?)
    }
    pub fn readback(&mut self, g: &Gpu, frame: &Frame) -> Result<Vec<u8>> {
        unsafe {
            let d = &g.device;
            let area = vk::Rect2D::default().extent(frame.extent);
            let extent = vk::Extent3D {
                width: frame.extent.width,
                height: frame.extent.height,
                depth: 1,
            };
            if !self.offscreen.as_ref().is_some_and(|o| o.tex.area == area) {
                let mut s = Scope::new(d);
                let (image, view) = g.image(
                    &mut s,
                    extent,
                    RGBA,
                    vk::ImageUsageFlags::COLOR_ATTACHMENT
                        | vk::ImageUsageFlags::SAMPLED
                        | vk::ImageUsageFlags::TRANSFER_SRC,
                )?;
                let tex = Texture { image, view, area };
                let canvas = Canvas::new_rgba_transfer(&self.painter, tex)?;
                let output = g.buffer(
                    &mut s,
                    vk::BufferUsageFlags::TRANSFER_DST,
                    (extent.width * extent.height * 4) as usize,
                    None,
                )?;
                let cmd = g.command_buffer(&mut s)?;
                let fence = d.create_fence(&vk::FenceCreateInfo::default(), None)?;
                s.own(move |d| d.destroy_fence(fence, None));
                self.offscreen = Some(Offscreen {
                    canvas,
                    tex,
                    output,
                    cmd,
                    fence,
                    _scope: s,
                });
            }
            let slot = self.offscreen.as_mut().unwrap();
            let cmd = slot.cmd;
            d.reset_command_buffer(cmd, vk::CommandBufferResetFlags::empty())?;
            d.begin_command_buffer(
                cmd,
                &vk::CommandBufferBeginInfo::default()
                    .flags(vk::CommandBufferUsageFlags::ONE_TIME_SUBMIT),
            )?;
            g.record_uploads(cmd)?;
            ioswine_backdrop::transition(
                d,
                cmd,
                slot.tex.image,
                State {
                    layout: U,
                    stage: vk::PipelineStageFlags::TOP_OF_PIPE,
                    access: vk::AccessFlags::empty(),
                },
                State::color(),
            );
            slot.canvas.record(&self.painter, cmd, frame)?;
            ioswine_backdrop::transition(
                d,
                cmd,
                slot.tex.image,
                State::color(),
                State {
                    layout: SRC,
                    stage: vk::PipelineStageFlags::TRANSFER,
                    access: vk::AccessFlags::TRANSFER_READ,
                },
            );
            d.cmd_copy_image_to_buffer(
                cmd,
                slot.tex.image,
                SRC,
                slot.output.h,
                &[color_copy(extent)],
            );
            d.cmd_pipeline_barrier(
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
            d.end_command_buffer(cmd)?;
            d.reset_fences(&[slot.fence])?;
            d.queue_submit(
                g.queue,
                &[vk::SubmitInfo::default().command_buffers(&[cmd])],
                slot.fence,
            )?;
            let mut flight = Scope::new(d);
            g.submitted_uploads(&mut flight);
            d.wait_for_fences(&[slot.fence], true, u64::MAX)?;
            g.read_buffer_bgra(slot.output)
        }
    }
}
