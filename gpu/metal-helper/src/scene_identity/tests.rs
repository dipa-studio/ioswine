use super::*;

const GEN: u64 = 0x1234_abc0_0000_d00d;
const DEVICE: &str = "Turnip Adreno (TM) 730 | turnip Mesa driver Mesa 26.3.1 | 5143:7030001 driver=0x6803001 Vulkan 1.4.363";
const GLYPH: u32 = 79;

// Host fixture: construct UIKit frames in *points* as classic.m does. The
// wire producer flattens them to top-left physical pixels, omits geometrically
// offscreen nodes and clips texture contents to the bounds of their layer.
#[derive(Clone)]
struct Layer {
    kind: u32,
    texture: u32,
    dst: [f32; 4],
    clip: [f32; 4],
    mask: [f32; 4],
    uv: [f32; 4],
    rgba: [f32; 4],
    opacity: f32,
    corner: f32,
    sigma: f32,
}

fn layers(seq: u16, extent: [u32; 2], scale: f64, tint: bool) -> Vec<Layer> {
    let [w, h] = extent.map(|v| f64::from(v) / scale);
    let rect = |r: [f64; 4]| r.map(|point| (point * scale) as f32);
    let full = rect([0., 0., w, h]);
    let solid = |dst, rgba| Layer {
        kind: 1,
        texture: 0,
        dst,
        clip: full,
        mask: [0.; 4],
        uv: [0.; 4],
        rgba,
        opacity: 1.,
        corner: 0.,
        sigma: 0.,
    };
    let mut out = vec![solid(full, [0.8, 0.8, 0.8, 1.])];
    for i in 0..10 {
        let phase = f64::from(seq % 64) / 32.;
        let x = (f64::from(i) - 2. + phase) * (w / 8.);
        let width = w / 8. + 0.25;
        if x < w && x + width > 0. {
            let color = if i % 2 == 0 {
                [0.96, 0.20, 0.04, 1.]
            } else {
                [0.04, 0.20, 0.96, 1.]
            };
            out.push(solid(rect([x, 0., width, h]), color));
        }
    }
    let bar_y = h * 0.45;
    let bar = rect([0., bar_y, w, h * 0.10]);
    out.push(Layer {
        kind: 4,
        sigma: (30. * scale) as f32,
        clip: bar,
        ..solid(bar, [1.8, 0., 0., 0.])
    });
    if tint {
        out.push(solid(bar, [1., 1., 1., 0.30]));
    }
    let label = rect([w * 0.44, bar_y + h * 0.012, 0.12 * w, 0.07 * h]);
    out.push(solid(label, [1.; 4]));
    // Native _UILabelLayer uses its 43x56 source at contentsScale=1 and
    // gravity=left inside 43.2x56 pt. It does not stretch the last column.
    let label_image = rect([
        w * 0.44,
        bar_y + h * 0.012 + (0.07 * h - 56.) / 2.,
        43.,
        56.,
    ]);
    out.push(Layer {
        kind: 2,
        texture: GLYPH,
        uv: [0., 0., 1., 1.],
        clip: label,
        ..solid(label_image, [0.; 4])
    });
    // Form the word in display order, independently of the helper's shifts.
    for (i, digit) in format!("10{seq:016b}01").bytes().enumerate() {
        let gray = if digit == b'1' { 0. } else { 1. };
        out.push(solid(
            rect([
                (0.10 + 0.04 * i as f64) * w,
                0.72 * h,
                0.04 * w + 0.25,
                0.045 * h,
            ]),
            [gray, gray, gray, 1.],
        ));
    }
    out
}

fn body(layers: &[Layer], size: [u32; 2], serial: u32) -> Vec<u8> {
    let mut bytes = Vec::new();
    for field in [size[0], size[1], layers.len() as u32, 1, serial] {
        bytes.extend(field.to_le_bytes());
    }
    for d in layers {
        bytes.extend(d.kind.to_le_bytes());
        bytes.extend(d.texture.to_le_bytes());
        for group in [d.dst, d.clip, d.mask, d.uv, d.rgba] {
            for field in group {
                bytes.extend(field.to_le_bytes());
            }
        }
        for field in [d.opacity, d.corner, d.sigma] {
            bytes.extend(field.to_le_bytes());
        }
    }
    bytes
}

