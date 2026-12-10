//! Opt-in attribution for ClassicToolbarProbe. Input is only the IWM2/20 draw
//! records from the completed submission; no texture, AHB or display is read.

/// Values from the negotiated peer and the FRAME actually sent for this AHB.
/// Crop/destination are half-open LTRB, unlike the op20 XYWH rectangles.
#[derive(Clone, Copy)]
pub(crate) struct CompletedFrame {
    pub generation: u64,
    pub frame: u64,
    pub buffer: [u32; 2],
    pub canvas: [u32; 2],
    pub crop: [u32; 4],
    pub destination: [u32; 4],
}

impl CompletedFrame {
    pub(crate) fn full_viewport(&self) -> bool {
        let [w, h] = self.buffer;
        let [cw, ch] = self.canvas;
        (240..h).contains(&w)
            && h <= 4096
            && (1..=4096).contains(&cw)
            && (1..=4096).contains(&ch)
            && self.crop == [0, 0, w, h]
            && self.destination == [0, 0, cw, ch]
            && u64::from(w) * u64::from(ch) == u64::from(h) * u64::from(cw)
    }
}

pub(crate) struct ClassicRun {
    run: String,
    generation: u64,
    last_frame: u64,
    last_content: u16,
}

impl ClassicRun {
    /// Arm once for the controlled guest's authenticated IWC1 READY. `device`
    /// is Gpu.identity from Vulkan, never an environment/command-line override.
    pub(crate) fn from_env(device: &str, ready_generation: u64) -> Option<Self> {
        let run = std::env::var("IOSWINE_TIMING_RUN").ok()?;
        Self::new(&run, device, ready_generation)
    }

    fn new(run: &str, device: &str, generation: u64) -> Option<Self> {
        let device = device.to_ascii_lowercase();
        if !(1..=16).contains(&run.len())
            || !run.bytes().all(|b| b.is_ascii_alphanumeric() || b == b'-')
            || generation == 0
            || !device.contains("adreno")
            || !device.contains(" | 5143:")
            || !device.contains(" vulkan ")
            || ["llvmpipe", "lavapipe", "swiftshader", "cpu", "software"]
                .iter()
                .any(|s| device.contains(s))
        {
            return None;
        }
        Some(Self {
            run: run.to_owned(),
            generation,
            last_frame: 0,
            last_content: 0,
        })
    }

    /// Only after successful op20 parsing, recording, IWC1 FRAME/handle send
    /// and completion of the Vulkan fence for *that same slot and submission*.
    /// `painted_foreground` returns the source extent of the live image with
    /// that ID following an actual backdrop plan in the frame just rendered.
    pub(crate) fn completed(
        &mut self,
        body: &[u8],
        target: CompletedFrame,
        painted_foreground: impl FnOnce(u32) -> Option<[u32; 2]>,
    ) -> Option<String> {
        if target.generation == 0 || target.generation != self.generation {
            self.generation = 0; // Never reuse a run across replaced surfaces.
            return None;
        }
        if target.frame <= self.last_frame {
            return None;
        }
        // Even a non-matching scene consumes its real hardware frame number.
        self.last_frame = target.frame;
        if !target.full_viewport() {
            return None;
        }
        let seq = classic_scene(body, target.buffer, painted_foreground)?;
        if seq <= self.last_content {
            return None;
        }
        self.last_content = seq;
        Some(format!(
            "IWGPU/{}/{:016x}/{}/{seq}/{seq}",
            self.run, self.generation, target.frame
        ))
    }
}

type Rect = [f32; 4];
const RECORD: usize = 100; // IWLayerDraw in gpu/metal-plugin/layer_scene.h
const SOLID: u32 = 1;
const TEXTURE: u32 = 2;
const GAUSSIAN_SATURATE: u32 = 4;
const BLACK: [f32; 3] = [0.; 3];
const WHITE: [f32; 3] = [1.; 3];
const RED: [f32; 3] = [0.96, 0.20, 0.04];
const BLUE: [f32; 3] = [0.04, 0.20, 0.96];

fn word(bytes: &[u8], i: usize) -> u32 {
    u32::from_le_bytes(bytes[4 * i..4 * i + 4].try_into().unwrap())
}

fn same_rect(a: Rect, b: Rect) -> bool {
    // Allow floating-point CGRect -> f32 conversion, well below the smallest
    // supported adjacent stripe phase (240/256 px). No guessed viewport fit.
    a.iter().zip(b).all(|(a, b)| (a - b).abs() <= 1. / 64.)
}

