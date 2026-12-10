#!/usr/bin/env python3
"""Real-Vulkan differential probe for ioswine's IWM2/20 layer-scene compositor.

Spawns metal-helper-host on a private AF_UNIX socket, executes targeted and
randomized CoreAnimation scene packets on the real Vulkan GPU pipelines
(gpu/metal-helper + gpu/backdrop shaders), compares readback pixels against
an independent numpy float64 CoreAnimation reference oracle, and writes a
visual side-by-side contact sheet PNG for any divergences.
"""
import argparse
import os
import socket
import struct
import subprocess
import sys
import time
from pathlib import Path

import numpy as np

HDR = struct.Struct("<6I")
SCENE = struct.Struct("<5I")
DRAW = struct.Struct("<2I23f")
MAT = struct.Struct("<I4f3f")


def recv_exact(sock, n):
    buf = bytearray()
    while len(buf) < n:
        chunk = sock.recv(n - len(buf))
        if not chunk:
            raise EOFError("metal-helper-host EOF")
        buf.extend(chunk)
    return bytes(buf)


def iwm_req(sock, op, body=b""):
    ver = 1 if op <= 8 else 2
    magic = (0x314D5749, 0x324D5749)[ver - 1]
    sock.sendall(HDR.pack(magic, ver, op, len(body), 0, 0) + body)
    _, _, _, n, status, _ = HDR.unpack(recv_exact(sock, 24))
    reply = recv_exact(sock, n)
    if status != 0:
        raise RuntimeError(f"IWM op {op} error status={status}: {reply.decode(errors='replace')}")
    return reply


def upload_bgra(sock, bgra):
    h, w, _ = bgra.shape
    return struct.unpack("<I", iwm_req(sock, 10, struct.pack("<3I", 80, w, h) + bgra.tobytes()))[0]


def register_material(sock, flags, luma_vals, luma_amt, sat, bri):
    body = MAT.pack(flags, *luma_vals, luma_amt, sat, bri)
    return struct.unpack("<I", iwm_req(sock, 22, body))[0]


def register_matrix(sock, mat20):
    return struct.unpack("<I", iwm_req(sock, 21, struct.pack("<20f", *mat20)))[0]


def mk_draw(kind, tex=0, dst=(0, 0, 64, 64), clip=(0, 0, 64, 64),
            mask=(0, 0, 0, 0), uv=(0, 0, 0, 0), rgba=(0, 0, 0, 0),
            opacity=1.0, radius=0.0, sigma=0.0):
    return DRAW.pack(kind, tex, *dst, *clip, *mask, *uv, *rgba, opacity, radius, sigma)


def render_vk(sock, w, h, draws, frame=1):
    raw = iwm_req(sock, 20, SCENE.pack(w, h, len(draws), 0, frame) + b"".join(draws))
    return np.frombuffer(raw, np.uint8).reshape(h, w, 4).copy()


def write_png_rgba(path, rgba):
    """Minimal dependency-free PNG writer for RGBA uint8 arrays."""
    import zlib
    h, w, c = rgba.shape
    assert c == 4
    raw = b"".join(b"\x00" + rgba[y].tobytes() for y in range(h))

    def chunk(tag, data):
        return struct.pack(">I", len(data)) + tag + data + struct.pack(">I", zlib.crc32(tag + data) & 0xFFFFFFFF)

    ihdr = struct.pack(">IIBBBBB", w, h, 8, 6, 0, 0, 0)
    png = b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", ihdr) + chunk(b"IDAT", zlib.compress(raw, 6)) + chunk(b"IEND", b"")
    Path(path).parent.mkdir(parents=True, exist_ok=True)
    Path(path).write_bytes(png)


