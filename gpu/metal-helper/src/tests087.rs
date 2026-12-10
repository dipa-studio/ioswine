use super::tests::test_session;
use super::*;
fn words(v: &[u32]) -> Vec<u8> {
    v.iter().flat_map(|x| x.to_le_bytes()).collect()
}
fn handle(s: &mut Session, op: u32, req: &[u8]) -> Result<u32> {
    Ok(u32::from_le_bytes(s.dispatch(op, req)?.try_into().unwrap()))
}
fn image(s: &mut Session, format: u32, samples: u32, usage: u32) -> Result<u32> {
    handle(s, 0x8701, &words(&[format, 8, 8, 1, 1, samples, usage, 2]))
}
fn pixels(s: &mut Session, id: u32) -> Result<Vec<u8>> {
    s.dispatch(0x8707, &words(&[id, 0, 0, 0, 0, 8, 8]))
}
fn pass(ids: [u32; 4], actions: [u32; 6], draws: &[Vec<u8>]) -> Vec<u8> {
    let mut b = words(&[8, 8]);
    for id in ids {
        b.extend(words(&[id, 0, 0]));
    }
    b.extend(words(&actions));
    b.extend(words(&[1f32.to_bits(), 0, 0, 1f32.to_bits()]));
    b.extend(1f64.to_le_bytes());
    b.extend(words(&[0, draws.len() as u32]));
    for d in draws {
        b.extend((d.len() as u32).to_le_bytes());
        b.extend(d);
    }
    b
}
const SOURCE: &[u8] = br#"#include <metal_stdlib>
using namespace metal;
struct V {float4 pos [[position]];};
vertex V vs(uint v [[vertex_id]], uint i [[instance_id]], constant float2 *xy [[buffer(0)]]) {
 V o; o.pos=float4(xy[v]+float2(float(i)-3.0,0.0),0.5,1.0);return o;
}
fragment float4 fs() {return float4(0.0,1.0,0.0,1.0);}"#;
fn pipeline(s: &mut Session, format: u32, depth: u32, stencil: u32, samples: u32) -> Result<u32> {
    pipeline_source(s, [format, depth, stencil, samples], SOURCE)
}
fn pipeline_source(
    s: &mut Session,
    [format, depth, stencil, samples]: [u32; 4],
    source: &[u8],
) -> Result<u32> {
    let lib = handle(s, 2, source)?;
    let mut req = words(&[
        format, depth, stencil, samples, 0, 1, 0, 0, 1, 0, 0, 15, lib, lib, 2, 2,
    ]);
    req.extend(b"vsfs");
    handle(s, 0x8702, &req)
}
const OFF: [u32; 7] = [0, 7, 0, 0, 0, 255, 255];
fn draw(
    pso: u32,
    index: u32,
    instances: u32,
    coords: &[f32],
    scissor: [u32; 4],
    faces: [[u32; 7]; 2],
    refs: [u32; 2],
) -> Vec<u8> {
    state_draw(
        pso,
        index,
        instances,
        coords,
        scissor,
        faces,
        refs,
        [0, 0, 0, 7, 0],
        &[],
    )
}
fn state_draw(
    pso: u32,
    index: u32,
    instances: u32,
    coords: &[f32],
    scissor: [u32; 4],
    faces: [[u32; 7]; 2],
    refs: [u32; 2],
    [cull, winding, fill, compare, write]: [u32; 5],
    handles: &[(u32, u32, u32)],
) -> Vec<u8> {
    let mut d = words(&[
        pso,
        3,
        index,
        0,
        3,
        instances,
        3,
        if index != 0 { u32::MAX } else { 0 },
        6 * index,
    ]);
    match index {
        1 => d.extend([1u16, 2, 3].iter().flat_map(|v| v.to_le_bytes())),
        2 => d.extend(words(&[1, 2, 3])),
        _ => (),
    };
    d.extend(words(&scissor));
    d.extend(words(&[
        0,
        0,
        8f32.to_bits(),
        8f32.to_bits(),
        0,
        1f32.to_bits(),
    ]));
    d.extend(words(&[
        cull, winding, fill, refs[0], refs[1], compare, write,
    ]));
    for face in faces {
        d.extend(words(&face));
    }
    d.extend(words(&[
        1 + handles.len() as u32,
        1,
        0,
        (coords.len() * 4) as u32,
    ]));
    d.extend(coords.iter().flat_map(|v| v.to_le_bytes()));
    for &(kind, slot, id) in handles {
        d.extend(words(&[kind, slot, 4, id]));
    }
    d
}
const FULL: [f32; 6] = [-1., -1., 3., -1., -1., 3.];
const AREA: [u32; 4] = [0, 0, 8, 8];
const CLEAR: [u32; 6] = [2, 1, 0, 0, 0, 0];
#[test]
fn depth_load_store_compare_and_write() -> Result<()> {
    let mut s = test_session()?;
    let color = image(&mut s, 70, 1, 10)?;
    let depth = image(&mut s, 252, 1, 4)?;
    let pso = pipeline(&mut s, 70, 252, 0, 1)?;
    let render = |s: &mut Session, load, compare, write| -> Result<Vec<u8>> {
        let d = state_draw(
            pso,
            0,
            1,
            &FULL,
            AREA,
            [OFF; 2],
            [0; 2],
            [0, 0, 0, compare, write],
            &[],
        );
        s.dispatch(
            0x8703,
            &pass([color, 0, depth, 0], [2, 1, load, 1, 0, 0], &[d]),
        )?;
        pixels(s, color)
    };
    assert_eq!(render(&mut s, 2, 4, 0)?, [255, 0, 0, 255].repeat(64));
    assert_eq!(render(&mut s, 1, 1, 1)?, [0, 255, 0, 255].repeat(64));
    assert_eq!(render(&mut s, 1, 1, 0)?, [255, 0, 0, 255].repeat(64));
    assert_eq!(render(&mut s, 1, 2, 0)?, [0, 255, 0, 255].repeat(64));
    Ok(())
}
#[test]
fn culling_and_front_back_stencil_follow_target_winding() -> Result<()> {
    let mut s = test_session()?;
    let color = image(&mut s, 70, 1, 10)?;
    let clip = image(&mut s, 253, 1, 4)?;
    let pso = pipeline(&mut s, 70, 0, 253, 1)?;
    // On the target, these vertices are bottom-left -> top-left -> bottom-right (clockwise).
    let cw = [-1., -1., -1., 1., 1., -1.];
    let d = |cull, winding, fill, faces, refs| {
        state_draw(
            pso,
            0,
            1,
            &cw,
            AREA,
            faces,
            refs,
            [cull, winding, fill, 7, 0],
            &[],
        )
    };
    let render = |s: &mut Session, load, draw| -> Result<usize> {
        s.dispatch(
            0x8703,
            &pass([color, 0, 0, clip], [2, 1, 0, 0, load, 1], &[draw]),
        )?;
        Ok(pixels(s, color)?
            .chunks_exact(4)
            .filter(|p| p[1] == 255)
            .count())
    };
    let area = render(&mut s, 2, d(2, 0, 0, [OFF; 2], [0; 2]))?;
    assert!(area > 20);
    assert_eq!(render(&mut s, 2, d(2, 1, 0, [OFF; 2], [0; 2]))?, 0);
    let write = [1, 7, 0, 0, 2, 255, 255];
    let equal = [1, 2, 0, 0, 0, 255, 0];
    render(&mut s, 2, d(0, 0, 0, [write; 2], [9, 17]))?;
    assert_eq!(render(&mut s, 1, d(0, 1, 0, [equal; 2], [0, 9]))?, area);
    if s.dispatch(0x8700, &[])?[0] & 16 != 0 {
        let edges = render(&mut s, 2, d(0, 0, 1, [OFF; 2], [0; 2]))?;
        assert!(edges > 0 && edges < area);
    }
    Ok(())
}
#[test]
fn distinct_vertex_fragment_texture_and_sampler_slot_zero() -> Result<()> {
    const SHADER:&[u8]=br#"#include <metal_stdlib>
using namespace metal;
struct V {float4 pos [[position]]; float4 tint;};
vertex V vs(uint v [[vertex_id]],constant float2 *xy [[buffer(0)]], texture2d<float> tex [[texture(0)]],sampler smp [[sampler(0)]]) {
 V o;o.pos=float4(xy[v],0.5,1.0);o.tint=tex.sample(smp,float2(0.5),level(0.0));return o;}
fragment float4 fs(V in [[stage_in]],texture2d<float> tex [[texture(0)]],sampler smp [[sampler(0)]]) {
 return in.tint*tex.sample(smp,float2(0.5));}"#;
    let mut s = test_session()?;
    let target = image(&mut s, 70, 1, 10)?;
    let pso = pipeline_source(&mut s, [70, 0, 0, 1], SHADER)?;
    let mut sampled = |rgba: [u8; 4]| -> Result<u32> {
        let id = handle(&mut s, 0x8701, &words(&[70, 1, 1, 1, 1, 1, 17, 2]))?;
        let mut req = words(&[id, 0, 0, 0, 0, 1, 1, 4]);
        req.extend(rgba);
        s.dispatch(0x8704, &req)?;
        Ok(id)
    };
    let vertex = sampled([0, 255, 255, 255])?;
    let fragment = sampled([255, 255, 0, 255])?;
    let sampler = handle(&mut s, 0x870a, &words(&[0, 0, 0, 0, 0, 0, 0]))?;
    let bindings = [
        (6, 0, vertex),
        (7, 0, sampler),
        (3, 0, fragment),
        (4, 0, sampler),
    ];
    let d = state_draw(
        pso,
        1,
        1,
        &FULL,
        AREA,
        [OFF; 2],
        [0; 2],
        [0, 0, 0, 7, 0],
        &bindings,
    );
    s.dispatch(0x8703, &pass([target, 0, 0, 0], CLEAR, &[d]))?;
    assert_eq!(pixels(&mut s, target)?, [0, 255, 0, 255].repeat(64));
    Ok(())
}
#[test]
fn rejected_pass_is_atomic_and_image_budget_recovers() -> Result<()> {
    let mut s = test_session()?;
    let color = image(&mut s, 70, 1, 10)?;
    let pso = pipeline(&mut s, 70, 0, 0, 1)?;
    let valid = draw(pso, 1, 1, &FULL, AREA, [OFF; 2], [0; 2]);
    let ids = [color, 0, 0, 0];
    s.dispatch(0x8703, &pass(ids, CLEAR, &[valid.clone()]))?;
    let expected = [0, 255, 0, 255].repeat(64);
    let mut trailing = valid.clone();
    trailing.push(0);
    let mut truncated = valid.clone();
    truncated.pop();
    let mut invalid_count = valid.clone();
    invalid_count[16..20].copy_from_slice(&u32::MAX.to_le_bytes());
    let stale = draw(u32::MAX, 0, 1, &FULL, AREA, [OFF; 2], [0; 2]);
    for bad in [trailing, truncated, invalid_count, stale] {
        assert!(s
            .dispatch(0x8703, &pass(ids, CLEAR, &[valid.clone(), bad]))
            .is_err());
        assert_eq!(pixels(&mut s, color)?, expected);
    }
    assert!(s
        .dispatch(0x8703, &pass([color, color, 0, 0], [2, 2, 0, 0, 0, 0], &[]))
        .is_err());
    let before = s.texture_bytes;
    s.texture_bytes = TEXTURE_BUDGET;
    assert!(image(&mut s, 70, 1, 10).is_err());
    s.texture_bytes = before;
    s.dispatch(7, &words(&[color]))?;
    assert_eq!(s.texture_bytes, 0);
    Ok(())
}
#[test]
fn negotiation_over_iwm1_then_iwm2() -> Result<()> {
    let (a, mut b) = UnixStream::pair()?;
    let worker = std::thread::spawn(move || serve(a).map_err(|e| e.to_string()));
    for (magic, version, op) in [(MAGIC, 1, 1), (MAGIC2, 2, 0x8700)] {
        b.write_all(&words(&[magic, version, op, 0, 0, 0]))?;
        let mut hdr = [0; 24];
        b.read_exact(&mut hdr)?;
        let mut c = Cursor(&hdr);
        let [m, v, o, n, status, flags] = c.words()?;
        assert_eq!([m, v, o, status, flags], [magic, version, op, 0, 0]);
        let mut reply = vec![0; n as usize];
        b.read_exact(&mut reply)?;
        if op == 1 {
            let tokens: Vec<_> = std::str::from_utf8(&reply)?
                .split_ascii_whitespace()
                .collect();
            assert!(tokens.contains(&"upload-batch-v1") && tokens.contains(&"metal-087-v1"));
            assert!(tokens.contains(&"metal-mrt-v1"));
        } else {
            let mut c = Cursor(&reply);
            assert_ne!(c.u()? & 1, 0);
            assert_eq!(c.u()?, 11);
            for f in [10, 30, 65, 70, 80, 90, 115, 252, 253, 260, 550] {
                let [format, single, _four] = c.words()?;
                assert_eq!(format, f);
                if f == 80 {
                    assert_ne!(single & 2, 0);
                }
            }
            c.done()?;
        }
    }
    drop(b);
    worker.join().unwrap()?;
    Ok(())
}
#[test]
fn sampled_array_uses_generated_mip_and_lod_clamps() -> Result<()> {
    const SHADER:&[u8]=br#"#include <metal_stdlib>
using namespace metal;
vertex float4 vs(uint v [[vertex_id]],constant float2 *xy [[buffer(0)]]){return float4(xy[v],0.5,1.0);}
fragment float4 fs(texture2d_array<float> tex [[texture(0)]],sampler smp [[sampler(0)]]){
 return tex.sample(smp,float2(0.5),1u,level(0.0));}"#;
    let mut s = test_session()?;
    let pso = pipeline_source(&mut s, [70, 0, 0, 1], SHADER)?;
    let target = image(&mut s, 70, 1, 10)?;
    let tex = handle(&mut s, 0x8701, &words(&[70, 7, 5, 3, 2, 1, 25, 2]))?;
    let write = |s: &mut Session, layer, rgba: [u8; 4]| -> Result<()> {
        let mut b = words(&[tex, 0, layer, 0, 0, 7, 5, 140]);
        b.extend(rgba.repeat(35));
        s.dispatch(0x8704, &b)?;
        Ok(())
    };
    write(&mut s, 0, [7, 11, 13, 17])?;
    write(&mut s, 1, [31, 37, 41, 43])?;
    s.dispatch(0x8706, &words(&[tex]))?;
    write(&mut s, 1, [59, 61, 67, 71])?;
    for (mip, expected) in [
        (0, [59, 61, 67, 71]),
        (1, [31, 37, 41, 43]),
        (2, [31, 37, 41, 43]),
    ] {
        let sampler = handle(
            &mut s,
            0x870a,
            &words(&[0, 0, 0, 0, mip, 1f32.to_bits(), 1f32.to_bits()]),
        )?;
        let d = state_draw(
            pso,
            0,
            1,
            &FULL,
            AREA,
            [OFF; 2],
            [0; 2],
            [0, 0, 0, 7, 0],
            &[(3, 0, tex), (4, 0, sampler)],
        );
        s.dispatch(0x8703, &pass([target, 0, 0, 0], CLEAR, &[d]))?;
        assert_eq!(pixels(&mut s, target)?, expected.repeat(64));
    }
    Ok(())
}
#[test]
fn resident_draw_all_color_formats() -> Result<()> {
    let mut s = test_session()?;
    for (f, green) in [
        (10, vec![0]),
        (30, vec![0, 255]),
        (65, vec![0, 0, 0, 60]),
        (70, vec![0, 255, 0, 255]),
        (80, vec![0, 255, 0, 255]),
        (115, vec![0, 0, 0, 60, 0, 0, 0, 60]),
    ] {
        let tex = image(&mut s, f, 1, 10)?;
        let pso = pipeline(&mut s, f, 0, 0, 1)?;
        s.dispatch(0x8703, &pass([tex, 0, 0, 0], CLEAR, &[]))?;
        let red: &[u8] = match f {
            10 => &[255],
            30 => &[255, 0],
            65 => &[0, 60, 0, 0],
            70 => &[255, 0, 0, 255],
            80 => &[0, 0, 255, 255],
            115 => &[0, 60, 0, 0, 0, 0, 0, 60],
            _ => unreachable!(),
        };
        assert_eq!(pixels(&mut s, tex)?, red.repeat(64), "red clear format {f}");
        s.dispatch(
            0x8703,
            &pass(
                [tex, 0, 0, 0],
                CLEAR,
                &[draw(pso, 0, 1, &FULL, AREA, [OFF; 2], [0; 2])],
            ),
        )?;
        assert_eq!(pixels(&mut s, tex)?, green.repeat(64), "format {f}");
    }
    Ok(())
}
#[test]
fn indexed_instances_base_vertex_and_first_instance() -> Result<()> {
    let mut s = test_session()?;
    let tex = image(&mut s, 70, 1, 10)?;
    let pso = pipeline(&mut s, 70, 0, 0, 1)?;
    let xy = [-1., -1., 0., -1., -1., 1.];
    for index in [0, 1, 2] {
        // The extra first element is a sentinel; ignoring the indices or baseVertex
        // no longer produces the same two triangles as the direct draw.
        let padded = [&[0., -1.][..], &xy].concat();
        let mut d = draw(
            pso,
            index,
            2,
            if index == 0 { &xy } else { &padded },
            AREA,
            [OFF; 2],
            [0; 2],
        );
        match index {
            1 => d[36..42].copy_from_slice(&[2, 0, 3, 0, 4, 0]),
            2 => d[36..48].copy_from_slice(&words(&[2, 3, 4])),
            _ => (),
        }
        s.dispatch(0x8703, &pass([tex, 0, 0, 0], CLEAR, &[d]))?;
        let out = pixels(&mut s, tex)?;
        let px = |x: usize, y: usize| &out[(8 * y + x) * 4..(8 * y + x + 1) * 4];
        assert_eq!(px(0, 7), [0, 255, 0, 255]);
        assert_eq!(px(4, 7), [0, 255, 0, 255]);
        assert_eq!(px(7, 0), [255, 0, 0, 255]);
    }
    Ok(())
}
#[test]
fn stencil_clip_and_independent_packed_load() -> Result<()> {
    let mut s = test_session()?;
    for fmt in [253, 260] {
        let tex = image(&mut s, 70, 1, 10)?;
        let clip = image(&mut s, fmt, 1, 4)?;
        let pso = pipeline(&mut s, 70, 0, fmt, 1)?;
        let write = [1, 7, 0, 0, 2, 255, 0x0f];
        let equal = [1, 2, 0, 0, 0, 0x0f, 0];
        s.dispatch(
            0x8703,
            &pass(
                [tex, 0, 0, clip],
                [2, 1, 0, 0, 2, 1],
                &[draw(pso, 1, 1, &FULL, [0, 0, 4, 8], [write; 2], [0xa5; 2])],
            ),
        )?;
        if fmt == 260 {
            s.dispatch(0x8703, &pass([tex, 0, clip, 0], [2, 1, 2, 1, 0, 0], &[]))?;
        }
        s.dispatch(
            0x8703,
            &pass(
                [tex, 0, 0, clip],
                [2, 1, 0, 0, 1, 1],
                &[draw(pso, 2, 1, &FULL, AREA, [equal; 2], [5; 2])],
            ),
        )?;
        let row = [[0, 255, 0, 255].repeat(4), [255, 0, 0, 255].repeat(4)].concat();
        assert_eq!(pixels(&mut s, tex)?, row.repeat(8));
    }
    Ok(())
}
#[test]
fn four_sample_resolve_has_partial_edge_and_preserves_source() -> Result<()> {
    let mut s = test_session()?;
    let caps = s.dispatch(0x8700, &[])?;
    let mut c = Cursor(&caps[8..]);
    let mut supports = false;
    while !c.0.is_empty() {
        let [fmt, _, four] = c.words()?;
        if fmt == 70 {
            supports = four & 2 != 0;
        }
    }
    if !supports {
        eprintln!("RGBA8 4x unsupported: checked rejection");
        assert!(image(&mut s, 70, 4, 2).is_err());
        return Ok(());
    }
    let ms = image(&mut s, 70, 4, 2)?;
    let dst = image(&mut s, 70, 1, 10)?;
    let pso = pipeline(&mut s, 70, 0, 0, 4)?;
    let xy = [-1., -1., 1., -1., -1., 1.];
    s.dispatch(
        0x8703,
        &pass(
            [ms, dst, 0, 0],
            [2, 3, 0, 0, 0, 0],
            &[draw(pso, 1, 1, &xy, AREA, [OFF; 2], [0; 2])],
        ),
    )?;
    let out = pixels(&mut s, dst)?;
    let edges = out
        .chunks_exact(4)
        .filter(|p| p[1] > 0 && p[1] < 255)
        .count();
    eprintln!("native RGBA8 4x: {edges}/64 partially covered pixels");
    assert!(edges > 0);
    assert!(out.chunks_exact(4).any(|p| p == [0, 255, 0, 255]));
    s.dispatch(0x8703, &pass([ms, dst, 0, 0], [1, 2, 0, 0, 0, 0], &[]))?;
    assert_eq!(pixels(&mut s, dst)?, out);
    Ok(())
}
#[test]
fn four_sample_formats_and_memoryless_resolve_follow_caps() -> Result<()> {
    let mut s = test_session()?;
    let caps = s.dispatch(0x8700, &[])?;
    let mut c = Cursor(&caps[8..]);
    let mut exercised = Vec::new();
    while !c.0.is_empty() {
        let [fmt, _, four] = c.words()?;
        let color = fmt <= 115;
        let usage = if color { 2 } else { 4 };
        let req = words(&[fmt, 8, 8, 1, 1, 4, usage, 3]);
        if four & usage == 0 {
            assert!(s.dispatch(0x8701, &req).is_err());
            continue;
        }
        let ms = handle(&mut s, 0x8701, &req)?;
        exercised.push(fmt);
        if color {
            let dst = image(&mut s, fmt, 1, 10)?;
            for actions in [[1, 2, 0, 0, 0, 0], [2, 3, 0, 0, 0, 0]] {
                assert!(s
                    .dispatch(0x8703, &pass([ms, dst, 0, 0], actions, &[]))
                    .is_err());
            }
            s.dispatch(0x8703, &pass([ms, dst, 0, 0], [2, 2, 0, 0, 0, 0], &[]))?;
            let bytes = pixels(&mut s, dst)?;
            assert!(bytes.iter().any(|b| *b != 0));
        } else {
            let color = image(&mut s, 70, 4, 2)?;
            let mut ids = [color, 0, 0, 0];
            let mut actions = [2, 0, 0, 0, 0, 0];
            if fmt != 253 {
                ids[2] = ms;
                actions[2] = 2;
            }
            if fmt != 252 {
                ids[3] = ms;
                actions[4] = 2;
            }
            s.dispatch(0x8703, &pass(ids, actions, &[]))?;
        }
    }
    eprintln!("native memoryless 4x formats: {exercised:?}");
    Ok(())
}
#[test]
fn blits_copy_layers_generate_npot_mips_and_reject_stale_handles() -> Result<()> {
    let mut s = test_session()?;
    let req = words(&[10, 7, 5, 3, 2, 1, 25, 2]);
    let src = handle(&mut s, 0x8701, &req)?;
    let dst = handle(&mut s, 0x8701, &req)?;
    for layer in 0..2 {
        let mut data = words(&[src, 0, layer, 0, 0, 7, 5, 35]);
        data.extend([57 + layer as u8; 35]);
        s.dispatch(0x8704, &data)?;
        s.dispatch(
            0x8705,
            &words(&[src, 0, layer, 0, 0, dst, 0, 1 - layer, 0, 0, 7, 5]),
        )?;
    }
    s.dispatch(0x8706, &words(&[dst]))?;
    for layer in 0..2 {
        for (level, w, h) in [(0, 7, 5), (1, 3, 2), (2, 1, 1)] {
            assert_eq!(
                s.dispatch(0x8707, &words(&[dst, level, layer, 0, 0, w, h]))?,
                vec![58 - layer as u8; (w * h) as usize]
            );
        }
    }
    assert!(s
        .dispatch(0x8705, &words(&[dst, 0, 0, 1, 1, dst, 0, 0, 2, 1, 4, 2]))
        .is_err());
    s.dispatch(7, &words(&[src]))?;
    assert!(s.dispatch(0x8706, &words(&[src])).is_err());
    s.dispatch(7, &words(&[dst]))?;
    assert_eq!(s.texture_bytes, 0);
    Ok(())
}

