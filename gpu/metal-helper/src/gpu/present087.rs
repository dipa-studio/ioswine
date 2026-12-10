use super::*;

// Used when gralloc accepts a color attachment but not a transfer destination.
// Exact framebuffer coordinates avoid filtering, premultiplication or a second flip.
const PRESENT:&[u8]=br#"#include <metal_stdlib>
using namespace metal;
vertex float4 screen(uint id [[vertex_id]]) {
    float2 xy=float2(float((id << 1) & 2),float(id & 2));
    return float4(xy*2.0-1.0,0.0,1.0);
}
fragment float4 copyPixel(float4 pos [[position]], texture2d<float,access::read> src [[texture(0)]]) {
    return src.read(uint2(pos.xy));
}"#;
impl Gpu {
    pub(super) fn present_pipeline(&self) -> Result<Pipeline> {
        use metal2vulkan::{metal::PixelFormat, pipeline::ColorAttachmentDescriptor};
        let key = crate::cache::key(&[PRESENT]);
        let lib = crate::Lib::source_cached(PRESENT, &self.cache, &key)?;
        let color = ColorAttachmentDescriptor::new(PixelFormat::BGRA8Unorm);
        let program = Program::compile(
            self,
            &lib,
            "screen",
            &lib,
            "copyPixel",
            &crate::wire087::single(color),
            [80, 0, 0, 1],
            &key,
        )?;
        self.pipeline(program, crate::wire087::single(color), key, None)
    }
}
pub(super) fn fullscreen(w: u32, h: u32) -> Draw<'static> {
    Draw {
        extended: None,
        pso: 1,
        primitive: 3,
        start: 0,
        count: 3,
        scissor: [0, 0, w, h],
        viewport: [0., 0., w as f32, h as f32, 0., 1.],
        bindings: Default::default(),
        textures: HashMap::from([(0, 1)]),
        samplers: Default::default(),
        blend_color: [0.; 4],
    }
}
#[cfg(test)]
#[test]
fn fullscreen_fallback_preserves_rgba_channel_order_alpha_and_rows() -> Result<()> {
    let g = Gpu::open()?;
    let pso = g.present_pipeline()?;
    let rgba = [17, 31, 57, 79, 101, 131, 151, 179];
    let image = g.texture(70, 1, 2, &rgba)?;
    let pass = Pass {
        w: 1,
        h: 2,
        load: 2,
        store: true,
        clear: [0.; 4],
        input: &[],
        draws: vec![fullscreen(1, 2)],
    };
    let bgra = g.render(
        &pass,
        &HashMap::from([(1, Rc::new(pso))]),
        &HashMap::from([(1, image)]),
    )?;
    assert_eq!(bgra, [57, 31, 17, 79, 151, 131, 101, 179]);
    Ok(())
}