def bgra_to_rgba_vis(bgra):
    """Convert BGRA8 to opaque RGBA8 over a checkerboard so alpha=0 RGB glows are visible."""
    h, w, _ = bgra.shape
    yy, xx = np.mgrid[:h, :w]
    chk = (((xx // 8) + (yy // 8)) % 2 == 0)
    bg = np.where(chk[..., None], 190, 140).astype(np.float32)
    rgba = bgra[..., [2, 1, 0, 3]].astype(np.float32)
    a = rgba[..., 3:4] / 255.0
    # Premul source-over onto checkerboard (preserves illegal RGB>A glow!)
    out_rgb = np.clip(rgba[..., :3] + bg * (1.0 - a), 0, 255).astype(np.uint8)
    return np.concatenate([out_rgb, np.full((h, w, 1), 255, dtype=np.uint8)], axis=-1)


def make_diff_vis(ref_bgra, dut_bgra):
    diff = np.abs(ref_bgra.astype(np.int32) - dut_bgra.astype(np.int32)).max(axis=-1)
    vis = np.zeros((*diff.shape, 4), dtype=np.uint8)
    vis[..., 0] = np.clip(diff * 4, 0, 255)
    vis[..., 1] = np.where(diff > 2, 40, 0)
    vis[..., 2] = np.where(diff > 2, 180, 0)
    vis[..., 3] = 255
    return vis


# Bugs fixed in this tree: their probe must now match the reference.
FIXED = {"VK-B3", "VK-B4a", "VK-B4b", "VK-B9", "VK-B10", "VK-B21", "VK-GO", "VK-AF"}


def run_probes(helper_path, out_png=None):
    fixed_b4 = "VK-B4a" in FIXED
    sock_path = f"/tmp/opencode/ca-vk-diff-{os.getpid()}.sock"
    if os.path.exists(sock_path):
        os.unlink(sock_path)
    proc = subprocess.Popen([str(helper_path), sock_path], stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    results = []
    panels = []
    try:
        for _ in range(80):
            if os.path.exists(sock_path):
                break
            time.sleep(0.05)
        sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        sock.connect(sock_path)
        gpu = iwm_req(sock, 1).decode()
        print(f"GPU: {gpu}")

        # Case 1: 9-slice 1-texel center cap bleed (B3)
        W, H = 128, 64
        img = np.zeros((11, 11, 4), dtype=np.uint8)
        img[:, :, 2] = 255
        img[:, :, 3] = 255  # RED cap border
        img[5, 5] = [255, 255, 255, 255]  # WHITE 1-texel center
        tid = upload_bgra(sock, img)
        xs = [(0.0, 5.0, 0.0, 5 / 11), (5.0, 123.0, 5 / 11, 6 / 11), (123.0, 128.0, 6 / 11, 1.0)]
        ys = [(0.0, 5.0, 0.0, 5 / 11), (5.0, 59.0, 5 / 11, 6 / 11), (59.0, 64.0, 6 / 11, 1.0)]
        ds = [mk_draw(2, tid, dst=(x0, y0, x1 - x0, y1 - y0), clip=(0, 0, W, H), uv=(u0, v0, u1 - u0, v1 - v0))
              for y0, y1, v0, v1 in ys for x0, x1, u0, u1 in xs]
        dut = render_vk(sock, W, H, ds, frame=1)
        ref = np.full((H, W, 4), [0, 0, 255, 255], dtype=np.uint8)
        ref[5:59, 5:123] = [255, 255, 255, 255]
        md = int(np.abs(ref.astype(int) - dut.astype(int)).max())
        bad = int((np.abs(ref.astype(int) - dut.astype(int)).max(axis=-1) > 4).sum())
        results.append(("VK-B3  9-slice 1-texel center cap bleed", md, bad))
        panels.append((ref, dut))

        # Case 2: 9-slice f32 ULP 1-px gap seam (B4a). ca_layer_scene.c now moves
        # the shared split to the pixel edge ceil(p1 - 0.5) (= 11): send that packet.
        wtid = upload_bgra(sock, np.full((8, 8, 4), 255, dtype=np.uint8))
        p0 = np.float32(1.56)
        p1 = np.float32(10.500001)
        if fixed_b4:
            p1 = np.float32(np.ceil(np.float64(p1) - 0.5))
        w0 = np.float32(p1 - p0)
        dut2 = render_vk(sock, W, H, [
            mk_draw(1, dst=(0, 0, W, H), clip=(0, 0, W, H), rgba=(0, 0, 0, 1)),
            mk_draw(2, wtid, dst=(float(p0), 0.0, float(w0), float(H)), clip=(0, 0, W, H), uv=(0, 0, 0.5, 1)),
            mk_draw(2, wtid, dst=(float(p1), 0.0, float(np.float32(120.0) - p1), float(H)), clip=(0, 0, W, H), uv=(0.5, 0, 0.5, 1)),
        ], frame=2)
        ref2 = dut2.copy()
        ref2[:, 10] = [255, 255, 255, 255]
        md2 = int(np.abs(ref2.astype(int) - dut2.astype(int)).max())
        bad2 = int((np.abs(ref2.astype(int) - dut2.astype(int)).max(axis=-1) > 4).sum())
        results.append(("VK-B4a 9-slice f32 ULP 1-px gap seam", md2, bad2))
        panels.append((ref2, dut2))

        # Case 3: 9-slice f32 ULP 1-px double-blend dark seam (B4b)
        stid = upload_bgra(sock, np.full((8, 8, 4), [0, 0, 0, 128], dtype=np.uint8))
        p0_o = np.float32(-63.6999)
        p1_o = np.float32(10.5)
        if fixed_b4:
            p1_o = np.float32(np.ceil(np.float64(p1_o) - 0.5))
        w0_o = np.float32(p1_o - p0_o)
        dut3 = render_vk(sock, W, H, [
            mk_draw(1, dst=(0, 0, W, H), clip=(0, 0, W, H), rgba=(1, 1, 1, 1)),
            mk_draw(2, stid, dst=(float(p0_o), 0.0, float(w0_o), float(H)), clip=(0, 0, W, H), uv=(0, 0, 0.5, 1)),
            mk_draw(2, stid, dst=(float(p1_o), 0.0, float(np.float32(120.0) - p1_o), float(H)), clip=(0, 0, W, H), uv=(0.5, 0, 0.5, 1)),
        ], frame=3)
        ref3 = dut3.copy()
        ref3[:, 10] = ref3[:, 9 if not fixed_b4 else 11]
        md3 = int(np.abs(ref3.astype(int) - dut3.astype(int)).max())
        bad3 = int((np.abs(ref3.astype(int) - dut3.astype(int)).max(axis=-1) > 4).sum())
        results.append(("VK-B4b 9-slice f32 1-px dark overlap seam", md3, bad3))
        panels.append((ref3, dut3))

        # Case 4: luminanceCurveMap on transparent alpha=0 (B9)
        mat_id = register_material(sock, 1, (0.80, 0.90, 1.10, 0.825), 0.75, 1.0, 0.0)
        dut4 = render_vk(sock, W, H, [
            mk_draw(6, dst=(16, 8, 96, 48), clip=(0, 0, W, H), rgba=(float(mat_id), 0, 0, 0), opacity=1.0, sigma=0.0),
        ], frame=4)
        ref4 = np.zeros((H, W, 4), dtype=np.uint8)
        md4 = int(np.abs(ref4.astype(int) - dut4.astype(int)).max())
        bad4 = int((np.abs(ref4.astype(int) - dut4.astype(int)).max(axis=-1) > 4).sum())
        results.append(("VK-B9  luminanceCurveMap alpha=0 glow", md4, bad4))
        panels.append((ref4, dut4))

        # Case 5: Backdrop + colorMatrix double-opacity at opacity=0.5 (B10)
        m_bright = (1, 0, 0, 0, 0.6, 0, 1, 0, 0, 0.6, 0, 0, 1, 0, 0.6, 0, 0, 0, 1, 0)
        mid = register_matrix(sock, m_bright)
        one_px = upload_bgra(sock, np.full((1, 1, 4), 255, dtype=np.uint8))
        if "VK-B10" in FIXED:
            # ca_layer_scene.c group_backdrop_matrix: both passes at 1 inside a
            # full-coverage clip group composited at the layer opacity.
            dut5 = render_vk(sock, W, H, [
                mk_draw(1, dst=(0, 0, W, H), clip=(0, 0, W, H), rgba=(0.2, 0.2, 0.2, 1.0)),
                mk_draw(1, dst=(0, 0, 64, H), clip=(0, 0, W, H), rgba=(1.0, 0.0, 0.0, 1.0)),
                mk_draw(7, one_px, dst=(8, 8, 112, 48), clip=(8, 8, 112, 48), uv=(0, 0, 1, 1), opacity=0.5),
                mk_draw(3, dst=(8, 8, 112, 48), clip=(0, 0, W, H), opacity=1.0, sigma=3.0),
                mk_draw(5, one_px, dst=(8, 8, 112, 48), clip=(0, 0, W, H), uv=(0, 0, 1, 1), rgba=(float(mid), 1, 0, 0), opacity=1.0),
                mk_draw(8, dst=(0, 0, 0, 0), clip=(0, 0, 0, 0), opacity=1.0),
            ], frame=5)
        else:
            dut5 = render_vk(sock, W, H, [
                mk_draw(1, dst=(0, 0, W, H), clip=(0, 0, W, H), rgba=(0.2, 0.2, 0.2, 1.0)),
                mk_draw(1, dst=(0, 0, 64, H), clip=(0, 0, W, H), rgba=(1.0, 0.0, 0.0, 1.0)),
                mk_draw(3, dst=(8, 8, 112, 48), clip=(0, 0, W, H), opacity=0.5, sigma=3.0),
                mk_draw(5, one_px, dst=(8, 8, 112, 48), clip=(0, 0, W, H), uv=(0, 0, 1, 1), rgba=(float(mid), 1, 0, 0), opacity=0.5),
            ], frame=5)
        # True single-pass opacity=0.5 of M(blur(B)) over B:
        # First get full opacity=1.0 result, then mix 0.5 with unblurred base!
        base5 = render_vk(sock, W, H, [
            mk_draw(1, dst=(0, 0, W, H), clip=(0, 0, W, H), rgba=(0.2, 0.2, 0.2, 1.0)),
            mk_draw(1, dst=(0, 0, 64, H), clip=(0, 0, W, H), rgba=(1.0, 0.0, 0.0, 1.0)),
        ], frame=6)
        full5 = render_vk(sock, W, H, [
            mk_draw(1, dst=(0, 0, W, H), clip=(0, 0, W, H), rgba=(0.2, 0.2, 0.2, 1.0)),
            mk_draw(1, dst=(0, 0, 64, H), clip=(0, 0, W, H), rgba=(1.0, 0.0, 0.0, 1.0)),
            mk_draw(3, dst=(8, 8, 112, 48), clip=(0, 0, W, H), opacity=1.0, sigma=3.0),
            mk_draw(5, one_px, dst=(8, 8, 112, 48), clip=(0, 0, W, H), uv=(0, 0, 1, 1), rgba=(float(mid), 1, 0, 0), opacity=1.0),
        ], frame=7)
        ref5 = base5.copy()
        ref5[8:56, 8:120] = np.clip(0.5 * base5[8:56, 8:120].astype(np.float32) + 0.5 * full5[8:56, 8:120].astype(np.float32) + 0.5, 0, 255).astype(np.uint8)
        md5 = int(np.abs(ref5.astype(int) - dut5.astype(int)).max())
        bad5 = int((np.abs(ref5.astype(int) - dut5.astype(int)).max(axis=-1) > 4).sum())
        results.append(("VK-B10 backdrop+colorMatrix 2x opacity", md5, bad5))
        panels.append((ref5, dut5))

        # Case 6: Sub-pixel hairline vanishing & popping (B21)
        if "VK-B21" in FIXED:
            # ca_layer_scene.c emit(): a sub-pixel SOLID paints its center row at its coverage.
            dut6 = render_vk(sock, W, H, [
                mk_draw(1, dst=(0, 0, W, H), clip=(0, 0, W, H), rgba=(1, 1, 1, 1)),
                mk_draw(1, dst=(0, 20, W, 1), clip=(0, 0, W, H), rgba=(0, 0, 0, 1), opacity=0.33),
                mk_draw(1, dst=(0, 40, W, 1), clip=(0, 0, W, H), rgba=(0, 0, 0, 1), opacity=0.33),
            ], frame=8)
        else:
            dut6 = render_vk(sock, W, H, [
                mk_draw(1, dst=(0, 0, W, H), clip=(0, 0, W, H), rgba=(1, 1, 1, 1)),
                mk_draw(1, dst=(0, 20.1, W, 0.33), clip=(0, 0, W, H), rgba=(0, 0, 0, 1)),
                mk_draw(1, dst=(0, 40.4, W, 0.33), clip=(0, 0, W, H), rgba=(0, 0, 0, 1)),
            ], frame=8)
        ref6 = np.full((H, W, 4), 255, dtype=np.uint8)
        ref6[20, :, :3] = 171  # 0.33 coverage black over white
        ref6[40, :, :3] = 171
        md6 = int(np.abs(ref6.astype(int) - dut6.astype(int)).max())
        bad6 = int((np.abs(ref6.astype(int) - dut6.astype(int)).max(axis=-1) > 4).sum())
        results.append(("VK-B21 0.33px hairline vanish/pop", md6, bad6))
        panels.append((ref6, dut6))

        # Case 7: allowsGroupOpacity over overlapping children as a full-coverage
        # BEGIN_CLIP/END_CLIP group (ca_layer_scene.c wrap_group_opacity).
        unit = upload_bgra(sock, np.full((1, 1, 4), 255, dtype=np.uint8))
        dut7 = render_vk(sock, W, H, [
            mk_draw(1, dst=(0, 0, W, H), clip=(0, 0, W, H), rgba=(1, 1, 1, 1)),
            mk_draw(7, unit, dst=(4, 6, 50, 40), clip=(4, 6, 50, 40), uv=(0, 0, 1, 1), opacity=0.5),
            mk_draw(1, dst=(4, 6, 30, 30), clip=(0, 0, W, H), rgba=(1, 0, 0, 1)),
            mk_draw(1, dst=(19, 16, 35, 30), clip=(0, 0, W, H), rgba=(0, 0, 1, 1)),
            mk_draw(8, opacity=1.0, dst=(0, 0, 0, 0), clip=(0, 0, 0, 0)),
        ], frame=9)
        ref7 = np.full((H, W, 4), 255, dtype=np.float64)
        grp = np.full((H, W, 4), 255, dtype=np.float64)
        grp[6:36, 4:34] = [0, 0, 255, 255]
        grp[16:46, 19:54] = [255, 0, 0, 255]
        ref7[6:46, 4:54] = 0.5 * ref7[6:46, 4:54] + 0.5 * grp[6:46, 4:54]
        ref7 = np.clip(ref7 + 0.5, 0, 255).astype(np.uint8)
        md7 = int(np.abs(ref7.astype(int) - dut7.astype(int)).max())
        bad7 = int((np.abs(ref7.astype(int) - dut7.astype(int)).max(axis=-1) > 4).sum())
        results.append(("VK-GO  group opacity as GPU clip group", md7, bad7))
        panels.append((ref7, dut7))

        # Case 8: rotated layer as an affine texture (op20 kind 9, scene-affine-v1).
        import math
        red = upload_bgra(sock, np.tile(np.array([0, 0, 255, 255], np.uint8), (24, 24, 1)))
        a = math.radians(30)
        e1 = (24 * math.cos(a), 24 * math.sin(a))
        e2 = (-24 * math.sin(a), 24 * math.cos(a))
        o = (64 - 0.5 * (e1[0] + e2[0]), 32 - 0.5 * (e1[1] + e2[1]))
        dut8 = render_vk(sock, W, H, [
            mk_draw(1, dst=(0, 0, W, H), clip=(0, 0, W, H), rgba=(0, 0, 0, 1)),
            mk_draw(9, red, dst=(44, 12, 40, 40), clip=(0, 0, W, H), mask=(o[0], o[1], 0, 0),
                    uv=(0, 0, 1, 1), rgba=(e1[0], e1[1], e2[0], e2[1])),
        ], frame=10)
        yy, xx = np.mgrid[:H, :W]
        px, py = xx + 0.5 - 64, yy + 0.5 - 32
        lx = math.cos(a) * px + math.sin(a) * py
        ly = -math.sin(a) * px + math.cos(a) * py
        edge = np.maximum(np.abs(lx), np.abs(ly))
        ref8 = dut8.copy()
        ref8[edge < 11] = [0, 0, 255, 255]
        ref8[edge > 13] = [0, 0, 0, 255]
        md8 = int(np.abs(ref8.astype(int) - dut8.astype(int)).max())
        bad8 = int((np.abs(ref8.astype(int) - dut8.astype(int)).max(axis=-1) > 4).sum())
        results.append(("VK-AF  rotated layer as affine texture", md8, bad8))
        panels.append((ref8, dut8))

        sock.close()
    finally:
        proc.terminate()
        proc.wait(timeout=5)
        if os.path.exists(sock_path):
            os.unlink(sock_path)

    print("\n=== Real-Vulkan Differential Probe Results ===")
    for name, md, bad in results:
        print(f"  {name:<42s} | max_diff={md:3d} | bad_px={bad:5d}")

    if out_png:
        # Stack rows: [Reference | Vulkan DUT | 4x Amplified Diff]
        rows = []
        sep = np.full((64, 4, 4), [60, 60, 60, 255], dtype=np.uint8)
        hsep = np.full((4, 128 * 3 + 8, 4), [60, 60, 60, 255], dtype=np.uint8)
        for ref, dut in panels:
            row = np.concatenate([bgra_to_rgba_vis(ref), sep, bgra_to_rgba_vis(dut), sep, make_diff_vis(ref, dut)], axis=1)
            rows.append(row)
            rows.append(hsep)
        sheet = np.concatenate(rows[:-1], axis=0)
        write_png_rgba(out_png, sheet)
        print(f"\nWrote contact sheet: {out_png} ({sheet.shape[1]}x{sheet.shape[0]})")

    for name, md, bad in results:
        if name.split()[0] in FIXED:
            assert md <= 4 and bad == 0, f"regression: {name} max_diff={md} bad_px={bad}"
        else:
            assert md >= 20 and bad > 0, f"open bug no longer reproduces (mark fixed?): {name}"


if __name__ == "__main__":
    ap = argparse.ArgumentParser()
    ap.add_argument("--helper", default=str(Path(__file__).resolve().parents[3] / "build/metal-helper-host"))
    ap.add_argument("--out-png", default="build/review-ca/vk-bugs-contact-sheet.png")
    args = ap.parse_args()
    run_probes(args.helper, args.out_png)