fn target(frame: u64, buffer: [u32; 2]) -> CompletedFrame {
    CompletedFrame {
        generation: GEN,
        frame,
        buffer,
        canvas: buffer,
        crop: [0, 0, buffer[0], buffer[1]],
        destination: [0, 0, buffer[0], buffer[1]],
    }
}

fn run() -> ClassicRun {
    ClassicRun::new("Run-081", DEVICE, GEN).unwrap()
}
fn glyph(id: u32) -> Option<[u32; 2]> {
    (id == GLYPH).then_some([43, 56])
}
const SIZE: [u32; 2] = [1080, 2400];

#[test]
fn content_comes_from_the_colors_and_phase_at_every_stripe_boundary() {
    for (extent, scale) in [
        ([360, 800], 1.),
        ([720, 1600], 2.),
        (SIZE, 3.),
        ([1440, 3200], 4.),
    ] {
        let mut gate = run();
        for seq in (1u16..=129).chain([0xa345, 65535]) {
            let serial = 65535 - u32::from(seq);
            let real_frame = u64::from(seq) + 0x1_0000_0000;
            let packet = body(&layers(seq, extent, scale, seq % 2 == 0), extent, serial);
            let line = gate
                .completed(&packet, target(real_frame, extent), glyph)
                .unwrap();
            assert_eq!(
                line,
                format!("IWGPU/Run-081/1234abc00000d00d/{real_frame}/{seq}/{seq}")
            );
        }
    }
}

#[test]
fn no_token_no_hardware_or_no_ready_generation_cannot_arm() {
    for token in [
        "",
        "01234567890123456",
        "bad/run",
        "n\nx",
        "a\0b",
        " space",
        "é",
        "a_b",
    ] {
        assert!(ClassicRun::new(token, DEVICE, GEN).is_none());
    }
    assert!(ClassicRun::new("0123456789-Azabc", DEVICE, GEN).is_some());
    assert!(ClassicRun::new("run", DEVICE, 0).is_none());
    for device in [
        "",
        "llvmpipe Vulkan 1.3",
        "Adreno",
        "Adreno | mock | 1234:5 Vulkan 1.2",
        "SwiftShader Adreno | mock | 5143:5 Vulkan 1.2",
    ] {
        assert!(ClassicRun::new("run", device, GEN).is_none());
    }
    // Exercise the actual helper opt-in without changing another test's env.
    // No ordinary host/device identity can arm this call, even with a run set.
    assert!(ClassicRun::from_env("llvmpipe", GEN).is_none());
}

#[test]
fn completed_iwc1_frame_is_consumed_once_and_generation_is_pinned() {
    let mut gate = run();
    let scene = |n| body(&layers(n, SIZE, 3., true), SIZE, 900);
    let f = |n| target(n, SIZE);
    assert!(gate.completed(&scene(40), f(0), glyph).is_none());
    assert!(gate.completed(&scene(40), f(7), glyph).is_some());
    assert!(gate.completed(&scene(41), f(7), glyph).is_none());
    assert!(gate.completed(&scene(41), f(6), glyph).is_none());
    assert!(gate.completed(&scene(39), f(8), glyph).is_none());
    assert!(gate.completed(&scene(40), f(9), glyph).is_none());
    assert!(gate.completed(&scene(0), f(10), glyph).is_none());
    assert!(gate.completed(&scene(41), f(10), glyph).is_none());
    assert!(gate.completed(&scene(42), f(11), glyph).is_some()); // do not manufacture seq 41
    let changed = CompletedFrame {
        generation: GEN + 1,
        ..f(12)
    };
    assert!(gate.completed(&scene(43), changed, glyph).is_none());
    assert!(gate.completed(&scene(44), f(13), glyph).is_none());
    assert!(run()
        .completed(
            &scene(1),
            CompletedFrame {
                generation: 0,
                ..f(1)
            },
            glyph
        )
        .is_none());
}