fn uncropped(dst: Rect, clip: Rect, size: [f32; 2]) -> bool {
    (0..2).all(|axis| {
        let low = dst[axis].max(0.);
        let high = (dst[axis] + dst[axis + 2]).min(size[axis]);
        // Match Packet::parse's half-open Vulkan scissor at pixel centers.
        let edge = |v: f32| (v - 0.5).ceil();
        low < high
            && edge(clip[axis]) <= edge(low)
            && edge(clip[axis] + clip[axis + 2]) >= edge(high)
    })
}

struct Draw {
    kind: u32,
    texture: u32,
    dst: Rect,
    clip: Rect,
    rgba: [f32; 4],
    opacity: f32,
    sigma: f32,
}

impl Draw {
    // Deliberately narrower than the renderer: only the canonical rectangle,
    // source colors and full texture UVs emitted by the CA scene producer.
    fn read(record: &[u8], size: [f32; 2]) -> Option<Self> {
        let scalar = |i| f32::from_bits(word(record, i));
        let rect = |i: usize| std::array::from_fn(|n| scalar(i + n));
        let (kind, texture) = (word(record, 0), word(record, 1));
        let (dst, clip, mask, uv, rgba) = (rect(2), rect(6), rect(10), rect(14), rect(18));
        let (opacity, corner, sigma) = (scalar(22), scalar(23), scalar(24));
        if ![dst, clip].iter().flatten().all(|v| v.abs() <= 16_777_216.)
            || ![dst, clip].iter().all(|r| r[2] > 0. && r[3] > 0.)
            // The one expected UILabel image is clipped to its exact point
            // bounds (checked below), even when its backing rounds up a texel.
            || (kind != TEXTURE && !uncropped(dst, clip, size))
            || corner != 0.
            || mask != [0.; 4]
            || !(opacity > 0. && opacity <= 1.)
        {
            return None;
        }
        let supported = match kind {
            SOLID => {
                texture == 0
                    && sigma == 0.
                    && uv == [0.; 4]
                    && rgba.iter().all(|v| (0.0..=1.).contains(v))
                    && rgba[3] > 0.
            }
            TEXTURE => texture != 0 && sigma == 0. && rgba == [0.; 4] && uv == [0., 0., 1., 1.],
            GAUSSIAN_SATURATE => {
                texture == 0
                    && uv == [0.; 4]
                    && rgba == [1.8, 0., 0., 0.]
                    && (1.0..=128.).contains(&sigma)
            }
            _ => false,
        };
        supported.then_some(Self {
            kind,
            texture,
            dst,
            clip,
            rgba,
            opacity,
            sigma,
        })
    }

    fn solid(&self, rgb: [f32; 3]) -> bool {
        self.kind == SOLID
            && self.opacity == 1.
            && self.rgba[3] == 1.
            && self.rgba[..3]
                .iter()
                .zip(rgb)
                .all(|(a, b)| (a - b).abs() <= 1. / 255.)
    }

    fn light_tint(&self, bar: Rect) -> bool {
        self.kind == SOLID
            && same_rect(self.dst, bar)
            && self.rgba[..3].iter().all(|v| *v >= 0.9)
            && self.rgba[3] * self.opacity <= 0.75
    }
}

fn barcode(records: &[u8], size: [f32; 2]) -> Option<(u16, f32)> {
    let [w, h] = size;
    let mut bits = 0u32;
    let mut padding = 0.;
    for (i, record) in records.chunks_exact(RECORD).enumerate() {
        let cell = Draw::read(record, size)?;
        if i == 0 {
            // Both cells and stripes add exactly .25 guest points; the CA
            // stream's common scale is >0 and <=8. Infer only this overdraw.
            padding = cell.dst[2] - 0.04 * w;
            if !(padding > 0. && padding <= 2. + 1. / 64.) {
                return None;
            }
        }
        let expected = [
            (0.10 + 0.04 * i as f32) * w,
            0.72 * h,
            0.04 * w + padding,
            0.045 * h,
        ];
        if !same_rect(cell.dst, expected) {
            return None;
        }
        let black = cell.solid(BLACK);
        if !black && !cell.solid(WHITE) {
            return None;
        }
        bits = (bits << 1) | u32::from(black);
    }
    let seq = (bits >> 2) as u16;
    (bits >> 18 == 0b10 && bits & 3 == 0b01 && seq != 0).then_some((seq, padding))
}

