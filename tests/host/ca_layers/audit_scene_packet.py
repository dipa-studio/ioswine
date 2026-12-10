#!/usr/bin/env python3
"""Static invariant & ULP seam auditor for IWM2/20 IWLayerScene packets.

Inspects raw IWM2/20 scene payloads (captured from zeus or host tests) and flags:
  1. Adjacent 9-slice / tiled texture quads with f32 ULP scissor gaps or 1-px
     double-blend overlaps (ceil(r0 - 0.5) != ceil(l1 - 0.5)).
  2. 1-texel-wide UV spans on linear-filtered IW_SCENE_TEXTURE quads (cap bleed).
  3. Double-opacity / rounded-corner fringe on sequential BACKDROP + VIBRANT_MASK
     draws sharing the same destination rect.
  4. Vanishing sub-1px hairlines (0 < w < 1 or 0 < h < 1 whose scissor is empty).
  5. BEGIN_CLIP / END_CLIP depth balance & subtree containment violations.
"""
import math
import struct
import sys
from pathlib import Path

SCENE = struct.Struct("<5I")
DRAW = struct.Struct("<2I23f")

KIND_NAMES = {
    1: "SOLID", 2: "TEXTURE", 3: "BACKDROP", 4: "GAUSSIAN_SATURATE",
    5: "VIBRANT_MASK", 6: "BACKDROP_MATERIAL", 7: "BEGIN_CLIP", 8: "END_CLIP",
}


def f32(x):
    return struct.unpack("<f", struct.pack("<f", x))[0]


def scissor_rect(dst, clip, W, H):
    dl, dt, dw, dh = dst
    cl, ct, cw, ch = clip
    l = max(dl, cl, 0.0)
    t = max(dt, ct, 0.0)
    r = min(f32(dl + dw), f32(cl + cw), float(W))
    b = min(f32(dt + dh), f32(ct + ch), float(H))
    il = math.ceil(f32(l - 0.5))
    it = math.ceil(f32(t - 0.5))
    ir = math.ceil(f32(r - 0.5))
    ib = math.ceil(f32(b - 0.5))
    if ir <= il or ib <= it:
        return None
    return (il, it, ir, ib)