#[test]
fn requires_full_matching_ahb_crop_canvas_and_destination() {
    let p = body(&layers(7, SIZE, 3., true), SIZE, 99);
    let f = target(1, SIZE);
    let smaller_canvas = CompletedFrame {
        canvas: [360, 800],
        destination: [0, 0, 360, 800],
        ..f
    };
    assert!(run().completed(&p, smaller_canvas, glyph).is_some());
    for bad in [
        CompletedFrame {
            crop: [1, 0, 1080, 2400],
            ..f
        },
        CompletedFrame {
            crop: [0, 0, 1080, 2399],
            ..f
        },
        CompletedFrame {
            destination: [0, 0, 360, 799],
            ..smaller_canvas
        },
        CompletedFrame {
            destination: [2, 5, 1080, 2400],
            ..f
        },
        CompletedFrame {
            destination: [0, 0, 320, 800],
            canvas: [320, 800],
            ..f
        },
        CompletedFrame {
            canvas: [0, 0],
            destination: [0; 4],
            ..f
        },
        target(1, [1440, 3200]),
        target(1, [0, 0]),
        target(1, [2400, 1080]),
    ] {
        assert!(run().completed(&p, bad, glyph).is_none());
    }
}

#[test]
fn truncated_empty_unknown_and_readback_packets_do_not_match() {
    let p = body(&layers(1, SIZE, 3., false), SIZE, 850);
    for n in [0, 19, 20, 119, p.len() - 1] {
        assert!(run().completed(&p[..n], target(1, SIZE), glyph).is_none());
    }
    for (offset, val) in [(8, u32::MAX), (8, 0), (8, 10), (12, 0), (12, 2), (20, 19)] {
        let mut q = p.clone();
        q[offset..offset + 4].copy_from_slice(&val.to_le_bytes());
        assert!(run().completed(&q, target(1, SIZE), glyph).is_none());
    }
    let mut extra = p;
    extra.push(0);
    assert!(run().completed(&extra, target(1, SIZE), glyph).is_none());
}

#[test]
fn mixed_phase_wrong_order_missing_or_occluding_layers_do_not_match() {
    let seq = 0x8035;
    let original = layers(seq, SIZE, 3., true);
    let blur = original.iter().position(|d| d.kind == 4).unwrap();
    let image = original.iter().position(|d| d.kind == 2).unwrap();
    let cell = image + 1;
    let rejected = |ds: &[Layer]| {
        assert!(run()
            .completed(&body(ds, SIZE, 3), target(7, SIZE), glyph)
            .is_none())
    };
    for n in [1, blur - 1, blur, image - 1, image, cell, cell + 19] {
        let mut ds = original.clone();
        ds.remove(n);
        rejected(&ds);
    }
    for (a, b) in [
        (2, 3),
        (blur, blur - 1),
        (blur, image),
        (image - 1, image),
        (cell, cell + 1),
    ] {
        let mut ds = original.clone();
        ds.swap(a, b);
        rejected(&ds);
    }
    for pos in [blur, blur + 1, image, cell + 5, original.len()] {
        let mut ds = original.clone();
        ds.insert(pos, original[0].clone());
        rejected(&ds);
    }
    for n in [blur, image, cell + 3] {
        let mut ds = original.clone();
        ds.insert(n, original[n].clone());
        rejected(&ds);
    }
    // Plausible code with valid sync, colors and geometry, but *previous* stripes.
    let mut stale = layers(seq - 1, SIZE, 3., true);
    let start = stale.len() - 20;
    stale[start..].clone_from_slice(&original[cell..]);
    rejected(&stale);
    let mut ds = original.clone();
    ds[blur + 1].rgba[3] = 1.;
    rejected(&ds); // opaque toolbar
    for i in [0, 1, 18, 19] {
        let mut ds = original.clone();
        let v = 1. - ds[cell + i].rgba[0];
        ds[cell + i].rgba = [v, v, v, 1.];
        rejected(&ds);
    }
    let mut ds = original.clone();
    ds[2].rgba.swap(0, 2);
    rejected(&ds);
    let mut ds = original.clone();
    ds[image - 1].rgba = [0., 0., 0., 1.];
    rejected(&ds);
    let mut ds = original.clone();
    ds[cell + 7].rgba[1] = 0.5;
    rejected(&ds);
}