fn classic_scene(
    body: &[u8],
    buffer: [u32; 2],
    painted_foreground: impl FnOnce(u32) -> Option<[u32; 2]>,
) -> Option<u16> {
    let (header, records) = body.split_first_chunk::<20>()?;
    let count = word(header, 2) as usize;
    if [word(header, 0), word(header, 1)] != buffer
        || word(header, 3) != 1
        || !(20..=2048).contains(&count)
        || records.len() != count * RECORD
    {
        return None;
    }
    // Header word 4 is the CA submission serial. It has no content identity.
    let size = buffer.map(|n| n as f32);
    let [w, h] = size;
    let (under, cells) = records.split_at((count - 20) * RECORD);
    let (seq, padding) = barcode(cells, size)?;
    // Only the observed 360x800-point layout is identified. Its render scale
    // is independently encoded in the .25-point cell/stripe overdraw.
    let scale = padding * 4.;
    if (360. * scale - w).abs() > 1. / 64. || (800. * scale - h).abs() > 1. / 64. {
        return None;
    }
    let mut draws = under.rchunks_exact(RECORD);
    let mut pop_draw = || Draw::read(draws.next()?, size);

    // Work downwards from the topmost cells. Unknown later layers cannot
    // cover the barcode, label, blur or stripe controls and still get a receipt.
    let label = [0.44 * w, 0.462 * h, 0.12 * w, 0.07 * h];
    let image = pop_draw()?;
    if image.kind != TEXTURE || image.opacity != 1. || !same_rect(image.clip, label) {
        return None;
    }
    // At 360×800 points the label is 43.2×56 pt. Use the actual post-blur
    // texture, not the output scale: UIKit may rasterize at a different scale.
    let texels = painted_foreground(image.texture)?;
    let backing_scale = match texels {
        [43, 56] => 1.,
        [86, 112] => 2.,
        [130, 168] => 3.,
        [173, 224] => 4.,
        _ => return None,
    };
    let [iw, ih] = texels.map(|n| n as f32 / backing_scale * scale);
    let left_aligned = [label[0], label[1] + (label[3] - ih) / 2., iw, ih];
    if !same_rect(image.dst, left_aligned) {
        return None;
    }
    let preceding = pop_draw()?;
    let canvas = [0., 0., w, h];
    let bar = [0., 0.45 * h, w, 0.10 * h];
    // On 23G90 the label has one backing-image draw directly over the bar
    // tint. Its white background is not a separate op20 solid. The earlier
    // controls explicitly paint a white label rectangle; keep that full
    // sequence distinct rather than making an expected draw optional.
    let native_label = !(preceding.solid(WHITE) && same_rect(preceding.dst, label));
    let blur = if native_label {
        if preceding.kind != SOLID
            || preceding.rgba != [1., 1., 1., 0.3]
            || preceding.opacity != 1.
            || !same_rect(preceding.dst, bar)
            || !same_rect(preceding.clip, canvas)
        {
            return None;
        }
        pop_draw()?
    } else {
        let under_label = pop_draw()?;
        if under_label.light_tint(bar) {
            pop_draw()?
        } else {
            under_label
        }
    };
    // 23G90's classic light material is gaussianBlur(30 points), then
    // colorSaturate(1.8). A plain Gaussian (kind 3) drops the second
    // stage. The cells' .25-point overlap independently gives the pixel scale.
    if blur.kind != GAUSSIAN_SATURATE
        || blur.opacity != 1.
        || !same_rect(blur.dst, bar)
        || (blur.sigma - 30. * scale).abs() > 1. / 64.
    {
        return None;
    }

    let unit = w / 8.;
    let phase = f32::from(seq % 64) / 32.;
    for i in (0..10).rev() {
        let x = (i as f32 - 2. + phase) * unit;
        // CA omits geometrically offscreen nodes.
        if x >= w || x + unit + padding <= 0. {
            continue;
        }
        let stripe = pop_draw()?;
        if !stripe.solid(if i % 2 == 0 { RED } else { BLUE })
            || !same_rect(stripe.dst, [x, 0., unit + padding, h])
        {
            return None;
        }
    }
    // The native stream starts with the first visible stripe. Only controls
    // with an explicit label solid can have the fully repainted root below it.
    if native_label && draws.len() != 0 {
        return None;
    }
    if !draws
        .all(|r| Draw::read(r, size).is_some_and(|d| d.kind == SOLID && same_rect(d.dst, canvas)))
    {
        return None;
    }
    Some(seq)
}

#[cfg(test)]
#[path = "scene_identity/tests.rs"]
mod tests;
