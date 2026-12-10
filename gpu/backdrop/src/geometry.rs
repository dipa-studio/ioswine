// SPDX-License-Identifier: MIT
use crate::{Error, Result};
use ash::vk;

/// Physical pixels; includes the observed 30 UIKit points at @3 and @4.
pub const MAX_SIGMA: f32 = 128.0;
pub const MAX_SATURATION: f32 = 4.0;
pub const MAX_LUMA_VALUE: f32 = 4.0;
pub const MAT_LUMA_CURVE: u32 = 1 << 0;
pub const MAT_SATURATE: u32 = 1 << 1;
pub const MAT_BRIGHTNESS: u32 = 1 << 2;

#[derive(Clone, Copy, Debug, PartialEq)]
pub struct BackdropMaterial {
    pub(crate) flags: u32,
    pub(crate) luma_coeff: [f32; 4],
    pub(crate) luma_amount: f32,
    pub(crate) saturation: f32,
    pub(crate) brightness: f32,
}

impl BackdropMaterial {
    pub fn new(
        flags: u32,
        luma_values: [f32; 4],
        luma_amount: f32,
        saturation: f32,
        brightness: f32,
    ) -> Result<Self> {
        let allowed = MAT_LUMA_CURVE | MAT_SATURATE | MAT_BRIGHTNESS;
        if flags == 0 || (flags & !allowed) != 0 {
            return Err(Error::Input("invalid backdrop material flags"));
        }
        let luma_coeff = if flags & MAT_LUMA_CURVE != 0 {
            if !luma_values
                .iter()
                .all(|v| (-MAX_LUMA_VALUE..=MAX_LUMA_VALUE).contains(v))
                || !(0.0..=1.0).contains(&luma_amount)
            {
                return Err(Error::Input("invalid luminanceCurveMap parameters"));
            }
            let [v0, v1, v2, v3] = luma_values.map(f64::from);
            let coeff = [
                (3.0 * (v1 - v2) + (v3 - v0)) as f32,
                (3.0 * (v0 - 2.0 * v1 + v2)) as f32,
                (3.0 * (v1 - v0)) as f32,
                v0 as f32,
            ];
            if !coeff.iter().all(|v| v.is_finite()) {
                return Err(Error::Input("nonfinite luminanceCurveMap coefficients"));
            }
            coeff
        } else {
            if luma_values != [0.0; 4] || luma_amount != 0.0 {
                return Err(Error::Input("non-canonical unused luminanceCurveMap fields"));
            }
            [0.0; 4]
        };
        if flags & MAT_SATURATE != 0 {
            if !(0.0..=MAX_SATURATION).contains(&saturation) {
                return Err(Error::Input("invalid colorSaturate amount"));
            }
        } else if saturation != 1.0 {
            return Err(Error::Input("non-canonical unused colorSaturate amount"));
        }
        if flags & MAT_BRIGHTNESS != 0 {
            if !(-1.0..=1.0).contains(&brightness) {
                return Err(Error::Input("invalid colorBrightness amount"));
            }
        } else if brightness != 0.0 {
            return Err(Error::Input("non-canonical unused colorBrightness amount"));
        }
        Ok(Self {
            flags,
            luma_coeff,
            luma_amount,
            saturation,
            brightness,
        })
    }

    pub fn is_identity(&self) -> bool {
        (self.flags & MAT_LUMA_CURVE == 0 || self.luma_amount == 0.0)
            && (self.flags & MAT_SATURATE == 0 || self.saturation == 1.0)
            && (self.flags & MAT_BRIGHTNESS == 0 || self.brightness == 0.0)
    }
}

#[derive(Clone, Copy)]
pub struct Layer {
    pub bounds: [f32; 4], // screen-space left, top, right, bottom
    pub clip: vk::Rect2D,
    pub sigma: f32,
    pub corner_radius: f32,
    pub tint: [f32; 4], // premultiplied RGBA
    pub opacity: f32,
}

pub struct Plan {
    pub(crate) canvas: vk::Extent2D,
    pub(crate) layer: Layer,
    pub(crate) saturation: f32,
    pub(crate) pre_material: Option<BackdropMaterial>,
    pub(crate) draw: vk::Rect2D,
    crop: vk::Rect2D,
    pub(crate) step: i32,
    pub(crate) kernel: Kernel,
}