#[test]
fn opacity_masks_clip_uv_and_unresolved_foreground_fail_closed() {
    let original = layers(80, SIZE, 3., false);
    let blur = original.iter().position(|d| d.kind == 4).unwrap();
    let image = original.iter().position(|d| d.kind == 2).unwrap();
    let cell = image + 1;
    let rejected = |ds: &[Layer]| {
        assert!(run()
            .completed(&body(ds, SIZE, 1), target(1, SIZE), glyph)
            .is_none())
    };
    for index in [2, blur, image - 1, image, cell + 6] {
        for opacity in [0., 0.2, f32::NAN] {
            let mut ds = original.clone();
            ds[index].opacity = opacity;
            rejected(&ds);
        }
        let mut ds = original.clone();
        ds[index].mask = ds[index].dst;
        ds[index].corner = 9.;
        rejected(&ds);
        let mut ds = original.clone();
        ds[index].clip[2] = 0.;
        rejected(&ds);
        let mut ds = original.clone();
        ds[index].clip = ds[index].dst;
        ds[index].clip[2] *= 0.9;
        rejected(&ds);
        let mut ds = original.clone();
        ds[index].dst[1] += 2.;
        rejected(&ds);
    }
    for sigma in [0., 0.0001, 65., 128.5, f32::INFINITY, f32::NAN] {
        let mut ds = original.clone();
        ds[blur].sigma = sigma;
        rejected(&ds);
    }
    let mut ds = original.clone();
    ds[blur].kind = 3;
    ds[blur].rgba = [0.; 4];
    rejected(&ds); // gaussianBlur without UIKit's following colorSaturate
    for rgba in [
        [0.; 4],
        [1.0, 0., 0., 0.],  // kind 4 with an identity saturation stage
        [1.75, 0., 0., 0.], // another material; valid wire, wrong for this fixture
        [1.8001, 0., 0., 0.],
        [4.5, 0., 0., 0.],
        [1.8, 0., 0., 1.],
        [f32::NAN, 0., 0., 0.],
    ] {
        let mut ds = original.clone();
        ds[blur].rgba = rgba;
        rejected(&ds);
    }
    let mut ds = original.clone();
    ds[image].uv[2] = 0.5;
    rejected(&ds);
    let mut ds = original.clone();
    ds[image].texture = 0;
    rejected(&ds);
    let mut ds = original.clone();
    ds[image].texture += 1;
    rejected(&ds);
    let p = body(&original, SIZE, 9);
    assert!(run().completed(&p, target(1, SIZE), |_| None).is_none());
}

#[test]
fn native_label_is_a_left_anchored_live_43_by_56_image() {
    let original = layers(17, SIZE, 3., false);
    let image = original.iter().position(|d| d.kind == 2).unwrap();
    let label = original[image - 1].dst;
    let native = original[image].dst;
    assert_eq!(native[2..], [129., 168.]);
    assert_eq!(label[2..], [129.6, 168.]);
    let p = body(&original, SIZE, 42);
    for wrong in [[0, 0], [42, 56], [43, 55], [56, 43]] {
        assert!(run()
            .completed(&p, target(1, SIZE), |_| Some(wrong))
            .is_none());
    }
    for dst in [
        label,
        [
            native[0] + (label[2] - native[2]) * 0.5,
            native[1],
            native[2],
            native[3],
        ],
    ] {
        let mut ds = original.clone();
        ds[image].dst = dst;
        assert!(run()
            .completed(&body(&ds, SIZE, 42), target(1, SIZE), glyph)
            .is_none());
    }
    let other = [540, 900]; // not the known 360x800-point layout at 1x
    assert!(run()
        .completed(
            &body(&layers(17, other, 1., false), other, 42),
            target(1, other),
            glyph
        )
        .is_none());
}