#[test]
fn transfers_cross_a_staging_slab_without_row_padding() -> Result<()> {
    let mut s = test_session()?;
    let (w, h) = (1023u32, 1029u32);
    let tex = handle(&mut s, 0x8701, &words(&[70, w + 2, h + 2, 1, 1, 1, 24, 2]))?;
    let region = words(&[tex, 0, 0, 1, 1, w, h]);
    let mut packet = region.clone();
    packet.extend((w * h * 4).to_le_bytes());
    for row in 0..h {
        packet.extend([row as u8, (row >> 8) as u8, 17, 255].repeat(w as usize));
    }
    s.dispatch(0x8704, &packet)?;
    assert!(s.dispatch(0x8707, &region)? == packet[region.len() + 4..]);
    Ok(())
}

const MRT_SOURCE: &[u8] = br#"#include <metal_stdlib>
using namespace metal;
struct V {float4 pos [[position]];};
struct F {float4 a [[color(0)]]; float4 b [[color(1)]]; float4 c [[color(2)]];};
vertex V vs(uint v [[vertex_id]], constant float2 *xy [[buffer(0)]]) {
 V o; o.pos=float4(xy[v],0.5,1.0);return o;
}
fragment F fs() {F o; o.a=float4(0,1,0,1); o.b=float4(0,0,1,1); o.c=float4(1,1,0,1); return o;}"#;
/// 0x870d: (format, blend enabled) per slot; format 0 is an unused slot.
fn mrt_pipeline(
    s: &mut Session,
    slots: &[(u32, u32)],
    [depth, stencil, samples]: [u32; 3],
    source: &[u8],
) -> Result<u32> {
    let lib = handle(s, 2, source)?;
    let mut req = words(&[slots.len() as u32, depth, stencil, samples]);
    for &(format, blend) in slots {
        if format == 0 {
            req.extend(words(&[0; 9]));
        } else if blend != 0 {
            // src alpha / one minus src alpha
            req.extend(words(&[format, 1, 4, 5, 0, 1, 5, 0, 15]));
        } else {
            req.extend(words(&[format, 0, 1, 0, 0, 1, 0, 0, 15]));
        }
    }
    req.extend(words(&[lib, lib, 2, 2]));
    req.extend(b"vsfs");
    handle(s, 0x870d, &req)
}
/// 0x870e with per-slot (image, resolve, load, store, clear); depth/stencil unused.
fn mrt_pass(slots: &[(u32, u32, u32, u32, [f32; 4])], draws: &[Vec<u8>]) -> Vec<u8> {
    let mut b = words(&[8, 8, slots.len() as u32]);
    for &(image, resolve, load, store, clear) in slots {
        b.extend(words(&[image, 0, 0, resolve, 0, 0, load, store]));
        b.extend(clear.iter().flat_map(|v| v.to_le_bytes()));
    }
    b.extend(words(&[0; 10]));
    b.extend(1f64.to_le_bytes());
    b.extend(words(&[0, draws.len() as u32]));
    for d in draws {
        b.extend((d.len() as u32).to_le_bytes());
        b.extend(d);
    }
    b
}
const RED: [f32; 4] = [1., 0., 0., 1.];
#[test]
fn mrt_writes_each_color_slot_and_clears_independently() -> Result<()> {
    let mut s = test_session()?;
    let a = image(&mut s, 70, 1, 10)?;
    let b = image(&mut s, 80, 1, 10)?;
    let c = image(&mut s, 70, 1, 10)?;
    let pso = mrt_pipeline(&mut s, &[(70, 0), (80, 0), (70, 0)], [0, 0, 1], MRT_SOURCE)?;
    // Clears only: every slot takes its own clear color.
    s.dispatch(
        0x870e,
        &mrt_pass(
            &[
                (a, 0, 2, 1, RED),
                (b, 0, 2, 1, [0., 1., 0., 1.]),
                (c, 0, 2, 1, [0., 0., 1., 1.]),
            ],
            &[],
        ),
    )?;
    assert_eq!(pixels(&mut s, a)?, [255, 0, 0, 255].repeat(64));
    assert_eq!(pixels(&mut s, b)?, [0, 255, 0, 255].repeat(64));
    assert_eq!(pixels(&mut s, c)?, [0, 0, 255, 255].repeat(64));
    let d = draw(pso, 1, 1, &FULL, AREA, [OFF; 2], [0; 2]);
    s.dispatch(
        0x870e,
        &mrt_pass(
            &[(a, 0, 2, 1, RED), (b, 0, 2, 1, RED), (c, 0, 2, 1, RED)],
            &[d],
        ),
    )?;
    assert_eq!(pixels(&mut s, a)?, [0, 255, 0, 255].repeat(64));
    // BGRA8 bytes for blue
    assert_eq!(pixels(&mut s, b)?, [255, 0, 0, 255].repeat(64));
    assert_eq!(pixels(&mut s, c)?, [255, 255, 0, 255].repeat(64));
    Ok(())
}
#[test]
fn mrt_sparse_slots_and_single_slot_pipeline_preserve_unwritten_targets() -> Result<()> {
    let mut s = test_session()?;
    let a = image(&mut s, 70, 1, 10)?;
    let c = image(&mut s, 70, 1, 10)?;
    // Slot 1 unused in both pipeline and pass; slot 2 written.
    let sparse = mrt_pipeline(&mut s, &[(70, 0), (0, 0), (70, 1)], [0, 0, 1], MRT_SOURCE)?;
    let d = draw(sparse, 1, 1, &FULL, AREA, [OFF; 2], [0; 2]);
    let slots = [
        (a, 0, 2, 1, RED),
        (0, 0, 0, 0, [0.; 4]),
        (c, 0, 2, 1, RED),
    ];
    s.dispatch(0x870e, &mrt_pass(&slots, &[d]))?;
    assert_eq!(pixels(&mut s, a)?, [0, 255, 0, 255].repeat(64));
    assert_eq!(pixels(&mut s, c)?, [255, 255, 0, 255].repeat(64));
    // A legacy one-slot pipeline in a two-slot pass leaves slot 2 untouched.
    let single = pipeline(&mut s, 70, 0, 0, 1)?;
    let d = draw(single, 1, 1, &FULL, AREA, [OFF; 2], [0; 2]);
    let slots = [
        (a, 0, 2, 1, RED),
        (0, 0, 0, 0, [0.; 4]),
        (c, 0, 1, 1, RED),
    ];
    s.dispatch(0x870e, &mrt_pass(&slots, &[d]))?;
    assert_eq!(pixels(&mut s, a)?, [0, 255, 0, 255].repeat(64));
    assert_eq!(pixels(&mut s, c)?, [255, 255, 0, 255].repeat(64));
    // Trailing unused slots are trimmed; a 0x870e with one slot matches 0x8703.
    let d = draw(single, 1, 1, &FULL, AREA, [OFF; 2], [0; 2]);
    s.dispatch(
        0x870e,
        &mrt_pass(&[(a, 0, 2, 1, RED), (0, 0, 0, 0, [0.; 4])], &[d]),
    )?;
    assert_eq!(pixels(&mut s, a)?, [0, 255, 0, 255].repeat(64));
    Ok(())
}
#[test]
fn mrt_rejects_bad_slots_and_format_mismatch() -> Result<()> {
    let mut s = test_session()?;
    let a = image(&mut s, 70, 1, 10)?;
    let b = image(&mut s, 70, 1, 10)?;
    let bgra = image(&mut s, 80, 1, 10)?;
    let pso = mrt_pipeline(&mut s, &[(70, 0), (70, 0)], [0, 0, 1], MRT_SOURCE)?;
    let d = draw(pso, 1, 1, &FULL, AREA, [OFF; 2], [0; 2]);
    // Slot 0 required (pipeline and pass).
    assert!(mrt_pipeline(&mut s, &[(0, 0), (70, 0)], [0, 0, 1], MRT_SOURCE).is_err());
    assert!(s
        .dispatch(0x870e, &mrt_pass(&[(0, 0, 0, 0, RED), (a, 0, 2, 1, RED)], &[]))
        .is_err());
    // Unused slot with actions, aliased attachments, format mismatch, too many slots.
    assert!(s
        .dispatch(
            0x870e,
            &mrt_pass(&[(a, 0, 2, 1, RED), (0, 0, 2, 0, RED), (b, 0, 2, 1, RED)], &[])
        )
        .is_err());
    assert!(s
        .dispatch(0x870e, &mrt_pass(&[(a, 0, 2, 1, RED), (a, 0, 2, 1, RED)], &[]))
        .is_err());
    assert!(s
        .dispatch(
            0x870e,
            &mrt_pass(&[(a, 0, 2, 1, RED), (bgra, 0, 2, 1, RED)], &[d.clone()])
        )
        .is_err());
    assert!(s
        .dispatch(0x870e, &mrt_pass(&[(a, 0, 2, 1, RED); 9], &[]))
        .is_err());
    // The rejected passes did not render.
    s.dispatch(
        0x870e,
        &mrt_pass(&[(a, 0, 2, 1, RED), (b, 0, 2, 1, RED)], &[d]),
    )?;
    assert_eq!(pixels(&mut s, b)?, [0, 0, 255, 255].repeat(64));
    Ok(())
}
#[test]
fn mrt_multisample_resolves_per_slot() -> Result<()> {
    let mut s = test_session()?;
    if handle(&mut s, 0x8701, &words(&[70, 8, 8, 1, 1, 4, 2, 3])).is_err() {
        return Ok(());
    }
    let ms = [
        handle(&mut s, 0x8701, &words(&[70, 8, 8, 1, 1, 4, 2, 3]))?,
        handle(&mut s, 0x8701, &words(&[70, 8, 8, 1, 1, 4, 2, 3]))?,
    ];
    let a = image(&mut s, 70, 1, 10)?;
    let b = image(&mut s, 70, 1, 10)?;
    let pso = mrt_pipeline(&mut s, &[(70, 0), (70, 0)], [0, 0, 4], MRT_SOURCE)?;
    let d = draw(pso, 1, 1, &FULL, AREA, [OFF; 2], [0; 2]);
    s.dispatch(
        0x870e,
        &mrt_pass(&[(ms[0], a, 2, 2, RED), (ms[1], b, 2, 2, RED)], &[d]),
    )?;
    assert_eq!(pixels(&mut s, a)?, [0, 255, 0, 255].repeat(64));
    assert_eq!(pixels(&mut s, b)?, [0, 0, 255, 255].repeat(64));
    Ok(())
}
#[test]
fn rgb10a2_and_xr10_planar_targets_render() -> Result<()> {
    let mut s = test_session()?;
    let caps = s.dispatch(0x8700, &[])?;
    let usage = |f: u32| -> u32 {
        caps[8..]
            .chunks_exact(12)
            .find(|e| u32::from_le_bytes(e[..4].try_into().unwrap()) == f)
            .map_or(0, |e| u32::from_le_bytes(e[4..8].try_into().unwrap()))
    };
    assert_eq!(usage(550), usage(115));
    if usage(90) & 2 != 0 {
        let target = image(&mut s, 90, 1, 10)?;
        let pso = pipeline(&mut s, 90, 0, 0, 1)?;
        let d = draw(pso, 1, 1, &FULL, AREA, [OFF; 2], [0; 2]);
        s.dispatch(0x8703, &pass([target, 0, 0, 0], CLEAR, &[d]))?;
        // RGB10A2Unorm: R in bits 0..10, G 10..20, B 20..30, A 30..32.
        assert_eq!(pixels(&mut s, target)?, 0xc00f_fc00u32.to_le_bytes().repeat(64));
    }
    if usage(550) & 2 != 0 {
        // Extended-range planar targets are GPU-only.
        assert!(handle(&mut s, 0x8701, &words(&[550, 8, 8, 1, 1, 1, 3, 0])).is_err());
        let xr = handle(&mut s, 0x8701, &words(&[550, 8, 8, 1, 1, 1, 11, 2]))?;
        let plain = image(&mut s, 115, 1, 10)?;
        let pso = mrt_pipeline(&mut s, &[(115, 0), (550, 0)], [0, 0, 1], MRT_SOURCE)?;
        let d = draw(pso, 1, 1, &FULL, AREA, [OFF; 2], [0; 2]);
        s.dispatch(
            0x870e,
            &mrt_pass(&[(plain, 0, 2, 1, RED), (xr, 0, 2, 1, RED)], &[d]),
        )?;
        let one = 0x3c00u16.to_le_bytes();
        let blue: Vec<u8> = [[0, 0], [0, 0], one, one].concat();
        assert_eq!(pixels(&mut s, xr)?, blue.repeat(64));
    }
    Ok(())
}