#[repr(C)]
#[derive(Clone, Copy)]
pub(crate) struct Kernel {
    pub size: [i32; 2],
    pub axis: [i32; 2],
    pub taps: [[f32; 2]; 12], // pair of adjacent Gaussian samples in one linear texture fetch
    pub count: i32,
    pub center: f32,
    pub origin: [i32; 2], // first output texel of this dispatch in the scratch image
}
const _: () = assert!(std::mem::size_of::<Kernel>() == 128);

impl Plan {
    /// `None` is a clipped, empty, transparent or identity operation. Errors reject invalid geometry
    /// instead of accidentally dispatching against an undersized scratch or crop.
    pub fn new(canvas: vk::Extent2D, layer: Layer) -> Result<Option<Self>> {
        Self::with_saturation(canvas, layer, 1.0)
    }

    /// Gaussian followed by a color-saturation matrix, before tint and coverage.
    /// Zero sigma still permits a color-only filter. A neutral identity emits no work.
    pub fn with_saturation(
        canvas: vk::Extent2D,
        layer: Layer,
        saturation: f32,
    ) -> Result<Option<Self>> {
        Self::build(canvas, layer, saturation, None, blur_budget_enabled())
    }

    /// Pre-blur material chain (luminanceCurveMap -> colorSaturate -> colorBrightness)
    /// applied on unaveraged scene texels before downsampling and Gaussian blur.
    pub fn with_backdrop_material(
        canvas: vk::Extent2D,
        layer: Layer,
        material: BackdropMaterial,
    ) -> Result<Option<Self>> {
        Self::build(canvas, layer, 1.0, Some(material), blur_budget_enabled())
    }

    /// Explicit blur-budget control: when `blur_budget` is `true`, medium blurs with
    /// `sigma` in `[12.0, 16.0)` promote from `step = 4` to `step = 8` (4x fewer compute
    /// texels, keeping reduced `sigma >= 1.5`).
    pub fn with_blur_budget(
        canvas: vk::Extent2D,
        layer: Layer,
        saturation: f32,
        pre_material: Option<BackdropMaterial>,
        blur_budget: bool,
    ) -> Result<Option<Self>> {
        Self::build(canvas, layer, saturation, pre_material, blur_budget)
    }

    fn build(
        canvas: vk::Extent2D,
        mut layer: Layer,
        saturation: f32,
        pre_material: Option<BackdropMaterial>,
        blur_budget: bool,
    ) -> Result<Option<Self>> {
        if !(0.0..=MAX_SATURATION).contains(&saturation) {
            return Err(Error::Input("invalid color saturation amount"));
        }
        if canvas.width == 0 || canvas.height == 0 || canvas.width.max(canvas.height) > 1 << 23 {
            return Err(Error::Input("invalid canvas extent"));
        }
        // Keep half extents, centers and signed distances representable in pixel units.
        if !layer.bounds.iter().all(|v| v.abs() <= (1 << 23) as f32)
            || !layer.corner_radius.is_finite()
            || layer.corner_radius < 0.0
            || !(0.0..=MAX_SIGMA).contains(&layer.sigma)
            || !(0.0..=1.0).contains(&layer.opacity)
            || !(0.0..=1.0).contains(&layer.tint[3])
            || !layer.tint[..3]
                .iter()
                .all(|v| (0.0..=layer.tint[3]).contains(v))
        {
            return Err(Error::Input(
                "invalid bounds, radius, sigma, opacity or premultiplied tint",
            ));
        }
        let [l, t, r, b] = layer.bounds;
        let pre_material = pre_material.filter(|m| !m.is_identity());
        // Sampling and re-blending identity material can round an otherwise
        // untouched RGBA8 channel on mobile GPUs. The target already contains
        // this part of the scene, including when the source is a separate crop.
        if l >= r
            || t >= b
            || layer.opacity == 0.0
            || (layer.sigma == 0.0
                && layer.tint[3] == 0.0
                && saturation == 1.0
                && pre_material.is_none())
        {
            return Ok(None);
        }
        let clip = layer.clip;
        let x = (l.floor() as i64).max(0).max(clip.offset.x as i64);
        let y = (t.floor() as i64).max(0).max(clip.offset.y as i64);
        let right = (r.ceil() as i64)
            .min(canvas.width.into())
            .min(clip.offset.x as i64 + clip.extent.width as i64);
        let bottom = (b.ceil() as i64)
            .min(canvas.height.into())
            .min(clip.offset.y as i64 + clip.extent.height as i64);
        if x >= right || y >= bottom {
            return Ok(None);
        }
        layer.corner_radius = layer.corner_radius.min(0.5 * (r - l).min(b - t));

        // Globally anchored blocks keep the image stable as a bar scrolls across it.
        // Keep the reduced sigma <= 8 (12 pairs cover the complete ±3σ kernel).
        // Widen the downsample cell for large physical radii rather than clamping sigma.
        let step = step_for_sigma(layer.sigma, blur_budget);
        let sigma = layer.sigma as f64 / step as f64;
        let radius = (3.0 * sigma).ceil() as i32;
        let halo = (radius as i64 + 1) * step;
        let x0 = (x - halo).max(0) / step * step;
        let y0 = (y - halo).max(0) / step * step;
        let x1 = ((right + halo + step - 1) / step * step).min(canvas.width.into());
        let y1 = ((bottom + halo + step - 1) / step * step).min(canvas.height.into());
        let crop = rect(x0, y0, x1, y1);
        let mut kernel = Kernel {
            size: [
                crop.extent.width.div_ceil(step as u32) as i32,
                crop.extent.height.div_ceil(step as u32) as i32,
            ],
            axis: [1, 0],
            taps: [[0.; 2]; 12],
            count: 0,
            center: 1.0,
            origin: [0; 2],
        };
        let weight = |i: i32| (-(i * i) as f64 / (2.0 * sigma * sigma)).exp();
        let sum = 1.0 + 2.0 * (1..=radius).map(weight).sum::<f64>();
        kernel.center = (1.0 / sum) as f32;
        for i in (1..=radius).step_by(2) {
            let a = weight(i);
            let b = if i < radius { weight(i + 1) } else { 0.0 };
            if a + b == 0.0 {
                break;
            }
            kernel.taps[kernel.count as usize] =
                [(i as f64 + b / (a + b)) as f32, ((a + b) / sum) as f32];
            kernel.count += 1;
        }
        Ok(Some(Self {
            canvas,
            layer,
            saturation,
            pre_material,
            draw: rect(x, y, right, bottom),
            crop,
            step: step as i32,
            kernel,
        }))
    }
    pub fn source_rect(&self) -> vk::Rect2D {
        self.crop
    }
    pub fn work_extent(&self) -> vk::Extent2D {
        vk::Extent2D {
            width: self.kernel.size[0] as u32,
            height: self.kernel.size[1] as u32,
        }
    }
    pub fn draw_rect(&self) -> vk::Rect2D {
        self.draw
    }