#[test]
fn native_scale_label_keeps_its_point_bounds_and_live_texture_identity() {
    for (size, scale, texels, density) in [
        (SIZE, 3., [130, 168], 3.),
        ([1440, 3200], 4., [173, 224], 4.),
        (SIZE, 3., [173, 224], 4.), // native @4 backing on a @3 output
    ] {
        let mut draws = layers(17, size, scale, true);
        draws.remove(0); // native scene begins with the stripes
        let image = draws.iter().position(|d| d.kind == TEXTURE).unwrap() - 1;
        let label = draws.remove(image).dst; // tint, then the native label image
        draws[image].dst = [
            label[0],
            label[1],
            texels[0] as f32 / density * scale as f32,
            label[3],
        ];
        let verify = |draws: &[Layer], extent| {
            run().completed(&body(draws, size, 42), target(7, size), |id| {
                (id == GLYPH).then_some(extent)
            })
        };
        assert!(verify(&draws, texels).is_some());
        assert!(verify(&draws, [texels[0] - 1, texels[1]]).is_none());
        assert!(verify(&draws, [43, 56]).is_none());
        let native_width = draws[image].dst[2];
        draws[image].dst[2] = label[2]; // stretched to bounds, unlike gravity=left
        assert!(verify(&draws, texels).is_none());
        draws[image].dst[2] = native_width;
        draws[image].clip[2] -= 1.;
        assert!(verify(&draws, texels).is_none());
    }
}

#[test]
fn captured_23g90_label_texture_follows_the_toolbar_tint_directly() {
    // Only op20 geometry/colors from the owned ClassicToolbarProbe, not op10
    // image bytes. The captured PC output is READBACK and must not emit.
    let capture = include_bytes!("classic-23g90-readback.op20");
    let size = [1440, 3200];
    let source = |id| (id == 1).then_some([43, 56]); // captured IW_TEXTURE metadata
    assert!(run().completed(capture, target(7, size), source).is_none());
    let mut scanout = capture.to_vec();
    scanout[12..16].copy_from_slice(&1u32.to_le_bytes()); // simulated successful test scanout
    assert_eq!(
        run()
            .completed(&scanout, target(7, size), source)
            .as_deref(),
        Some("IWGPU/Run-081/1234abc00000d00d/7/1/1")
    );
    assert!(run()
        .completed(&scanout, target(7, size), |_| None)
        .is_none());

    // A label-sized image alone is ambiguous: enforce its slightly wider
    // parent clip, the precise translucent bar, and the actual draw order.
    for (draw, field, value) in [(11, 8, 172.), (10, 21, 0.31), (10, 21, 1.), (10, 18, 0.99)] {
        let mut wrong = scanout.clone();
        let offset = 20 + draw * RECORD + 4 * field;
        wrong[offset..offset + 4].copy_from_slice(&f32::to_le_bytes(value));
        assert!(run().completed(&wrong, target(7, size), source).is_none());
    }
    let mut missing_tint = scanout.clone();
    missing_tint.drain(20 + 10 * RECORD..20 + 11 * RECORD);
    missing_tint[8..12].copy_from_slice(&31u32.to_le_bytes());
    assert!(run()
        .completed(&missing_tint, target(7, size), source)
        .is_none());

    // Earlier controls contain a distinct label-size solid. Removing it
    // cannot turn their otherwise indistinguishable tail into a native frame.
    let mut extra_root = scanout.clone();
    let mut root = scanout[20 + 10 * RECORD..20 + 11 * RECORD].to_vec();
    for (field, value) in [(2, 0.), (3, 0.), (4, 1440.), (5, 3200.)] {
        root[field * 4..field * 4 + 4].copy_from_slice(&f32::to_le_bytes(value));
    }
    extra_root.splice(20..20, root);
    extra_root[8..12].copy_from_slice(&33u32.to_le_bytes());
    assert!(run()
        .completed(&extra_root, target(7, size), source)
        .is_none());
}
