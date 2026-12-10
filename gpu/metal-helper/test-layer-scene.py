#!/usr/bin/env python3
"""IWM2/20 over a real helper socket: check retained contents, material and paint order."""
import argparse
import importlib.util
import os
from pathlib import Path
import re
import socket
import struct
import subprocess
import tempfile
import time

import numpy as np


ROOT = Path(__file__).resolve().parents[2]
spec = importlib.util.spec_from_file_location("pixel_oracle", ROOT / "gpu/backdrop/check-evidence.py")
oracle = importlib.util.module_from_spec(spec)
spec.loader.exec_module(oracle)
W, H = oracle.W, oracle.H
FULL = (0, 0, W, H)
ZERO = (0, 0, 0, 0)
UNIT = (0, 0, 1, 1)
HDR = struct.Struct("<6I")
SCENE = struct.Struct("<5I")
DRAW = struct.Struct("<2I23f")


def recv(s, n):
    data = bytearray()
    while len(data) < n:
        part = s.recv(n-len(data))
        if not part:
            raise RuntimeError("unexpected helper EOF")
        data.extend(part)
    return bytes(data)


def request(s, op, body=b"", reject=False):
    version = 1 if op <= 8 else 2
    magic = (0x314d5749, 0x324d5749)[version-1]
    s.sendall(HDR.pack(magic, version, op, len(body), 0, 0) + body)
    m, v, o, n, status, flags = HDR.unpack(recv(s, HDR.size))
    assert (m, v, o, flags) == (magic, version, op, 0) and n <= 64 << 20
    reply = recv(s, n)
    if reject:
        assert status != 0, "invalid request unexpectedly accepted"
    else:
        assert status == 0, reply.decode(errors="replace")
    return reply


def draw(kind, texture=0, dst=FULL, clip=FULL, mask=ZERO, uv=ZERO, color=ZERO, opacity=1, radius=0, sigma=0):
    return DRAW.pack(kind, texture, *dst, *clip, *mask, *uv, *color, opacity, radius, sigma)


def packet(commands, frame=1, output=0):
    return SCENE.pack(W, H, len(commands), output, frame) + b"".join(commands)


def upload(s, rgba):
    h, w, _ = rgba.shape
    bgra = rgba[..., [2, 1, 0, 3]].copy()
    reply = request(s, 10, struct.pack("<3I", 80, w, h) + bgra.tobytes())
    identifier, = struct.unpack("<I", reply)
    return identifier


def register_matrix(s, matrix):
    reply = request(s, 21, struct.pack("<20f", *matrix))
    identifier, = struct.unpack("<I", reply)
    assert 1 <= identifier <= (1 << 24)
    return identifier


def check_upload_and_vibrant_batches(s):
    release = lambda handle: request(s, 7, struct.pack('<I', handle))
    matrix = register_matrix(s, AIDOKU_MATRIX)
    y, x = np.mgrid[:H, :W]
    base = np.stack([x % 197, y % 113, (x + y) % 211, np.full_like(x, 255)], axis=-1).astype('uint8')
    bg = upload(s, base)
    # First-use uploads include both wire formats and a cancelled slice between live ones.
    cancelled = upload(s, base[:19, :13])
    mask = np.zeros((8, 8, 4), dtype=np.uint8)
    mask[..., 3] = np.arange(64).reshape(8, 8) * 4
    icon, = struct.unpack('<I', request(s, 10, struct.pack('<3I', 70, 8, 8) + mask.tobytes()))
    release(cancelled)
    request(s, 20, packet([draw(2, cancelled, uv=UNIT)]), reject=True)
    # This Metal pass fails *after* uploads are recorded, before queue submission.
    # Retrying with a valid consumer must still upload the retained bytes.
    missing_pso = struct.pack('<4I4f8I6fI', 1, 1, 2, 1, 0, 0, 0, 1,
                              0xffff, 3, 0, 3, 0, 0, 1, 1, 0, 0, 1, 1, 0, 1, 0)
    request(s, 12, missing_pso, reject=True)
    assert np.array_equal(render(s, [draw(2, bg, uv=UNIT)]), base)

    def glyph(left, top):
        dst = (left + .25, top - .375, 18.5, 15.75)
        return draw(5, icon, dst=dst, clip=(left+2, top, 15, 15), mask=dst,
                    uv=(.1, .06, .83, .91), color=(matrix, 1, 0, 0), opacity=.86, radius=4)

    disjoint = [glyph(8 + 22*i, 9 + 35*(i % 3)) for i in range(8)]
    # The last mask overlaps a non-adjacent earlier mask. The solid also changes
    # the base of a later mask even though no mask writes that solid's area.
    overlap = glyph(8, 12)
    under = draw(1, dst=(51, 75, 12, 12), color=(.21, .5, .76, .8))
    for paints in [disjoint, disjoint + [overlap], disjoint[:1] + [under] + disjoint[1:]]:
        actual = render(s, [draw(2, bg, uv=UNIT)] + paints)
        reference = base
        for item in paints:
            # Force each mask to read its own immediately preceding completed frame.
            prior = upload(s, reference)
            reference = render(s, [draw(2, prior, uv=UNIT), item])
            release(prior)
        assert np.any(reference != base)
        assert np.array_equal(actual, reference), 'batched vibrant differs from sequential GPU pixels'
    single = render(s, [draw(2, bg, uv=UNIT), overlap])
    assert np.any(single[13:22, 12:22] != render(s, [draw(2, bg, uv=UNIT)] + disjoint + [overlap])[13:22, 12:22])
    release(icon)
    release(bg)
    request(s, 20, packet([disjoint[0]]), reject=True)

    # Distinct live uploads cross the 2 MiB page boundary. Check every texel at
    # native resolution (including red/blue order), then release immediately.
    yy, xx = np.mgrid[:193, :317]
    for frame in range(2):
        textures, draws, planes = [], [], []
        for i in range(10):
            rgba = np.stack([(xx+i+frame) % 251, (yy+i) % 227, (xx+yy+i) % 241,
                             np.full_like(xx, 255)], axis=-1).astype('uint8')
            fmt = 70 if i % 2 else 80
            bgra = rgba[..., [2, 1, 0, 3]]
            content = (bgra if fmt == 80 else rgba).tobytes()
            tid, = struct.unpack('<I', request(s, 10, struct.pack('<3I', fmt, 317, 193) + content))
            textures.append(tid)
            region = (0, i*193, 317, 193)
            draws.append(draw(2, tid, dst=region, clip=region, uv=UNIT))
            planes.append(bgra.tobytes())
        if frame:
            request(s, 8)  # explicit sync also consumes pending uploads without a scene
        got = request(s, 20, SCENE.pack(317, 1930, 10, 0, 500+frame) + b''.join(draws))
        assert got == b''.join(planes)
        for tid in reversed(textures):
            release(tid)
    print('PASS: disjoint, overlapping and interleaved vibrant paints byte-exact against sequential Vulkan; '
          'cancelled, multipage RGBA/BGRA uploads and immediate releases exact')