    /// Only these reduced texels can contribute to the final, linearly sampled draw.
    /// Reduction and horizontal blur still supply the complete Gaussian source halo.
    pub(crate) fn final_sample_rect(&self) -> vk::Rect2D {
        let step = self.step as u32;
        let span = |offset: i32, pixels: u32, cells: i32| {
            let offset = offset as u32; // draw is contained in the canvas-aligned crop
            let first = (offset / step).saturating_sub(1);
            let end = ((offset + pixels).div_ceil(step) + 1).min(cells as u32);
            (first as i32, end - first)
        };
        let (x, width) = span(
            self.draw.offset.x - self.crop.offset.x,
            self.draw.extent.width,
            self.kernel.size[0],
        );
        let (y, height) = span(
            self.draw.offset.y - self.crop.offset.y,
            self.draw.extent.height,
            self.kernel.size[1],
        );
        vk::Rect2D {
            offset: vk::Offset2D { x, y },
            extent: vk::Extent2D { width, height },
        }
    }

    // Integer-aligned toolbar interiors replace every covered pixel, including alpha.
    // Fractional boundaries, opacity and rounded corners use the general two-draw path.
    pub(crate) fn replaces_draw_rect(&self) -> bool {
        let [l, t, r, b] = self.layer.bounds;
        let x = self.draw.offset.x as f32;
        let y = self.draw.offset.y as f32;
        self.layer.opacity == 1.0
            && self.layer.corner_radius == 0.0
            && x >= l
            && y >= t
            && x + self.draw.extent.width as f32 <= r
            && y + self.draw.extent.height as f32 <= b
    }
}

fn blur_budget_enabled() -> bool {
    static ENABLED: std::sync::OnceLock<bool> = std::sync::OnceLock::new();
    *ENABLED.get_or_init(|| {
        std::env::var_os("IOSWINE_BLUR_BUDGET").as_deref() == Some("1".as_ref())
    })
}

pub(crate) fn step_for_sigma(sigma: f32, blur_budget: bool) -> i64 {
    if sigma > 64.0 {
        16
    } else if sigma >= 16.0 || (blur_budget && sigma >= 12.0) {
        8
    } else if sigma >= 4.0 {
        4
    } else if sigma >= 2.0 {
        2
    } else {
        1
    }
}

