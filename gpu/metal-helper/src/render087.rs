// Host integration tests for the Metal vertex descriptor wire contract.
fn vertex_pso(s: &mut Session, v: u32, f: u32, attrs: &[[u32; 7]]) -> Result<u32> {
    let mut req = words(&[70, 0, 0, 1, 0, 1, 0, 0, 1, 0, 0, 15, v, f, 10, 12]);
    req.extend(b"vertexMainfragmentMain");
    req.extend(words(&[attrs.len() as u32]));
    for attr in attrs {
        req.extend(words(attr));
    }
    handle(s, 0x8702, &req)
}

fn sample(s: &mut Session) -> Result<(u32, u32)> {
    let image = handle(s, 0x8701, &words(&[70, 1, 1, 1, 1, 1, 17, 2]))?;
    let mut req = words(&[image, 0, 0, 0, 0, 1, 1, 4]);
    req.extend([51, 153, 204, 255]);
    s.dispatch(0x8704, &req)?;
    Ok((image, handle(s, 0x870a, &words(&[0; 7]))?))
}

fn vertex_draw(pso: u32, sampled: (u32, u32), stream: &[u8], offset: u32, count: u32) -> Vec<u8> {
    let mut d = words(&[pso, 3, 1, 0, count, 1, 0, 0, count * 2]);
    for index in [3u16, 1, 2].iter().take(count as usize) {
        d.extend(index.to_le_bytes());
    }
    d.extend(words(&AREA));
    d.extend(words(&[
        0,
        0,
        8f32.to_bits(),
        8f32.to_bits(),
        0,
        1f32.to_bits(),
        0,
        0,
        0,
        0,
        0,
        7,
        0,
    ]));
    d.extend(words(&OFF));
    d.extend(words(&OFF));
    d.extend(words(&[5, 8, 3, 4 + stream.len() as u32, offset]));
    d.extend(stream);
    for kind in [1, 2] {
        d.extend(words(&[kind, 0, 4096]));
        // sk_RTAdjust: preserve clip-space XY; clear the remaining uniforms.
        d.extend(words(&[1f32.to_bits(), 0, 1f32.to_bits(), 0]));
        d.extend([0; 4096 - 16]);
    }
    d.extend(words(&[3, 0, 4, sampled.0, 4, 0, 4, sampled.1]));
    d
}

#[test]
fn indexed_stage_in_half_sampler_exact_pixels() -> Result<()> {
    let mut s = test_session()?;
    let v = handle(
        &mut s,
        2,
        br#"#include <metal_stdlib>
using namespace metal;
struct In { float2 xy [[attribute(2)]]; };
vertex float4 vertexMain(In a [[stage_in]]) { return float4(a.xy,0,1); }"#,
    )?;
    let f = handle(
        &mut s,
        2,
        br#"#include <metal_stdlib>
using namespace metal;
struct sampler2D {texture2d<half> tex;sampler smp;};
half4 sample(sampler2D i, float2 p, float b=-0.475) { return i.tex.sample(i.smp,p,bias(b)); }
struct Globals {sampler2D uTex;};
fragment half4 fragmentMain(texture2d<half> t [[texture(0)]], sampler s [[sampler(0)]]) {
    Globals _globals{{t,s}}; return sample(_globals.uTex,float2(0.5));
}"#,
    )?;
    let target = image(&mut s, 70, 1, 10)?;
    let tex = sample(&mut s)?;
    let attr = [2, 29, 4, 3, 12, 1, 1];
    if !s.gpu.scalar.float16 || !s.gpu.scalar.preserve16 {
        assert!(vertex_pso(&mut s, v, f, &[attr]).is_err());
        return Ok(());
    }
    let pso = vertex_pso(&mut s, v, f, &[attr])?;
    assert!(vertex_pso(&mut s, v, f, &[]).is_err());
    assert!(vertex_pso(&mut s, v, f, &[attr, attr]).is_err());
    let mut wrong_type = attr;
    wrong_type[1] = metal2vulkan::metal::VertexFormat::UInt2.as_raw();
    assert!(vertex_pso(&mut s, v, f, &[wrong_type]).is_err());
    let mut data = vec![0; 8]; // Metal buffer offset, separate from the attribute offset
    data.extend([0; 12]); // unused record zero; drawing unindexed would miss pixels
    for xy in FULL.chunks_exact(2) {
        data.extend(words(&[0, xy[0].to_bits(), xy[1].to_bits()]));
    }
    let draw = vertex_draw(pso, tex, &data, 8, 3);
    s.dispatch(0x8703, &pass([target, 0, 0, 0], CLEAR, &[draw]))?;
    let actual = pixels(&mut s, target)?;
    let expected = [51, 153, 204, 255].repeat(64);
    assert_eq!(actual.len(), expected.len());
    let max_diff = actual
        .iter()
        .zip(expected)
        .map(|(a, b)| a.abs_diff(b))
        .max();
    assert_eq!(max_diff, Some(0));
    let short = vertex_draw(pso, tex, &data[..data.len() - 1], 8, 3);
    assert!(s
        .dispatch(0x8703, &pass([target, 0, 0, 0], CLEAR, &[short]))
        .is_err());
    // Same libraries, different step function: a constant position degenerates
    // the triangle. Reusing the first PSO here would sample the image again.
    let constant = vertex_pso(&mut s, v, f, &[[2, 29, 4, 3, 12, 0, 0]])?;
    let draw = vertex_draw(constant, tex, &data, 8, 3);
    s.dispatch(0x8703, &pass([target, 0, 0, 0], CLEAR, &[draw]))?;
    assert_eq!(pixels(&mut s, target)?, [255, 0, 0, 255].repeat(64));
    Ok(())
}