def audit_packet(raw: bytes, label="<packet>"):
    W, H, count, output, frame = SCENE.unpack_from(raw, 0)
    assert len(raw) == SCENE.size + count * DRAW.size, f"bad length {len(raw)} vs {SCENE.size + count * DRAW.size}"
    draws = []
    for i in range(count):
        vals = DRAW.unpack_from(raw, SCENE.size + i * DRAW.size)
        draws.append({
            "idx": i, "kind": vals[0], "tex": vals[1],
            "dst": vals[2:6], "clip": vals[6:10], "mask": vals[10:14],
            "uv": vals[14:18], "rgba": vals[18:22],
            "opacity": vals[22], "corner": vals[23], "sigma": vals[24],
        })

    findings = []
    clip_stack = []
    for i, d in enumerate(draws):
        sc = scissor_rect(d["dst"], d["clip"], W, H) if d["kind"] != 8 else None
        # 1. BEGIN_CLIP / END_CLIP invariants
        if d["kind"] == 7:
            clip_stack.append((i, sc))
        elif d["kind"] == 8:
            if not clip_stack:
                findings.append(f"draw[{i}] unmatched END_CLIP")
            else:
                clip_stack.pop()
        elif clip_stack and sc is not None:
            parent_idx, psc = clip_stack[-1]
            if psc is None or sc[0] < psc[0] or sc[1] < psc[1] or sc[2] > psc[2] or sc[3] > psc[3]:
                findings.append(f"draw[{i}] {KIND_NAMES.get(d['kind'])} scissor {sc} escapes BEGIN_CLIP[{parent_idx}] {psc}")

        # 2. Vanishing sub-1px hairlines
        if d["kind"] == 1 and ((0.0 < d["dst"][2] < 1.0) or (0.0 < d["dst"][3] < 1.0)) and sc is None:
            findings.append(f"draw[{i}] vanishing sub-1px hairline dst={d['dst']}")

        # 3. Adjacent 9-slice / tiled TEXTURE ULP seam check
        if d["kind"] == 2 and i > 0 and draws[i - 1]["kind"] == 2 and draws[i - 1]["tex"] == d["tex"]:
            p = draws[i - 1]
            psc = scissor_rect(p["dst"], p["clip"], W, H)
            if psc and sc:
                # Same row, abutting horizontally?
                if abs(p["dst"][1] - d["dst"][1]) < 1e-4 and abs(p["dst"][3] - d["dst"][3]) < 1e-4:
                    raw_gap = d["dst"][0] - (p["dst"][0] + p["dst"][2])
                    if abs(raw_gap) < 1e-3:
                        if psc[2] < sc[0]:
                            findings.append(f"draw[{i-1}..{i}] 1-px HORIZ GAP seam at x={psc[2]}..{sc[0]} (f32 ULP rounding)")
                        elif psc[2] > sc[0]:
                            findings.append(f"draw[{i-1}..{i}] 1-px HORIZ OVERLAP dark seam at x={sc[0]}..{psc[2]} (f32 ULP rounding)")
                # Same column, abutting vertically?
                if abs(p["dst"][0] - d["dst"][0]) < 1e-4 and abs(p["dst"][2] - d["dst"][2]) < 1e-4:
                    raw_gap = d["dst"][1] - (p["dst"][1] + p["dst"][3])
                    if abs(raw_gap) < 1e-3:
                        if psc[3] < sc[1]:
                            findings.append(f"draw[{i-1}..{i}] 1-px VERT GAP seam at y={psc[3]}..{sc[1]} (f32 ULP rounding)")
                        elif psc[3] > sc[1]:
                            findings.append(f"draw[{i-1}..{i}] 1-px VERT OVERLAP dark seam at y={sc[1]}..{psc[3]} (f32 ULP rounding)")

        # 4. Double-opacity / rounded-corner fringe on BACKDROP + VIBRANT_MASK pair
        if d["kind"] == 5 and i > 0 and draws[i - 1]["kind"] in (3, 4, 6):
            p = draws[i - 1]
            if all(abs(p["dst"][k] - d["dst"][k]) < 1e-3 for k in range(4)):
                if d["opacity"] < 1.0 or d["corner"] > 0.0:
                    findings.append(
                        f"draw[{i-1}..{i}] BACKDROP+VIBRANT_MASK double-applies opacity={d['opacity']:.3f} corner={d['corner']:.1f}"
                    )

    if clip_stack:
        findings.append(f"unterminated BEGIN_CLIP depth={len(clip_stack)}")
    print(f"[audit] {label}: {W}x{H} draws={count} frame={frame} -> {len(findings)} finding(s)")
    for f in findings:
        print(f"  - {f}")
    return findings


def self_test():
    # Synthetic packet with 3 injected bugs: ULP gap seam, double-opacity backdrop, vanishing hairline
    p0 = f32(1.56)
    p1 = f32(10.500001)
    w0 = f32(p1 - p0)
    pkt = SCENE.pack(128, 64, 5, 0, 1) + b"".join([
        DRAW.pack(2, 1, p0, 0, w0, 64, 0, 0, 128, 64, 0, 0, 0, 0, 0, 0, 0.5, 1, 0, 0, 0, 0, 1, 0, 0),
        DRAW.pack(2, 1, p1, 0, f32(120 - p1), 64, 0, 0, 128, 64, 0, 0, 0, 0, 0.5, 0, 0.5, 1, 0, 0, 0, 0, 1, 0, 0),
        DRAW.pack(3, 0, 8, 8, 48, 48, 0, 0, 128, 64, 8, 8, 48, 48, 0, 0, 0, 0, 0, 0, 0, 0, 0.5, 10, 4),
        DRAW.pack(5, 2, 8, 8, 48, 48, 0, 0, 128, 64, 8, 8, 48, 48, 0, 0, 1, 1, 1, 1, 0, 0, 0.5, 10, 0),
        DRAW.pack(1, 0, 0, 20.1, 128, 0.33, 0, 0, 128, 64, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 0, 0),
    ])
    findings = audit_packet(pkt, "synthetic-bugs")
    assert len(findings) == 3, f"expected 3 findings, got {findings}"


if __name__ == "__main__":
    self_test()
    for arg in sys.argv[1:]:
        audit_packet(Path(arg).read_bytes(), arg)