def bench_layer_batches(s, frames):
    print('GPU:', request(s, 1).decode())
    matrix = register_matrix(s, AIDOKU_MATRIX)
    pixels = bytes((40, 100, 160, 200)) * (64 * 32)
    def texture(payload):
        return struct.unpack('<I', request(s, 10, struct.pack('<3I', 80, 64, 32) + payload))[0]
    resident = [texture(pixels) for _ in range(48)]
    canvas = (0, 0, 360, 800)
    static = [draw(1, dst=(0, 44*i, 360, 43), clip=canvas, color=(.24, .38, .52, 1)) for i in range(19)]
    masks = [draw(5, resident[i], dst=(5+31*i, 747, 25, 30), clip=canvas, uv=UNIT,
                  color=(matrix, 1, 0, 0)) for i in range(11)]
    times = []
    for i in range(8 + frames):
        t0 = time.perf_counter_ns()
        updates = [texture(bytes((i % 193,)) + pixels[1:]) for _ in range(17)]
        t1 = time.perf_counter_ns()
        images = [draw(2, t, dst=(8+72*(j%5), (j//5)*54, 64, 32), clip=canvas, uv=UNIT)
                  for j, t in enumerate(resident + updates)]
        commands = static + images + [draw(3, dst=(0, 738, 360, 62), clip=canvas, sigma=12)] + masks
        request(s, 20, SCENE.pack(360, 800, len(commands), 0, i+1) + b''.join(commands))
        t2 = time.perf_counter_ns()
        for tid in updates: request(s, 7, struct.pack('<I', tid))
        t3 = time.perf_counter_ns()
        if i >= 8: times.append([t1-t0, t2-t1, t3-t2, t3-t0])
    print(f'{frames} host socket frames, 360x800 BGRA readback, 96 draws, 65 textures, '
          '1 backdrop, 11 vibrant, 17 uploads/releases; columns: upload / scene+readback / release / total (ms)')
    for p in (50, 95):
        print(f'p{p}:', np.round(np.percentile(times, p, axis=0)/1e6, 3))


def render(s, commands, frame=1):
    reply = request(s, 20, packet(commands, frame))
    return np.frombuffer(reply, np.uint8).reshape(H, W, 4)[..., [2, 1, 0, 3]].copy()


AIDOKU_MATRIX_BITS = (
    0x3f99ba5e, 0xbf1670b0, 0xbde82060, 0x00000000, 0x3dcccccd,
    0xbe98fbca, 0x3f69bd51, 0xbde9fb61, 0x00000000, 0x3dcccccd,
    0xbe99728a, 0xbf1617a0, 0x3fb16873, 0x00000000, 0x3dcccccd,
    0x00000000, 0x00000000, 0x00000000, 0x3f800000, 0x00000000,
)
AIDOKU_MATRIX = tuple(struct.unpack("<20f", struct.pack("<20I", *AIDOKU_MATRIX_BITS)))


def vibrant_reference(base, matrix, coverage):
    """Independent straight-space 4x5 color matrix + premultiply + coverage mix oracle."""
    m = np.array(matrix, dtype=np.float64).reshape(4, 5)
    alpha = base[..., 3:4]
    straight_rgb = np.divide(base[..., :3], alpha, out=np.zeros_like(base[..., :3]), where=alpha > 0)
    straight_rgb = np.minimum(straight_rgb, 1.0)
    straight = np.concatenate([straight_rgb, alpha], axis=2)
    t = straight @ m[:, :4].T + m[:, 4]
    out_a = np.clip(t[..., 3:4], 0.0, 1.0)
    transformed = np.concatenate([np.clip(t[..., :3], 0.0, 1.0) * out_a, out_a], axis=2)
    k = np.clip(coverage, 0.0, 1.0)
    return (1.0 - k) * base + k * transformed


def vibrant_over_reference(base, matrix, coverage):
    """Mode 2: the filtered layer M(backdrop) (alpha from M) over the backdrop, by coverage."""
    m = np.array(matrix, dtype=np.float64).reshape(4, 5)
    alpha = base[..., 3:4]
    straight_rgb = np.divide(base[..., :3], alpha, out=np.zeros_like(base[..., :3]), where=alpha > 0)
    straight = np.concatenate([np.minimum(straight_rgb, 1.0), alpha], axis=2)
    t = straight @ m[:, :4].T + m[:, 4]
    out_a = np.clip(t[..., 3:4], 0.0, 1.0)
    transformed = np.concatenate([np.clip(t[..., :3], 0.0, 1.0) * out_a, out_a], axis=2)
    k = np.clip(coverage, 0.0, 1.0)
    return k * transformed + (1.0 - k * out_a) * base


def vibrant_sw_reference(base_u8, matrix, mask_a_u8):
    """Exact 23G90 CA::OGL::SW::tex_color_matrix_4x4_bias + tex_mix (8-bit quantized)."""
    m = np.array(matrix, dtype=np.float32).reshape(4, 5)
    a_u8 = base_u8[..., 3].astype(np.int32)
    nz = a_u8 > 0
    a_f = a_u8.astype(np.float32) * np.float32(1.0 / 255.0)
    inv_a = np.where(nz, 1.0 / np.where(nz, a_u8.astype(np.float32), 1.0), 0.0)
    r = base_u8[..., 0].astype(np.float32) * inv_a
    g = base_u8[..., 1].astype(np.float32) * inv_a
    b = base_u8[..., 2].astype(np.float32) * inv_a
    straight = np.stack([r, g, b, a_f], axis=-1)
    t = straight @ m[:, :4].T + m[:, 4]
    out_a = np.floor(np.clip(t[..., 3:4], 0.0, 1.0) * 255.0 + 0.5).astype(np.int32)
    out_rgb = np.floor(np.clip(t[..., :3] * t[..., 3:4], 0.0, 1.0) * 255.0 + 0.5).astype(np.int32)
    tmp = np.where(nz[..., None], np.concatenate([out_rgb, out_a], axis=-1), 0)
    base_i = base_u8.astype(np.int32)
    return (base_i + (((tmp - base_i) * (mask_a_u8[..., None].astype(np.int32) + 1)) >> 8)).astype(np.uint8)


def check_vibrant_color_matrix(s, out, foreground, fg_plane):
    """Verify IWM2 op21 + op20 kind5 vibrantColorMatrix math, paint order, masking and controls."""
    aidoku_id = register_matrix(s, AIDOKU_MATRIX)
    # Op 7 must reject releasing a matrix handle and keep the matrix usable.
    request(s, 7, struct.pack("<I", aidoku_id), reject=True)

    # Rich multi-band base with opaque, translucent, black, white, saturated and empty pixels.
    y, x = np.mgrid[:H, :W]
    palette = np.array([
        [0, 0, 0, 0],
        [255, 255, 255, 255],
        [0, 0, 0, 255],
        [236, 236, 240, 255],
        [255, 0, 0, 255],
        [0, 180, 255, 255],
        [128, 0, 0, 128],     # saturated translucent: unclamped Aidoku R > 1 -> must keep RGB <= A
        [20, 110, 90, 170],
        [180, 140, 24, 210],
    ], dtype=np.uint8)
    base_pixels = palette[(x // 16 + y // 14) % len(palette)].copy()
    base_tex = upload(s, base_pixels)
    below_no_backdrop = [draw(2, base_tex, uv=UNIT)]
    base_img = render(s, below_no_backdrop) / 255.0
    assert np.array_equal(oracle.byte_image(base_img), base_pixels)

    # 1) NO prior BACKDROP record: exact measured Aidoku/Feather matrix + quantized 8-bit alpha ramp.
    ramp = np.array([0, 1, 17, 64, 127, 128, 191, 254, 255], dtype=np.uint8)
    icon_w, icon_h = 90, 64
    iy, ix = np.mgrid[:icon_h, :icon_w]
    alpha_pattern = ramp[(ix // 10) % len(ramp)]
    alpha_pattern[iy < 8] = 0
    alpha_pattern[(iy >= 24) & (iy < 40) & (ix >= 20) & (ix < 70)] = 255

    def make_icon(rgb_fill):
        arr = np.zeros((icon_h, icon_w, 4), dtype=np.uint8)
        arr[..., 3] = alpha_pattern
        for c in range(3):
            arr[..., c] = ((rgb_fill[c] * alpha_pattern.astype(np.uint16) + 127) // 255).astype(np.uint8)
        return arr

    icon_black = upload(s, make_icon((0, 0, 0)))
    icon_white = upload(s, make_icon((255, 255, 255)))
    icon_red = upload(s, make_icon((255, 40, 20)))
    dst = (24, 20, icon_w, icon_h)
    v_black = draw(5, icon_black, dst=dst, clip=FULL, uv=UNIT, color=(aidoku_id, 1, 0, 0))
    v_white = draw(5, icon_white, dst=dst, clip=FULL, uv=UNIT, color=(aidoku_id, 1, 0, 0))
    v_red = draw(5, icon_red, dst=dst, clip=FULL, uv=UNIT, color=(aidoku_id, 1, 0, 0))

    res_black = render(s, below_no_backdrop + [v_black], frame=201)
    res_white = render(s, below_no_backdrop + [v_white], frame=202)
    res_red = render(s, below_no_backdrop + [v_red], frame=203)
    assert np.array_equal(res_black, res_white), "icon RGB leaked into vibrantColorMatrix output"
    assert np.array_equal(res_black, res_red), "icon RGB leaked into vibrantColorMatrix output"

    cov_plane = np.zeros((H, W, 1), dtype=np.float64)
    cov_plane[20:20 + icon_h, 24:24 + icon_w, 0] = alpha_pattern / 255.0
    expected_no_bd = vibrant_reference(base_img, AIDOKU_MATRIX, cov_plane)
    actual_no_bd = res_black / 255.0
    roi = cov_plane[..., 0] > 0
    err = oracle.errors(actual_no_bd, expected_no_bd, roi)
    assert err["max"] <= 1, f"Aidoku vibrant matrix mismatch: {err}"
    assert oracle.errors(actual_no_bd, base_img, ~roi)["max"] == 0, "uncovered pixels changed"
    assert np.all(res_black[..., :3] <= res_black[..., 3:4]), "invalid premultiplied output RGB > A"

    # Cross-check against 23G90 SW tex_color_matrix_4x4_bias + tex_mix on opaque pixels.
    sw_mask = np.zeros((H, W), dtype=np.uint8)
    sw_mask[20:20 + icon_h, 24:24 + icon_w] = alpha_pattern
    sw_ref = vibrant_sw_reference(base_pixels, AIDOKU_MATRIX, sw_mask)
    opaque_roi = roi & (base_pixels[..., 3] == 255)
    sw_diff = np.abs(res_black.astype(int) - sw_ref.astype(int))[opaque_roi]
    assert int(sw_diff.max()) <= 1, f"GPU vs 23G90 SW opaque mismatch: max={sw_diff.max()}"

    # Reject wrong hypotheses: white-tinted icon, source-over red icon, or unchanged base.
    fake_white = render(s, below_no_backdrop + [draw(2, icon_white, dst=dst, clip=FULL, uv=UNIT)]) / 255.0
    assert oracle.errors(actual_no_bd, fake_white, roi)["mae"] > 10
    assert oracle.errors(actual_no_bd, base_img, roi)["mae"] > 10
    print(f"Vibrant Aidoku/Feather (precedingBackdrop=0) GPU/oracle={err} vs_SW_max={int(sw_diff.max())}")

    # 2) Identity 4x5 matrix must leave every pixel (opaque and translucent, all alpha) bit-exact.
    identity = (
        1, 0, 0, 0, 0,
        0, 1, 0, 0, 0,
        0, 0, 1, 0, 0,
        0, 0, 0, 1, 0,
    )
    ident_id = register_matrix(s, identity)
    ident_out = render(
        s,
        below_no_backdrop + [draw(5, icon_red, dst=dst, clip=FULL, uv=UNIT, color=(ident_id, 1, 0, 0))],
    )
    assert np.array_equal(ident_out, base_pixels), "identity vibrant matrix rounded a pixel"

    # 3) General 3x5 RGB + non-identity alpha row (cross-channel, biases, m45>0 on empty pixel, clamping).
    alpha_row_matrix = (
        0.2, 0.7, -0.3, 0.1, 0.25,
        -0.4, 0.5, 0.8, 0.0, 0.15,
        0.9, -0.2, 0.3, 0.2, -0.05,
        0.15, -0.1, 0.05, 0.6, 0.35,
    )
    alpha_mat_id = register_matrix(s, alpha_row_matrix)
    alpha_out = render(
        s,
        below_no_backdrop + [draw(5, icon_black, dst=dst, clip=FULL, uv=UNIT, color=(alpha_mat_id, 1, 0, 0))],
    )
    expected_alpha = vibrant_reference(base_img, alpha_row_matrix, cov_plane)
    err_alpha = oracle.errors(alpha_out / 255.0, expected_alpha, roi)
    assert err_alpha["max"] <= 1, f"4x5 alpha-row matrix mismatch: {err_alpha}"
    assert oracle.errors(alpha_out / 255.0, base_img, ~roi)["max"] == 0
    assert np.all(alpha_out[..., :3] <= alpha_out[..., 3:4]), "alpha-row matrix violated RGB <= A"
    # Verify m45=0.35 actually produced visible premultiplied alpha on originally empty (0,0,0,0) pixels.
    empty_covered = roi & (base_pixels[..., 3] == 0) & (cov_plane[..., 0] == 1.0)
    assert empty_covered.any() and np.all(alpha_out[empty_covered, 3] >= 88), "m45 bias did not affect empty base"
    print(f"Vibrant general 4x5 (RGB + alpha row) GPU/oracle={err_alpha}")

    # 3b) Mode 2 (scene-vibrant-over-v1, _UIShadowView): M(backdrop) source-over by coverage.
    shadow_matrix = (
        0.671875, -0.171875, 0.078125, 0, 0,
        -0.09375, 0.578125, 0.078125, 0, 0.015625,
        -0.09375, -0.171875, 0.828125, 0, 0,
        -0.234375, -0.453125, -0.09375, 1, 0,
    )
    for name, matrix in (("alpha-row", alpha_row_matrix), ("UIShadowView", shadow_matrix)):
        mat_id = register_matrix(s, matrix)
        over_out = render(
            s,
            below_no_backdrop + [draw(5, icon_black, dst=dst, clip=FULL, uv=UNIT, color=(mat_id, 2, 0, 0))],
        )
        err_over = oracle.errors(over_out / 255.0, vibrant_over_reference(base_img, matrix, cov_plane), roi)
        assert err_over["max"] <= 1, f"vibrant source-over {name} mismatch: {err_over}"
        assert oracle.errors(over_out / 255.0, base_img, ~roi)["max"] == 0
        print(f"Vibrant source-over {name} GPU/oracle={err_over}")

    # 4) Destination WITH prior Gaussian+colorSaturate BACKDROP + tint SOLID + vibrant + foreground IMAGE.
    bar_geom = dict(dst=(16, 12, 160, 100), clip=(20, 16, 152, 92), mask=(16, 12, 160, 100), radius=14, opacity=0.92)
    bd = draw(4, sigma=5, color=(1.8, 0, 0, 0), **bar_geom)
    tint = draw(1, color=(0.94, 0.95, 0.98, 0.32), **bar_geom)
    pre_vibrant = render(s, below_no_backdrop + [bd, tint]) / 255.0
    over_bd = render(s, below_no_backdrop + [bd, tint, v_black, foreground]) / 255.0
    expected_over_bd = oracle.over(fg_plane, vibrant_reference(pre_vibrant, AIDOKU_MATRIX, cov_plane))
    err_bd = oracle.errors(over_bd, expected_over_bd, roi)
    assert err_bd["max"] <= 1, f"Vibrant over backdrop mismatch: {err_bd}"
    assert oracle.errors(over_bd, fg_plane, fg_plane[..., 3] == 1)["max"] == 0, "foreground after vibrant changed"
    wrong_order = render(s, below_no_backdrop + [v_black, bd, tint, foreground]) / 255.0
    assert oracle.errors(over_bd, wrong_order, roi)["mae"] > 4, "vibrant paint order indistinguishable"
    print(f"Vibrant over Gaussian+Saturate+Tint + foreground GPU/oracle={err_bd}")

    # 5) Overlapping VIBRANT_MASK records in paint order (second transforms output of first).
    dst2 = (44, 30, icon_w, icon_h)
    v_second = draw(5, icon_black, dst=dst2, clip=FULL, uv=UNIT, color=(alpha_mat_id, 1, 0, 0))
    cov2 = np.zeros((H, W, 1), dtype=np.float64)
    cov2[30:30 + icon_h, 44:44 + icon_w, 0] = alpha_pattern / 255.0
    step1 = render(s, below_no_backdrop + [v_black]) / 255.0
    step2 = render(s, below_no_backdrop + [v_black, v_second]) / 255.0
    expected_overlap = vibrant_reference(step1, alpha_row_matrix, cov2)
    overlap_roi = (cov_plane[..., 0] > 0) & (cov2[..., 0] > 0)
    assert overlap_roi.any()
    assert oracle.errors(step2, expected_overlap, overlap_roi)["max"] <= 1
    assert oracle.errors(step2, vibrant_reference(base_img, alpha_row_matrix, cov2), overlap_roi)["mae"] > 5

    # 6) Rounded corner mask + fractional clip + partial opacity + UV subrect on partially clipped dst.
    # Build an 80x80 atlas where ONLY the center 40x40 subrect (uv=(0.25,0.25,0.5,0.5)) has our pattern,
    # while the outer border has inverted alpha so any UV offset/scale bug immediately fails.
    atlas_icon = np.zeros((80, 80, 4), dtype=np.uint8)
    atlas_icon[..., 3] = 255
    sub_y, sub_x = np.mgrid[:40, :40]
    sub_alpha = np.where((sub_x // 8 + sub_y // 8) % 2 == 0, 220, 60).astype(np.uint8)
    atlas_icon[20:60, 20:60, 3] = sub_alpha
    atlas_icon[..., 0] = atlas_icon[..., 3]  # arbitrary premultiplied red
    sub_tex = upload(s, atlas_icon)
    # dst is 40x40 at (50, 40) (1:1 texel mapping to the 40x40 subrect), clipped & rounded-masked.
    sub_dst = (50.0, 40.0, 40.0, 40.0)
    sub_clip = (54.25, 43.75, 31.5, 33.0)
    sub_mask = (52.0, 41.0, 36.0, 36.0)
    sub_opacity = 0.65
    sub_radius = 11.0
    v_sub = draw(
        5, sub_tex, dst=sub_dst, clip=sub_clip, mask=sub_mask,
        uv=(0.25, 0.25, 0.5, 0.5), color=(aidoku_id, 1, 0, 0),
        opacity=sub_opacity, radius=sub_radius,
    )
    sub_out = render(s, below_no_backdrop + [v_sub]) / 255.0
    sub_alpha_plane = np.zeros((H, W, 1), dtype=np.float64)
    sub_alpha_plane[40:80, 50:90, 0] = sub_alpha / 255.0
    geom_w = oracle.mask((52.0, 41.0, 88.0, 77.0), (54.25, 43.75, 85.75, 76.75), sub_radius, sub_opacity)
    sub_expected = vibrant_reference(base_img, AIDOKU_MATRIX, sub_alpha_plane * geom_w)
    sub_roi = geom_w[..., 0] > 0
    err_sub = oracle.errors(sub_out, sub_expected, sub_roi)
    assert err_sub["max"] <= 1, f"Vibrant UV subrect/rounded/clip/opacity mismatch: {err_sub}"
    assert oracle.errors(sub_out, base_img, ~sub_roi)["max"] == 0, "pixels outside clip/rounded mask changed"
    print(f"Vibrant UV subrect + rounded mask + clip + opacity GPU/oracle={err_sub}")

    # Save visual comparison PNG.
    oracle.png(
        out / "vibrant.png",
        np.concatenate([
            oracle.rgb(base_img),
            oracle.rgb(actual_no_bd),
            oracle.rgb(expected_no_bd),
            oracle.rgb(over_bd),
            oracle.rgb(alpha_out / 255.0),
        ], axis=1),
    )

    # 7) Wire negative controls for op21 and op20 kind5.
    for bad_len in (0, 4, 76, 79, 81, 84):
        request(s, 21, b"\x00" * bad_len, reject=True)
    for bad_f in (float("nan"), float("inf"), float("-inf")):
        m = list(AIDOKU_MATRIX)
        m[7] = bad_f
        request(s, 21, struct.pack("<20f", *m), reject=True)
    sampler, = struct.unpack("<I", request(s, 11, struct.pack("<4I", 0, 0, 0, 0)))
    bad_kind5 = [
        draw(5, icon_black, dst=dst, uv=UNIT, color=(999999, 1, 0, 0)),
        draw(5, icon_black, dst=dst, uv=UNIT, color=(0, 1, 0, 0)),
        draw(5, icon_black, dst=dst, uv=UNIT, color=(-1, 1, 0, 0)),
        draw(5, icon_black, dst=dst, uv=UNIT, color=(aidoku_id + 0.5, 1, 0, 0)),
        draw(5, icon_black, dst=dst, uv=UNIT, color=(16777218.0, 1, 0, 0)),
        draw(5, icon_black, dst=dst, uv=UNIT, color=(float("nan"), 1, 0, 0)),
        draw(5, icon_black, dst=dst, uv=UNIT, color=(aidoku_id, 0, 0, 0)),
        draw(5, icon_black, dst=dst, uv=UNIT, color=(aidoku_id, 3, 0, 0)),
        draw(5, icon_black, dst=dst, uv=UNIT, color=(aidoku_id, float("nan"), 0, 0)),
        draw(5, icon_black, dst=dst, uv=UNIT, color=(aidoku_id, 1, 0.25, 0)),
        draw(5, icon_black, dst=dst, uv=UNIT, color=(aidoku_id, 1, 0, 0.25)),
        draw(5, icon_black, dst=dst, uv=UNIT, color=(aidoku_id, 1, 0, 0), sigma=1),
        draw(5, 0, dst=dst, uv=UNIT, color=(aidoku_id, 1, 0, 0)),
        draw(5, 999999, dst=dst, uv=UNIT, color=(aidoku_id, 1, 0, 0)),
        draw(5, sampler, dst=dst, uv=UNIT, color=(aidoku_id, 1, 0, 0)),
        draw(5, aidoku_id, dst=dst, uv=UNIT, color=(aidoku_id, 1, 0, 0)),
        draw(5, icon_black, dst=dst, uv=UNIT, color=(icon_black, 1, 0, 0)),
    ]
    for bad in bad_kind5:
        request(s, 20, packet([bad]), reject=True)
    # Released icon texture must also fail kind 5.
    request(s, 7, struct.pack("<I", icon_red))
    request(s, 20, packet([v_red]), reject=True)
    # Valid render still succeeds after all rejections.
    assert np.array_equal(render(s, below_no_backdrop + [v_black]), res_black)
    for h in (base_tex, icon_black, icon_white, sub_tex, sampler):
        request(s, 7, struct.pack("<I", h))


def check_vibrant_session_limits(sock_path):
    """Verify 64-matrix cap per connection, op7 rejection, and EOF cleanup across sessions."""
    for session_idx in range(2):
        with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as s:
            s.settimeout(20)
            s.connect(str(sock_path))
            request(s, 1)
            handles = [register_matrix(s, AIDOKU_MATRIX) for _ in range(64)]
            assert len(set(handles)) == 64
            request(s, 21, struct.pack("<20f", *AIDOKU_MATRIX), reject=True)
            request(s, 7, struct.pack("<I", handles[0]), reject=True)
            # Still at 64 after rejected op7.
            request(s, 21, struct.pack("<20f", *AIDOKU_MATRIX), reject=True)
            _ = session_idx
    print("PASS: vibrant op21 64-matrix cap, op7 non-releasable, and EOF session cleanup")


YATTEE_LUMA_VALUES = (0.80, 0.90, 1.10, 0.825)
YATTEE_LUMA_AMOUNT = 0.75
YATTEE_SATURATION = 1.1
YATTEE_BRIGHTNESS = 0.1
MAT_LUMA_CURVE = 1 << 0
MAT_SATURATE = 1 << 1
MAT_BRIGHTNESS = 1 << 2


def pack_material(flags, luma_values=(0.0, 0.0, 0.0, 0.0), luma_amount=0.0, saturation=1.0, brightness=0.0):
    return struct.pack("<I7f", flags, *luma_values, luma_amount, saturation, brightness)


def register_material(s, flags, luma_values=(0.0, 0.0, 0.0, 0.0), luma_amount=0.0, saturation=1.0, brightness=0.0):
    reply = request(s, 22, pack_material(flags, luma_values, luma_amount, saturation, brightness))
    identifier, = struct.unpack("<I", reply)
    assert 1 <= identifier <= (1 << 24)
    return identifier


def backdrop_material_reference(image, flags, luma_values, luma_amount, saturation, brightness):
    """Independent fp64 23G90 pre-blur chain: luminanceCurveMap -> colorSaturate -> colorBrightness."""
    rgb = image[..., :3].astype(np.float64).copy()
    alpha = image[..., 3:4].astype(np.float64)
    if (flags & MAT_LUMA_CURVE) and luma_amount > 0.0:
        v0, v1, v2, v3 = [float(v) for v in luma_values]
        px = 3.0 * (v1 - v2) + (v3 - v0)
        py = 3.0 * (v0 - 2.0 * v1 + v2)
        pz = 3.0 * (v1 - v0)
        pw = v0
        x = (rgb @ np.array([0.2125, 0.7154, 0.0721]))[..., None]
        cx = np.clip((((px * x) + py) * x + pz) * x + pw, 0.0, 1.0)
        rgb = rgb + luma_amount * (cx - rgb)
    color_op = False
    if (flags & MAT_SATURATE) and saturation != 1.0:
        luma = (rgb @ np.array([0.2126, 0.7152, 0.0722]))[..., None]
        sat_rgb = luma + saturation * (rgb - luma)
        sat_rgb[..., 0] -= 0.0001 * saturation * rgb[..., 0]  # 23G90 red diagonal 0.7873
        rgb = sat_rgb
        color_op = True
    if (flags & MAT_BRIGHTNESS) and brightness != 0.0:
        rgb = rgb + brightness * alpha
        color_op = True
    if color_op:
        rgb = np.clip(rgb, 0.0, alpha)
    return np.concatenate([rgb, alpha], axis=2)


def check_backdrop_material(s, out, foreground, fg_plane):
    """Verify IWM2 op22 + op20 kind6 (luminanceCurveMap -> colorSaturate -> colorBrightness -> gaussianBlur)."""
    yattee_id = register_material(
        s,
        MAT_LUMA_CURVE | MAT_SATURATE | MAT_BRIGHTNESS,
        YATTEE_LUMA_VALUES,
        YATTEE_LUMA_AMOUNT,
        YATTEE_SATURATION,
        YATTEE_BRIGHTNESS,
    )
    # Op 7 must reject releasing a material handle and keep it alive.
    request(s, 7, struct.pack("<I", yattee_id), reject=True)

    # Rich opaque + translucent pattern exercising curve overshoot (v2=1.10), saturation and brightness clamping.
    y, x = np.mgrid[:H, :W]
    palette = np.array([
        [0, 0, 0, 255],
        [255, 255, 255, 255],
        [230, 30, 15, 255],
        [18, 195, 42, 255],
        [25, 65, 235, 255],
        [120, 120, 120, 255],
        [150, 20, 10, 160],
        [12, 90, 110, 140],
        [0, 0, 0, 0],
    ], dtype=np.uint8)
    scene_px = palette[(x // 16 + y // 14) % len(palette)].copy()
    scene_px[(x // 3 + y // 3) % 2 == 0, :3] //= 2
    scene_tex = upload(s, scene_px)
    below = [draw(2, scene_tex, uv=UNIT)]
    src = render(s, below) / 255.0
    assert np.array_equal(oracle.byte_image(src), scene_px)

    # 1) Exact real Yattee nav-bar values at sigma=0 (point ops only -> <= 1 LSB vs fp64 oracle).
    full_s0 = render(s, below + [draw(6, color=(yattee_id, 0, 0, 0), sigma=0.0)]) / 255.0
    ref_point = backdrop_material_reference(
        src,
        MAT_LUMA_CURVE | MAT_SATURATE | MAT_BRIGHTNESS,
        YATTEE_LUMA_VALUES,
        YATTEE_LUMA_AMOUNT,
        YATTEE_SATURATION,
        YATTEE_BRIGHTNESS,
    )
    err_s0 = oracle.errors(full_s0, ref_point, np.s_[:, :])
    assert err_s0["max"] <= 1, f"Yattee sigma=0 mismatch: {err_s0}"
    assert np.all(oracle.byte_image(full_s0)[..., :3] <= oracle.byte_image(full_s0)[..., 3:4])
    print(f"BackdropMaterial Yattee sigma=0 GPU/oracle={err_s0}")

    # 2) Partial flag subsets (0x1, 0x2, 0x4, 0x3, 0x5, 0x6) at sigma=0 + identity check + kind4 parity.
    subset_cases = [
        ("luma_only", MAT_LUMA_CURVE, YATTEE_LUMA_VALUES, 0.75, 1.0, 0.0),
        ("luma_clamp_range", MAT_LUMA_CURVE, (-2.5, -0.5, 2.0, 3.5), 0.9, 1.0, 0.0),
        ("sat_only", MAT_SATURATE, (0.0, 0.0, 0.0, 0.0), 0.0, 1.8, 0.0),
        ("bri_only", MAT_BRIGHTNESS, (0.0, 0.0, 0.0, 0.0), 0.0, 1.0, -0.22),
        ("luma_sat", MAT_LUMA_CURVE | MAT_SATURATE, (0.2, 0.6, 0.9, 1.2), 0.6, 1.5, 0.0),
        ("luma_bri", MAT_LUMA_CURVE | MAT_BRIGHTNESS, (0.1, 0.5, 0.8, 0.95), 0.8, 1.0, 0.15),
        # Concatenated M_brightness * M_saturate must NOT intermediate-clamp between saturate and brightness.
        ("sat_bri_concat", MAT_SATURATE | MAT_BRIGHTNESS, (0.0, 0.0, 0.0, 0.0), 0.0, 2.5, -0.35),
    ]
    for name, flags, lv, la, sat, bri in subset_cases:
        mid = register_material(s, flags, lv, la, sat, bri)
        got = render(s, below + [draw(6, color=(mid, 0, 0, 0), sigma=0.0)]) / 255.0
        ref = backdrop_material_reference(src, flags, lv, la, sat, bri)
        e = oracle.errors(got, ref, np.s_[:, :])
        assert e["max"] <= 1, f"subset {name} mismatch: {e}"
        if flags == MAT_SATURATE:
            kind4_eq = render(s, below + [draw(4, color=(sat, 0, 0, 0), sigma=0.0)]) / 255.0
            assert np.array_equal(oracle.byte_image(got), oracle.byte_image(kind4_eq)), "kind 6 sat-only differs from kind 4"
        if name == "sat_bri_concat":
            # Confirm we differ from a buggy double-clamped saturate->clamp->brightness implementation.
            buggy = np.clip(saturated(src, sat)[..., :3] + bri * src[..., 3:4], 0.0, src[..., 3:4])
            buggy_rgba = np.concatenate([buggy, src[..., 3:4]], axis=2)
            assert oracle.errors(got, buggy_rgba, np.s_[:, :])["max"] > 10, "sat+bri unexpectedly intermediate-clamped"

    # Identity material: sigma=0 is bit-exact no-op; sigma=5 matches kind 3 byte-for-byte.
    ident_mat_id = register_material(
        s, MAT_LUMA_CURVE | MAT_SATURATE | MAT_BRIGHTNESS, YATTEE_LUMA_VALUES, 0.0, 1.0, 0.0
    )
    assert np.array_equal(
        render(s, below + [draw(6, color=(ident_mat_id, 0, 0, 0), sigma=0.0)]),
        scene_px,
    ), "identity material at sigma=0 rounded a pixel"
    assert np.array_equal(
        render(s, below + [draw(6, color=(ident_mat_id, 0, 0, 0), sigma=5.0)]),
        render(s, below + [draw(3, sigma=5.0)]),
    ), "identity material at sigma=5 differs from kind 3 blur"

    # 3) Rounded clip/mask/opacity + Yattee material + Gaussian blur + sharp foreground over nav bar.
    geometry = dict(dst=(16, 12, 160, 100), clip=(31, 22, 119, 83), mask=(26, 14, 137, 93), radius=22, opacity=0.82)
    k = oracle.mask((26, 14, 163, 107), (31, 22, 150, 105), 22, 0.82)
    inside = k[..., 0] > 0
    nav_blur = render(
        s,
        below + [draw(6, color=(yattee_id, 0, 0, 0), sigma=5.0, **geometry), foreground],
    ) / 255.0
    expected_nav = oracle.over(fg_plane, (1.0 - k) * src + k * oracle.gaussian(ref_point, 5.0))
    err_nav = oracle.errors(nav_blur, expected_nav, inside)
    assert err_nav["mae"] < 2.0 and err_nav["p99"] <= 8 and err_nav["max"] <= 14, err_nav
    assert oracle.errors(nav_blur, src, ~inside)["max"] == 0, "outside rounded nav bar mask/clip changed"
    assert oracle.errors(nav_blur, fg_plane, fg_plane[..., 3] == 1)["max"] == 0, "foreground glyph over nav bar changed"
    assert np.all(oracle.byte_image(nav_blur)[..., :3] <= oracle.byte_image(nav_blur)[..., 3:4])
    print(f"BackdropMaterial Yattee sigma=5 rounded+clip+opacity+fg GPU/oracle={err_nav}")

    # 4) Order-sensitivity proof: Blur(Mat(LumaCurve(scene))) != LumaCurve(Blur(scene))!
    # High-contrast alternating 2px black/white stripes (spatial mean = 0.5).
    stripes = np.where((x // 2) % 2 == 0, 0, 255).astype(np.uint8)
    stripe_rgba = np.stack([stripes, stripes, stripes, np.full_like(stripes, 255)], axis=-1)
    stripe_tex = upload(s, stripe_rgba)
    stripe_below = [draw(2, stripe_tex, uv=UNIT)]
    stripe_src = stripe_rgba.astype(np.float64) / 255.0
    # Extreme non-linear tent curve: maps 0 -> 0 and 1 -> 0, but 0.5 -> 1.0!
    tent_id = register_material(s, MAT_LUMA_CURVE, (0.0, 1.8, 1.8, 0.0), 1.0, 1.0, 0.0)
    tent_got = render(s, stripe_below + [draw(6, color=(tent_id, 0, 0, 0), sigma=6.0)]) / 255.0
    tent_correct = oracle.gaussian(
        backdrop_material_reference(stripe_src, MAT_LUMA_CURVE, (0.0, 1.8, 1.8, 0.0), 1.0, 1.0, 0.0),
        6.0,
    )
    tent_wrong = backdrop_material_reference(
        oracle.gaussian(stripe_src, 6.0), MAT_LUMA_CURVE, (0.0, 1.8, 1.8, 0.0), 1.0, 1.0, 0.0
    )
    interior = (oracle.X >= 24) & (oracle.X < W - 24) & (oracle.Y >= 24) & (oracle.Y < H - 24)
    assert oracle.errors(tent_got, tent_correct, interior)["max"] == 0, "tent pre-blur curve did not stay black"
    # Opaque black vs opaque white differs by 255 on RGB and 0 on A -> 191.25 RGBA MAE.
    assert oracle.errors(tent_got, tent_wrong, interior)["mae"] > 190, "wrong order was not decisively separated"

    # Also prove order-sensitivity with the EXACT real Yattee nav-bar curve [0.80, 0.90, 1.10, 0.825]:
    # first at sigma=6 on 192x128 (interior >= 4*sigma from edges), then at live @3x sigma=22.5*3=67.5 on 1080x160.
    yattee_stripe_got = render(s, stripe_below + [draw(6, color=(yattee_id, 0, 0, 0), sigma=6.0)]) / 255.0
    yattee_stripe_correct = oracle.gaussian(
        backdrop_material_reference(
            stripe_src,
            MAT_LUMA_CURVE | MAT_SATURATE | MAT_BRIGHTNESS,
            YATTEE_LUMA_VALUES,
            YATTEE_LUMA_AMOUNT,
            YATTEE_SATURATION,
            YATTEE_BRIGHTNESS,
        ),
        6.0,
    )
    yattee_stripe_wrong = backdrop_material_reference(
        oracle.gaussian(stripe_src, 6.0),
        MAT_LUMA_CURVE | MAT_SATURATE | MAT_BRIGHTNESS,
        YATTEE_LUMA_VALUES,
        YATTEE_LUMA_AMOUNT,
        YATTEE_SATURATION,
        YATTEE_BRIGHTNESS,
    )
    e_order_ok = oracle.errors(yattee_stripe_got, yattee_stripe_correct, interior)
    e_order_bad = oracle.errors(yattee_stripe_got, yattee_stripe_wrong, interior)
    assert e_order_ok["mae"] < 1.0 and e_order_bad["mae"] > e_order_ok["mae"] + 15.0, (e_order_ok, e_order_bad)
    print(f"BackdropMaterial Yattee order-sensitivity sigma=6: pre-blur={e_order_ok}, post-blur-wrong={e_order_bad}")

    # Live @3x sigma=22.5*3=67.5 order-sensitivity on 1080x160 2px stripes (interior > 3*sigma from edges).
    sw, sh = 1080, 160
    sx = np.arange(sw)
    wide_stripes = np.broadcast_to(np.where((sx // 2) % 2 == 0, 0, 255).astype(np.uint8)[None, :], (sh, sw))
    wide_rgba = np.stack([wide_stripes, wide_stripes, wide_stripes, np.full_like(wide_stripes, 255)], axis=-1)
    wide_tex = upload(s, wide_rgba)
    scanvas = (0, 0, sw, sh)
    wide_reply = request(
        s,
        20,
        SCENE.pack(sw, sh, 2, 0, 300)
        + b"".join([
            draw(2, wide_tex, dst=scanvas, clip=scanvas, uv=UNIT),
            draw(6, dst=scanvas, clip=scanvas, color=(yattee_id, 0, 0, 0), sigma=22.5 * 3.0),
        ]),
    )
    wide_row = np.frombuffer(wide_reply, np.uint8).reshape(sh, sw, 4)[sh // 2][:, [2, 1, 0, 3]].astype(float) / 255.0
    blk_t = backdrop_material_reference(
        np.array([[[0.0, 0.0, 0.0, 1.0]]]),
        MAT_LUMA_CURVE | MAT_SATURATE | MAT_BRIGHTNESS,
        YATTEE_LUMA_VALUES,
        YATTEE_LUMA_AMOUNT,
        YATTEE_SATURATION,
        YATTEE_BRIGHTNESS,
    )[0, 0]
    wht_t = backdrop_material_reference(
        np.array([[[1.0, 1.0, 1.0, 1.0]]]),
        MAT_LUMA_CURVE | MAT_SATURATE | MAT_BRIGHTNESS,
        YATTEE_LUMA_VALUES,
        YATTEE_LUMA_AMOUNT,
        YATTEE_SATURATION,
        YATTEE_BRIGHTNESS,
    )[0, 0]
    mid_wrong = backdrop_material_reference(
        np.array([[[0.5, 0.5, 0.5, 1.0]]]),
        MAT_LUMA_CURVE | MAT_SATURATE | MAT_BRIGHTNESS,
        YATTEE_LUMA_VALUES,
        YATTEE_LUMA_AMOUNT,
        YATTEE_SATURATION,
        YATTEE_BRIGHTNESS,
    )[0, 0]
    wide_interior = (sx >= 216) & (sx < sw - 216)
    wide_correct = np.broadcast_to(0.5 * (blk_t + wht_t), (sw, 4))
    wide_wrong = np.broadcast_to(mid_wrong, (sw, 4))
    e_wide_ok = oracle.errors(wide_row, wide_correct, wide_interior)
    e_wide_bad = oracle.errors(wide_row, wide_wrong, wide_interior)
    assert e_wide_ok["max"] <= 1 and e_wide_bad["mae"] > e_wide_ok["mae"] + 15.0, (e_wide_ok, e_wide_bad)
    print(f"BackdropMaterial Yattee 1080x160 order-sensitivity sigma=67.5: pre-blur={e_wide_ok}, post-blur-wrong={e_wide_bad}")
    request(s, 7, struct.pack("<I", wide_tex))

    # 5) Real @3x 1080x360 scrolled nav-bar step-edge check at sigma = 22.5 * 3 = 67.5 px.
    nw, nh = 1080, 360
    nsigma = 22.5 * 3.0
    ncanvas = (0, 0, nw, nh)
    lo = np.array([20, 35, 90, 255], dtype=np.float64) / 255.0
    hi = np.array([235, 190, 80, 255], dtype=np.float64) / 255.0
    n_reply = request(
        s,
        20,
        SCENE.pack(nw, nh, 3, 0, 301)
        + b"".join([
            draw(1, dst=ncanvas, clip=ncanvas, color=tuple(lo)),
            draw(1, dst=(nw // 2, 0, nw // 2, nh), clip=ncanvas, color=tuple(hi)),
            draw(6, dst=(0, 0, nw, 264), clip=ncanvas, color=(yattee_id, 0, 0, 0), sigma=nsigma),
        ]),
    )
    nrow = np.frombuffer(n_reply, np.uint8).reshape(nh, nw, 4)[120][:, [2, 1, 0, 3]].astype(float) / 255.0
    lo_t = backdrop_material_reference(
        lo[None, None, :],
        MAT_LUMA_CURVE | MAT_SATURATE | MAT_BRIGHTNESS,
        YATTEE_LUMA_VALUES,
        YATTEE_LUMA_AMOUNT,
        YATTEE_SATURATION,
        YATTEE_BRIGHTNESS,
    )[0, 0]
    hi_t = backdrop_material_reference(
        hi[None, None, :],
        MAT_LUMA_CURVE | MAT_SATURATE | MAT_BRIGHTNESS,
        YATTEE_LUMA_VALUES,
        YATTEE_LUMA_AMOUNT,
        YATTEE_SATURATION,
        YATTEE_BRIGHTNESS,
    )[0, 0]
    r_k = int(np.ceil(3.0 * nsigma))
    weights = np.exp(-0.5 * (np.arange(-r_k, r_k + 1) / nsigma) ** 2)
    mix = np.r_[0.0, np.cumsum(weights / weights.sum())][np.clip(np.arange(nw) - nw // 2 + r_k + 1, 0, 2 * r_k + 1), None]
    n_expected = (1.0 - mix) * lo_t + mix * hi_t
    n_band = np.abs(np.arange(nw) - nw // 2) < 2.0 * nsigma
    n_err = oracle.errors(nrow, n_expected, n_band)
    assert n_err["mae"] < 2.0 and n_err["max"] <= 5, f"1080x360 Yattee nav-bar sigma=67.5 step error: {n_err}"
    print(f"BackdropMaterial 1080x360 Yattee 22.5pt@3 sigma=67.5 step-response={n_err}")

    oracle.png(
        out / "navbar-material.png",
        np.concatenate([
            oracle.rgb(src),
            oracle.rgb(full_s0),
            oracle.rgb(ref_point),
            oracle.rgb(nav_blur),
            oracle.rgb(expected_nav),
        ], axis=1),
    )

    # 6) Negative wire controls for op 22 and op 20 kind 6 over the socket.
    for bad_len in (0, 4, 16, 31, 33, 36):
        request(s, 22, b"\x00" * bad_len, reject=True)
    for bad_mat in (
        pack_material(0),
        pack_material(0x8),
        pack_material(MAT_SATURATE, luma_values=(0.1, 0, 0, 0), saturation=1.2),
        pack_material(MAT_SATURATE, luma_amount=0.2, saturation=1.2),
        pack_material(MAT_LUMA_CURVE, luma_values=YATTEE_LUMA_VALUES, luma_amount=0.5, saturation=1.2),
        pack_material(MAT_LUMA_CURVE, luma_values=YATTEE_LUMA_VALUES, luma_amount=0.5, brightness=0.1),
        pack_material(MAT_LUMA_CURVE, luma_values=(-4.1, 0, 0, 0), luma_amount=0.5),
        pack_material(MAT_LUMA_CURVE, luma_values=(0, 0, 4.1, 0), luma_amount=0.5),
        pack_material(MAT_LUMA_CURVE, luma_values=(float("nan"), 0, 0, 0), luma_amount=0.5),
        pack_material(MAT_LUMA_CURVE, luma_values=YATTEE_LUMA_VALUES, luma_amount=1.01),
        pack_material(MAT_SATURATE, saturation=4.01),
        pack_material(MAT_SATURATE, saturation=-0.01),
        pack_material(MAT_BRIGHTNESS, brightness=1.01),
        pack_material(MAT_BRIGHTNESS, brightness=-1.01),
        pack_material(MAT_BRIGHTNESS, brightness=float("inf")),
    ):
        request(s, 22, bad_mat, reject=True)
    for bad_k6 in (
        draw(6, color=(999999, 0, 0, 0)),
        draw(6, color=(0, 0, 0, 0)),
        draw(6, color=(-1, 0, 0, 0)),
        draw(6, color=(yattee_id + 0.5, 0, 0, 0)),
        draw(6, color=(16777218.0, 0, 0, 0)),
        draw(6, color=(float("nan"), 0, 0, 0)),
        draw(6, texture=scene_tex, color=(yattee_id, 0, 0, 0)),
        draw(6, uv=UNIT, color=(yattee_id, 0, 0, 0)),
        draw(6, color=(yattee_id, 1, 0, 0)),
        draw(6, color=(yattee_id, 0, 0.1, 0)),
        draw(6, color=(yattee_id, 0, 0, 0.1)),
        draw(6, color=(yattee_id, 0, 0, 0), sigma=128.5),
        draw(6, color=(yattee_id, 0, 0, 0), sigma=-1.0),
    ):
        request(s, 20, packet([bad_k6]), reject=True)
    # Valid render still succeeds cleanly after all rejections.
    assert np.array_equal(oracle.byte_image(full_s0), render(s, below + [draw(6, color=(yattee_id, 0, 0, 0), sigma=0.0)]))
    for h in (scene_tex, stripe_tex):
        request(s, 7, struct.pack("<I", h))


def check_backdrop_material_session_limits(sock_path):
    """Verify 64-material cap per connection, op7 rejection, and EOF cleanup across sessions."""
    payload = pack_material(
        MAT_LUMA_CURVE | MAT_SATURATE | MAT_BRIGHTNESS,
        YATTEE_LUMA_VALUES,
        YATTEE_LUMA_AMOUNT,
        YATTEE_SATURATION,
        YATTEE_BRIGHTNESS,
    )
    for _ in range(2):
        with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as s:
            s.settimeout(20)
            s.connect(str(sock_path))
            request(s, 1)
            handles = [
                struct.unpack("<I", request(s, 22, payload))[0]
                for _ in range(64)
            ]
            assert len(set(handles)) == 64
            request(s, 22, payload, reject=True)
            request(s, 7, struct.pack("<I", handles[0]), reject=True)
            request(s, 22, payload, reject=True)
    print("PASS: backdrop material op22 64-material cap, op7 non-releasable, and EOF session cleanup")


def saturated(image, amount):
    # Independent reference in straight RGB (the GPU operates premultiplied).
    alpha = image[..., 3:4]
    straight = np.divide(image[..., :3], alpha, out=np.zeros_like(image[..., :3]), where=alpha != 0)
    luma = (straight @ np.array([.2126, .7152, .0722]))[..., None]
    color = luma + amount * (straight - luma)
    if amount != 1:
        color[...,0] -= .0001 * amount * straight[...,0]  # 23G90 red diagonal 0.7873
    color = np.clip(color, 0, 1)
    return np.concatenate([color * alpha, alpha], axis=2)


def check_saturation(s, out, foreground, fg_plane):
    # Primary-color bands with varied alpha and two-pixel checks exercise gamut
    # clamping, filter order and the inherited rounded mask at partial coverage.
    y, x = np.mgrid[:H, :W]
    palette = np.array([[0, 0, 0, 0], [62, 3, 0, 64], [0, 135, 12, 142],
                        [15, 31, 202, 211], [232, 193, 15, 248]])
    original = palette[(x//23 + y//16) % len(palette)].astype(np.uint8)
    original[(x//2 + y//2) % 2 == 0, :3] //= 2
    handle = upload(s, original)
    below = draw(2, handle, uv=UNIT)
    src = render(s, [below]) / 255.
    assert np.array_equal(oracle.byte_image(src), original)
    geometry = dict(dst=(16,12,160,100), clip=(31,22,119,83),
                    mask=(26,14,137,93), radius=22, opacity=.71)
    k = oracle.mask((26,14,163,107), (31,22,150,105), 22, .71)
    inside = k[...,0] > 0
    reference_blur = oracle.gaussian(src, 5)
    first = render(s,[below,draw(3,sigma=5,**geometry),foreground])
    neutral = render(s,[below,draw(4,sigma=5,color=(1,0,0,0),**geometry),foreground])
    assert np.array_equal(first,neutral), "kind 4 amount=1 differs from the existing blur"
    for ident in (draw(3,sigma=0,**geometry),draw(4,sigma=0,color=(1,0,0,0),**geometry)):
        assert np.array_equal(render(s,[below,ident]),original), "neutral identity rounded a pixel"
    # Inclusive upper bound: no kernel tap loss and amount=1 remains unchanged.
    assert np.array_equal(render(s,[below,draw(3,sigma=128)]),
                          render(s,[below,draw(4,sigma=128,color=(1,0,0,0))]))
    pictures = [oracle.rgb(src),oracle.rgb(first/255.)]
    for sigma, amount in ((0,0), (5,0), (5,1.8), (5,4)):
        fg = render(s,[below,draw(4,sigma=sigma,color=(amount,0,0,0),**geometry),foreground])/255.
        blurred = reference_blur if sigma else src
        expected = oracle.over(fg_plane,(1-k)*src+k*saturated(blurred,amount))
        err = oracle.errors(fg,expected,inside)
        # Finite-resolution Gaussian color error grows with saturation; verify the matrix
        # separately below to one 8-bit level on the production amount/zero-sigma path.
        assert err['mae'] < 2.5 and err['p99'] <= 13 and err['max'] <= 24, err
        if sigma:
            assert np.array_equal(oracle.byte_image(fg)[...,3],neutral[...,3])
        assert oracle.errors(fg,src,~inside)['max'] == 0
        assert oracle.errors(fg,fg_plane,fg_plane[...,3]==1)['max'] == 0
        assert np.all(oracle.byte_image(fg)[...,:3] <= oracle.byte_image(fg)[...,3:4])
        if sigma and amount > 1:
            wrong_order = oracle.over(fg_plane,(1-k)*src + k*oracle.gaussian(saturated(src,amount),sigma))
            assert oracle.errors(fg,wrong_order,inside)['mae'] > err['mae'] + 2
        print(f"Gaussian -> colorSaturate sigma={sigma} amount={amount} ROI={err}")
        pictures.append(oracle.rgb(fg))
    for amount in (0., 1.8, 4.):
        actual = render(s,[below,draw(4,color=(amount,0,0,0))])/255.
        assert oracle.errors(actual,saturated(src,amount),np.s_[:,:])['max'] <= 1
        assert np.array_equal(oracle.byte_image(actual)[...,3],original[...,3])
    # The next ordinary SOLID is classic chrome tint, not another colorSaturate input.
    tint = draw(1, color=(.8,.1,.2,.3),dst=geometry['dst'],clip=geometry['clip'],
                mask=geometry['mask'],radius=geometry['radius'],opacity=geometry['opacity'])
    fx = draw(4,sigma=5,color=(1.8,0,0,0),**geometry)
    after = render(s,[below,fx,tint,foreground])/255.
    before = render(s,[below,tint,fx,foreground])/255.
    reference = oracle.over(fg_plane,oracle.over(k*np.array([.24,.03,.06,.3]),
                            (1-k)*src + k*saturated(reference_blur,1.8)))
    assert oracle.errors(after,reference,inside)['mae'] < 2.5
    assert oracle.errors(after,before,inside)['mae'] > 2
    oracle.png(out/'saturation.png',np.concatenate(pictures,axis=1))
    for bad in (draw(4,color=(-.01,0,0,0)),draw(4,color=(4.01,0,0,0)),
                draw(4,color=(float('nan'),0,0,0)),draw(4,color=(float('inf'),0,0,0)),
                draw(4,color=(2,.1,0,0)),draw(4,handle),draw(4,sigma=128.5),draw(3,sigma=129)):
        request(s,20,packet([bad]),reject=True)
    request(s,7,struct.pack('<I',handle))


def check_large_radius(s):
    # 30 pt on 360-pt logical canvases at 3x and 4x. A step edge through the
    # toolbar makes sigma 64 versus 90/120 distinguishable even to an analytic oracle.
    for w,h in ((1080,2400),(1440,3200)):
        scale=w/360.
        sigma=30*scale
        canvas=(0,0,w,h)
        lo=np.array([24,66,20,255])/255.
        hi=np.array([206,103,154,255])/255.
        section=[draw(1,dst=canvas,clip=canvas,color=tuple(lo)),
                 draw(1,dst=(w//2,0,w//2,h),clip=canvas,color=tuple(hi))]
        bar=draw(4,dst=(0,0,w,round(72*scale)),clip=canvas,color=(1.8,0,0,0),sigma=sigma)
        reply=request(s,20,SCENE.pack(w,h,3,0,50)+b''.join(section+[bar]))
        row=np.frombuffer(reply,np.uint8).reshape(h,w,4)[round(32*scale)][:,[2,1,0,3]].astype(float)/255.
        def expected(std):
            r=int(np.ceil(3*std)); weights=np.exp(-.5*(np.arange(-r,r+1)/std)**2)
            mix=np.r_[0,np.cumsum(weights/weights.sum())][np.clip(np.arange(w)-w//2+r+1,0,2*r+1),None]
            return saturated(((1-mix)*lo+mix*hi)[None],1.8)[0]
        band=abs(np.arange(w)-w//2)<2*sigma
        e=oracle.errors(row,expected(sigma),band); wrong=oracle.errors(row,expected(64),band)
        assert e['mae']<2 and e['max']<=6 and wrong['mae']>e['mae']+2,(sigma,e,wrong)
        print(f"{w}x{h} 30pt@{scale:.0f} sigma={sigma:.0f}: step-response {e}; clamped-64 negative {wrong}")


def classic_coverage(w, h, radius):
    # Three native 23G90 CA_CGContextAddRoundRect cubics, for a rect large
    # enough that opposite corners cannot meet (0x184222b28..c40).
    points = np.array([(0, 1.528665), (0, 1.08849), (0, .868407), (.0749114, .631494),
                       (.16906, .372824), (.372824, .16906), (.631494, .0749114),
                       (.868407, 0), (1.08849, 0), (1.52866, 0)]) * radius
    t = np.linspace(0, 1, 257)[:, None]
    curve = np.concatenate([(1-t)**3*a + 3*t*(1-t)**2*b + 3*t*t*(1-t)*c + t**3*d
                            for a, b, c, d in (points[i:i+4] for i in (0, 3, 6))])
    y, x = np.mgrid[:h, :w]
    alpha = np.zeros((h, w))
    samples = (np.arange(8) + .5) / 8
    for dx in samples:
        edge = np.interp(np.minimum(x+dx, w-x-dx), curve[:, 0], curve[:, 1])
        for dy in samples:
            alpha += np.minimum(y+dy, h-y-dy) >= edge
    return np.rint(alpha * (255/64)).astype(np.uint8)


def check_clip_group(s, out, base, foreground):
    # Clip an alert material and overlapping translucent tints once, then paint
    # a sharp glyph. Keep real backdrop convolution input outside the output clip.
    x, y, w, h = box = (40, 23, 110, 82)
    clip = (x + 1, y + 1, w - 2, h - 2)
    alpha = classic_coverage(w, h, 13)
    mask = upload(s, np.repeat(alpha[..., None], 4, axis=2))
    end = draw(8, dst=ZERO, clip=ZERO)
    def begin(area=box, scissor=clip, opacity=1):
        return draw(7, mask, dst=area, clip=scissor, uv=UNIT, opacity=opacity)
    original = render(s, [base])
    blur = draw(4, dst=box, clip=clip, color=(1.8, 0, 0, 0), sigma=5)
    tint = draw(1, dst=box, clip=clip, color=(.9, .8, .97, .35))
    painted = render(s, [base, blur, tint, foreground])
    coverage = np.zeros((H, W, 1))
    coverage[y+1:y+h-1, x+1:x+w-1, 0] = alpha[1:-1, 1:-1] / 255.
    assert np.count_nonzero((coverage > 0) & (coverage < 1)) >= 8
    assert np.any(painted != render(s, [base, tint, foreground]))
    for opacity in (1, .61, 0):
        k = coverage * opacity
        result = render(s, [base, begin(opacity=opacity), blur, tint, foreground, end])
        expected = np.rint(original * (1-k) + painted * k)
        assert np.abs(result.astype(float) - expected).max() <= 1
        assert np.array_equal(result[coverage[..., 0] == 0], original[coverage[..., 0] == 0])
        if opacity == 1:
            assert np.array_equal(result[coverage[..., 0] == 1], painted[coverage[..., 0] == 1])
            oracle.png(out / 'alert-clip.png', oracle.rgb(result / 255.))
    # An inner group's before-image must include the first tint; an outer
    # group's original must survive both the nested group and its blur.
    inner = begin(scissor=clip, opacity=.47)
    prior = render(s, [base, tint])
    inner_result = render(s, [base, tint, inner, blur, foreground, end])
    inside = render(s, [base, tint, blur, foreground])
    assert np.abs(inner_result - np.rint(prior*(1-.47*coverage) + inside*.47*coverage)).max() <= 1
    nested = render(s, [base, begin(), tint, inner, blur, foreground, end, end])
    assert np.abs(nested - np.rint(original*(1-coverage) + inner_result*coverage)).max() <= 1
    for bad in ([end], [begin()], [begin(), draw(1, color=(1, 1, 1, 1)), end],
                [begin()]*5 + [end]*5, [begin(), draw(8)],
                [draw(7, mask, dst=box, clip=clip, uv=UNIT, radius=13), end]):
        request(s, 20, packet(bad), reject=True)
    request(s, 7, struct.pack('<I', mask))
    request(s, 20, packet([begin(), end]), reject=True)
    print('PASS: native continuous clip fixture; backdrop, group alpha, nested masks and sharp foreground')


def run(s, out):
    print("GPU:", request(s, 1).decode())
    assert request(s, 14, struct.pack("<3I", W, H, 80)) == struct.pack("<I", 1)
    # No credentials or Android presenter on the host; never report empty success for scanout.
    request(s, 20, packet([], output=1), reject=True)
    assert not np.any(render(s, [])), "initial scene is not transparent black"
    # One retained atlas is scrolled with UV changes. Solid color is straight RGBA;
    # uploaded pixels and the source-over result are premultiplied.
    y, x = np.mgrid[:2*H, :W]
    colors = np.array([[188,12,42], [7,154,14], [13,42,188], [135,109,4]], dtype=np.uint8)
    pattern = colors[(x//31 + y//19) % 4].copy()
    pattern[(x//2 + y//2) % 2 == 0] //= 3
    atlas = np.concatenate([pattern, np.full((*pattern.shape[:2],1), 195, np.uint8)], axis=2)
    bg = upload(s, atlas)
    glyph = np.zeros((16,24,4),np.uint8)
    glyph[:,[2,9,17]] = [211,18,52,255]
    glyph[7,2:10] = [211,18,52,255]
    glyph[9:,18:23] = [10,24,90,128]
    fg = upload(s,glyph)
    foreground = draw(2,fg,dst=(81,57,24,16),uv=UNIT)
    layer = (15,12,161,95)
    rounded = (26,14,137,93) # inherited mask differs from destination
    clip = (31,22,119,83)
    k = oracle.mask((26,14,163,107), (31,22,150,105), 22, .9)
    roi = (k[...,0]>.88) & ~((oracle.X>=81)&(oracle.X<105)&(oracle.Y>=57)&(oracle.Y<73))
    blur = draw(3,dst=layer,clip=clip,mask=rounded,radius=22,sigma=5,opacity=.9)
    fg_plane = np.zeros((H,W,4))
    fg_plane[57:73,81:105] = glyph / 255.
    check_saturation(s,out,foreground,fg_plane)
    check_vibrant_color_matrix(s,out,foreground,fg_plane)
    check_backdrop_material(s,out,foreground,fg_plane)
    check_clip_group(s, out, draw(2, bg, uv=(0, 0, 1, .5)), foreground)
    check_upload_and_vibrant_batches(s)
    check_large_radius(s)
    base = draw(1,color=(.2,.4,.8,.8))
    base_rgba = np.array([.16,.32,.64,.8])
    rendered = {}; captures = []
    for frame, offset in enumerate((0,37)):
        below = [base,draw(2,bg,uv=(0,offset/(2*H),1,.5))]
        src = render(s,below)/255.
        raw = atlas[offset:offset+H] / 255.
        assert oracle.errors(src, oracle.over(raw,base_rgba), np.s_[:,:])["max"] <= 1
        for style, tint in (("light",(.92,.94,.98,.27)),("dark",(.04,.06,.10,.32))):
            solid = draw(1,dst=layer,clip=clip,mask=rounded,radius=22,color=tint,opacity=.9)
            commands = below + [blur,solid,foreground]
            image = render(s,commands,frame+10) / 255.
            material = (1-k)*src + k*oracle.gaussian(src,5)
            tinted = np.array([tint[0]*tint[3],tint[1]*tint[3],tint[2]*tint[3],tint[3]]) * k
            expected = oracle.over(fg_plane,oracle.over(tinted,material))
            err = oracle.errors(image,expected,k[...,0]>0)
            assert err["mae"] < 2 and err["p99"] <= 8 and err["max"] <= 14, err
            assert oracle.errors(image,src,k[...,0]==0)["max"] == 0
            assert oracle.errors(image,fg_plane,fg_plane[...,3]==1)["max"] == 0
            flat = render(s,below+[solid,foreground]) / 255.
            wrong = render(s,below+[foreground,blur,solid]) / 255.
            assert oracle.errors(image,flat,roi)["mae"] > 5
            assert oracle.errors(image,wrong,fg_plane[...,3]==1)["mae"] > 30
            assert np.array_equal(oracle.byte_image(image),render(s,commands,frame+110))
            print(f"{style} frame={frame+1} GPU/reference: {err}, exact sharp pixels={(fg_plane[...,3]==1).sum()}")
            rendered[frame,style]=image
        captures.append(np.concatenate([oracle.rgb(src),oracle.rgb(rendered[frame,"light"]),oracle.rgb(rendered[frame,"dark"])],axis=1))
    assert oracle.errors(rendered[0,"light"],rendered[1,"light"],roi)["mae"] > 8
    oracle.png(out/"layer-scene.png",np.concatenate(captures,axis=0))

    # A second blur must include the changed content put between both effect layers.
    first = draw(3,dst=(0,0,W,H),sigma=4)
    stripe = draw(1,dst=(18,42,43,7),color=(.91,.02,.12,1))
    second = draw(3,dst=(0,40,90,88),sigma=3)
    scene = [base,draw(2,bg,uv=(0,0,1,.5)),first,stripe]
    stage = render(s,scene)/255.
    stack = render(s,scene+[second])/255.
    area = (oracle.X<90)&(oracle.Y>=40)
    for name,img in (("stack-input",stage),("stack-output",stack)):
        (out/f"{name}.rgba").write_bytes(oracle.byte_image(img).tobytes())
    assert oracle.errors(stack,oracle.gaussian(stage,3),area)["mae"]<2
    assert oracle.errors(stack,stage,~area)["max"]==0
    assert oracle.errors(stack,render(s,scene[:-1]+[second,stripe])/255.,area)["mae"]>1

    # Device-pixel scissor is half open at pixel centers and independent from normalized
    # UV cropping. A rounded ancestor can mask only part of an image or solid.
    own = draw(1,dst=(11.25,17.75,43.5,31.5),clip=(13.75,4.,32.75,58.5),
               mask=(9.5,13.25,31.,27.),radius=9,color=(.2,.8,.6,.65),opacity=.75)
    translucent = render(s,[own])/255.
    weight = oracle.mask((9.5,13.25,40.5,40.25),(13.75,17.75,46.5,49.25),9,.75)
    tinted = np.array([.2*.65,.8*.65,.6*.65,.65])*weight
    assert oracle.errors(translucent,tinted,np.s_[:,:])["max"]<=1
    assert not np.any(translucent[weight[...,0]==0])
    masked = render(s,[draw(2,bg,clip=(31.75,23.,109.75,88.5),mask=(29.5,22.25,83.,56.),radius=14,uv=(0,0,1,.5))])/255.
    coverage = oracle.mask((29.5,22.25,112.5,78.25),(31.75,23.,141.5,111.5),14,1)
    assert oracle.errors(masked,atlas[:H]/255.*coverage,np.s_[:,:])["max"]<=1

    # Dimensions, undersized/trailing packets, unknown op, non-finite field, stale/wrong
    # handles and a scanout without negotiation must not mutate the accepted render state.
    bads=[packet([draw(99)]),packet([])+b"junk",packet([draw(2,999,uv=UNIT)]),packet([draw(1,color=(float('nan'),0,0,0))]),packet([draw(3,color=(1,1,1,1),sigma=2)]),SCENE.pack(W,H,2049,0,1),SCENE.pack(4097,1,0,0,1)]
    for b in bads: request(s,20,b,reject=True)
    sampler,=struct.unpack("<I",request(s,11,struct.pack("<4I",0,0,0,0)))
    request(s,20,packet([draw(2,sampler,uv=UNIT)]),reject=True)
    request(s,7,struct.pack("<I",fg)); request(s,20,packet([foreground]),reject=True)
    request(s,7,struct.pack("<I",bg)); request(s,7,struct.pack("<I",sampler))
    assert not np.any(render(s,[]))
    for i in range(4):
        pixels=np.array([[[15+i,7,8,255]]],dtype=np.uint8)
        identifier=upload(s,pixels)
        assert np.all(render(s,[draw(2,identifier,uv=UNIT)])==pixels)
        request(s,7,struct.pack("<I",identifier))
    print("PASS: op20 retained BGRA + UV, source-over, inherited mask/clip, fresh light/dark blur, sharp overlay, stacking and malformed/unsupported controls")


def main():
    parser=argparse.ArgumentParser()
    parser.add_argument("helper",type=Path)
    parser.add_argument("out",type=Path)
    parser.add_argument("--bench-frames", type=int, default=0)
    args=parser.parse_args(); args.out=args.out.resolve(); args.out.mkdir(parents=True,exist_ok=True)
    binary=args.helper.resolve()
    with tempfile.TemporaryDirectory(dir=args.out) as tmp, (args.out/"helper.log").open("w") as log:
        cwd=Path.cwd(); os.chdir(tmp)  # sockaddr_un path fits even in deeply nested worktrees
        path=Path("iwm.sock")
        helper=subprocess.Popen([binary,path],stderr=log,stdout=log,env={**os.environ,"IOSWINE_CA_SCENE_TRACE":"1"})
        try:
            with socket.socket(socket.AF_UNIX,socket.SOCK_STREAM) as s:
                s.settimeout(20)
                for _ in range(500):
                    try:
                        s.connect(str(path))
                        break
                    except (FileNotFoundError, ConnectionRefusedError):
                        if helper.poll() is not None: raise RuntimeError("helper exited")
                        time.sleep(.01)
                else:
                    raise TimeoutError("helper did not listen")
                if args.bench_frames:
                    bench_layer_batches(s, args.bench_frames)
                    return
                run(s,args.out)
            check_vibrant_session_limits(path)
            check_backdrop_material_session_limits(path)
        finally:
            helper.terminate(); helper.wait(timeout=5); os.chdir(cwd)
    markers={}
    for line in (args.out/"helper.log").read_text().splitlines():
        match=re.search(r"IWM2 layer frame=(\d+) draws=5 .*scene_commands=([0-9a-f]{16})",line)
        if match:
            markers.setdefault(int(match[1]),set()).add(match[2])
    assert markers[110]==markers[10] and markers[111]==markers[11] and markers[110].isdisjoint(markers[111])
    print("PASS: content markers agree on repeated lists and distinguish scrolling positions")


if __name__=="__main__": main()