#[test]
#[ignore = "requires the local Spotube 6.2.0 shader capture (SPOTUBE6_CORPUS)"]
fn spotube6_real_pipeline_pairs() -> Result<()> {
    use metal2vulkan::metal::VertexFormat as V;
    let root = std::env::var_os("SPOTUBE6_CORPUS").ok_or("set SPOTUBE6_CORPUS")?;
    let mut s = test_session()?;
    eprintln!("Spotube corpus device: {}", s.gpu.identity);
    let mut libraries = HashMap::new();
    for file in std::fs::read_dir(root)? {
        let path = file?.path();
        if path.extension().and_then(|e| e.to_str()) != Some("metal") {
            continue;
        }
        let name = path
            .file_stem()
            .and_then(|n| n.to_str())
            .ok_or("invalid capture name")?;
        let id = name
            .strip_prefix("skia_")
            .and_then(|n| n.split('_').next())
            .ok_or("invalid capture number")?
            .parse::<u32>()?;
        let source = std::fs::read_to_string(path)?;
        let lib = handle(&mut s, 2, source.as_bytes())?;
        // The capture contains shader source but not MTLVertexDescriptors. Build
        // representative interleaved streams from the exact declared locations.
        let mut attrs = Vec::new();
        for line in source.lines() {
            let Some((decl, tail)) = line.split_once("[[attribute(") else {
                continue;
            };
            let location = tail
                .split_once(')')
                .ok_or("bad attribute")?
                .0
                .parse::<u32>()?;
            let fmt = match decl.split_whitespace().next() {
                Some("float2") => V::Float2,
                Some("float4") => V::Float4,
                Some("half") => V::Half,
                Some("half3") => V::Half3,
                Some("half4") => V::Half4,
                Some("ushort2") => V::UShort2,
                _ => return Err(format!("unknown vertex declaration: {decl}").into()),
            };
            attrs.push([location, fmt.as_raw(), 16 * attrs.len() as u32, 3, 0, 1, 1]);
        }
        let stride = attrs.len() as u32 * 16;
        for attr in &mut attrs {
            attr[4] = stride;
        }
        assert!(libraries.insert(id, (lib, attrs)).is_none());
    }
    // Consecutive vertex/fragment compilations in the numbered source dump,
    // deduplicated by source text; 017 and 005 each have two fragment partners.
    let pairs = [
        (1, 2),
        (3, 4),
        (5, 6),
        (5, 48),
        (7, 8),
        (9, 10),
        (11, 12),
        (13, 14),
        (15, 16),
        (17, 18),
        (17, 23),
        (19, 20),
        (21, 22),
        (24, 25),
        (26, 27),
        (28, 29),
        (30, 31),
        (32, 33),
        (34, 35),
        (36, 37),
        (38, 39),
        (40, 41),
        (42, 43),
        (44, 45),
        (46, 47),
        (49, 50),
    ];
    assert_eq!(libraries.len(), 50);
    let target = image(&mut s, 70, 1, 10)?;
    let tex = sample(&mut s)?;
    for (v, f) in pairs {
        let (vertex, attrs) = &libraries[&v];
        let checked = (|| -> Result<()> {
            let pso = vertex_pso(&mut s, *vertex, libraries[&f].0, attrs)?;
            // Actual Vulkan creation is lazy at 0x8703. The captured shadow pair
            // also has a known result: white vertex tint times the texel's red.
            let d = if (v, f) == (15, 16) {
                let mut stream = vec![0; 4 * 48];
                for (i, xy) in FULL.chunks_exact(2).enumerate() {
                    let record = &mut stream[(i + 1) * 48..];
                    record[..8].copy_from_slice(&words(&[xy[0].to_bits(), xy[1].to_bits()]));
                    record[16..24].copy_from_slice(&0x3c00u16.to_le_bytes().repeat(4));
                }
                vertex_draw(pso, tex, &stream, 0, 3)
            } else {
                vertex_draw(pso, tex, &[0; 16], 0, 0)
            };
            s.dispatch(0x8703, &pass([target, 0, 0, 0], CLEAR, &[d]))?;
            if (v, f) == (15, 16) {
                assert_eq!(pixels(&mut s, target)?, [51; 4].repeat(64));
            }
            Ok(())
        })();
        checked.map_err(|e| format!("skia_{v:03} + skia_{f:03}: {e}"))?;
    }
    Ok(())
}