fn rect(x: i64, y: i64, right: i64, bottom: i64) -> vk::Rect2D {
    vk::Rect2D {
        offset: vk::Offset2D {
            x: x as i32,
            y: y as i32,
        },
        extent: vk::Extent2D {
            width: (right - x) as u32,
            height: (bottom - y) as u32,
        },
    }
}

pub(crate) fn contains(outer: vk::Rect2D, inner: vk::Rect2D) -> bool {
    inner.offset.x >= outer.offset.x
        && inner.offset.y >= outer.offset.y
        && inner.offset.x as i64 + inner.extent.width as i64
            <= outer.offset.x as i64 + outer.extent.width as i64
        && inner.offset.y as i64 + inner.extent.height as i64
            <= outer.offset.y as i64 + outer.extent.height as i64
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn vertical_blur_covers_bilinear_footprint_after_clipping() {
        // Odd canvas extents, off-grid draw origin, tiny scissors and all step sizes.
        let canvas = vk::Extent2D { width: 319, height: 401 };
        for sigma in [0.75, 2.0, 5.0, 30.0, 120.0] {
            for clip in [rect(0, 0, 3, 5), rect(73, 118, 79, 143), rect(302, 388, 319, 401)] {
                let layer = Layer {
                    bounds: [-1.25, 0.25, 319.5, 401.25],
                    clip,
                    sigma,
                    corner_radius: 2.,
                    tint: [0.; 4],
                    opacity: 0.7,
                };
                let plan = Plan::new(canvas, layer).unwrap().unwrap();
                let output = plan.final_sample_rect();
                // material.frag samples at pixel centers, straddling coord - 0.5.
                let taps = |pixel: i32, origin: i32, size: i32| {
                    let coord = (f64::from(pixel - origin) + 0.5) / f64::from(plan.step) - 0.5;
                    [coord.floor(), coord.ceil()].map(|v| (v as i32).clamp(0, size - 1))
                };
                let xs = output.offset.x..output.offset.x + output.extent.width as i32;
                let ys = output.offset.y..output.offset.y + output.extent.height as i32;
                for x in clip.offset.x..clip.offset.x + clip.extent.width as i32 {
                    for tap in taps(x, plan.crop.offset.x, plan.kernel.size[0]) {
                        assert!(xs.contains(&tap));
                    }
                }
                for y in clip.offset.y..clip.offset.y + clip.extent.height as i32 {
                    for tap in taps(y, plan.crop.offset.y, plan.kernel.size[1]) {
                        assert!(ys.contains(&tap));
                    }
                }
            }
        }
    }

    #[test]
    fn center_toolbar_blur_keeps_source_halo_but_finishes_only_the_visible_band() {
        // Sigma 120 and this 320-pixel center band are from the captured @4 toolbar.
        let canvas = vk::Extent2D { width: 1440, height: 3200 };
        let layer = Layer {
            bounds: [0., 1440., 1440., 1760.],
            clip: vk::Rect2D::default().extent(canvas),
            sigma: 120.,
            corner_radius: 0.,
            tint: [0.; 4],
            opacity: 1.,
        };
        let plan = Plan::with_saturation(canvas, layer, 1.8).unwrap().unwrap();
        assert_eq!(plan.kernel.size, [90, 68]);
        assert!(plan.final_sample_rect() == rect(0, 23, 90, 45));
    }

    #[test]
    fn backdrop_material_horner_and_validation() {
        // Real Yattee 23G90 scrolled nav-bar values: [0.80, 0.90, 1.10, 0.825], amount=0.75, sat=1.1, bri=0.1.
        let yattee = BackdropMaterial::new(
            MAT_LUMA_CURVE | MAT_SATURATE | MAT_BRIGHTNESS,
            [0.80, 0.90, 1.10, 0.825],
            0.75,
            1.1,
            0.1,
        )
        .unwrap();
        assert!(!yattee.is_identity());
        let eval = |x: f64| {
            let [px, py, pz, pw] = yattee.luma_coeff.map(f64::from);
            (((px * x + py) * x + pz) * x + pw) as f32
        };
        assert!((eval(0.0) - 0.80).abs() < 1e-6);
        assert!((eval(0.5) - 0.953125).abs() < 1e-6);
        assert!((eval(1.0) - 0.825).abs() < 1e-6);

        // Boundary luma_values in [-4.0, 4.0] accepted; outside or non-finite rejected.
        assert!(BackdropMaterial::new(MAT_LUMA_CURVE, [-4.0, 0.0, 4.0, 1.5], 1.0, 1.0, 0.0).is_ok());
        assert!(BackdropMaterial::new(MAT_LUMA_CURVE, [-4.01, 0.0, 0.0, 0.0], 1.0, 1.0, 0.0).is_err());
        assert!(BackdropMaterial::new(MAT_LUMA_CURVE, [0.0, 0.0, 4.01, 0.0], 1.0, 1.0, 0.0).is_err());
        assert!(BackdropMaterial::new(MAT_LUMA_CURVE, [f32::NAN, 0.0, 0.0, 0.0], 1.0, 1.0, 0.0).is_err());
        assert!(BackdropMaterial::new(MAT_LUMA_CURVE, [f32::INFINITY, 0.0, 0.0, 0.0], 1.0, 1.0, 0.0).is_err());

        // Invalid flags and non-canonical unused fields rejected.
        assert!(BackdropMaterial::new(0, [0.0; 4], 0.0, 1.0, 0.0).is_err());
        assert!(BackdropMaterial::new(0x8, [0.0; 4], 0.0, 1.0, 0.0).is_err());
        assert!(BackdropMaterial::new(MAT_SATURATE, [0.1, 0.0, 0.0, 0.0], 0.0, 1.2, 0.0).is_err());
        assert!(BackdropMaterial::new(MAT_SATURATE, [0.0; 4], 0.1, 1.2, 0.0).is_err());
        assert!(BackdropMaterial::new(MAT_LUMA_CURVE, [0.0; 4], 0.5, 1.2, 0.0).is_err());
        assert!(BackdropMaterial::new(MAT_LUMA_CURVE, [0.0; 4], 0.5, 1.0, 0.1).is_err());
        assert!(BackdropMaterial::new(MAT_BRIGHTNESS, [0.0; 4], 0.0, 1.0, 1.01).is_err());
        assert!(BackdropMaterial::new(MAT_BRIGHTNESS, [0.0; 4], 0.0, 1.0, -1.01).is_err());
        assert!(BackdropMaterial::new(MAT_SATURATE, [0.0; 4], 0.0, 4.01, 0.0).is_err());
        assert!(BackdropMaterial::new(MAT_SATURATE, [0.0; 4], 0.0, -0.01, 0.0).is_err());

        // Identity material with sigma=0 emits None; with sigma>0 drops pre_material to fast blur.
        let ident = BackdropMaterial::new(
            MAT_LUMA_CURVE | MAT_SATURATE | MAT_BRIGHTNESS,
            [0.80, 0.90, 1.10, 0.825],
            0.0,
            1.0,
            0.0,
        )
        .unwrap();
        assert!(ident.is_identity());
        let canvas = vk::Extent2D {
            width: 100,
            height: 100,
        };
        let layer = Layer {
            bounds: [0.0, 0.0, 100.0, 50.0],
            clip: vk::Rect2D::default().extent(canvas),
            sigma: 0.0,
            corner_radius: 0.0,
            tint: [0.0; 4],
            opacity: 1.0,
        };
        assert!(Plan::with_backdrop_material(canvas, layer, ident).unwrap().is_none());
        let blur_only = Plan::with_backdrop_material(canvas, Layer { sigma: 10.0, ..layer }, ident)
            .unwrap()
            .unwrap();
        assert!(blur_only.pre_material.is_none());
        let active = Plan::with_backdrop_material(canvas, Layer { sigma: 67.5, ..layer }, yattee)
            .unwrap()
            .unwrap();
        assert_eq!(active.pre_material, Some(yattee));
        assert_eq!(active.saturation, 1.0);
        assert_eq!(active.step, 16);
    }

    #[test]
    fn blur_budget_promotes_sigma_12_to_16_to_step_8() {
        assert_eq!(step_for_sigma(11.9, false), 4);
        assert_eq!(step_for_sigma(11.9, true), 4);
        assert_eq!(step_for_sigma(12.0, false), 4);
        assert_eq!(step_for_sigma(12.0, true), 8);
        assert_eq!(step_for_sigma(15.9, false), 4);
        assert_eq!(step_for_sigma(15.9, true), 8);
        assert_eq!(step_for_sigma(16.0, false), 8);
        assert_eq!(step_for_sigma(16.0, true), 8);
        assert_eq!(step_for_sigma(64.0, true), 8);
        assert_eq!(step_for_sigma(65.0, true), 16);
    }
}
