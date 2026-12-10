#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Compare captured GPU pixels to an independent full-resolution Gaussian (numpy only)."""
import json
import struct
import sys
import zlib
from pathlib import Path

import numpy as np


W, H = 192, 128
Y, X = np.mgrid[:H, :W] + 0.5
BAR = (18.25, 16.5, 180.25, 107.5)
CLIP = (38, 32, 161, 117)
TINTS = {"light": np.array([.28] * 4), "dark": np.array([.009, .012, .018, .30])}


def gaussian(src, sigma):
    # Reference never downscales. Extend only at the actual canvas edges.
    radius = int(np.ceil(sigma * 3))
    weights = np.exp(-.5 * (np.arange(-radius, radius + 1) / sigma) ** 2)
    weights /= weights.sum()
    for axis in (0, 1):
        pad = [(0, 0)] * src.ndim
        pad[axis] = (radius, radius)
        padded = np.pad(src, pad, mode="edge")
        windows = np.lib.stride_tricks.sliding_window_view(padded, len(weights), axis=axis)
        src = windows @ weights
    return src


def mask(bounds, clip, radius, opacity):
    l, t, r, b = bounds
    qx = abs(X - (l + r) / 2) - (r - l) / 2 + radius
    qy = abs(Y - (t + b) / 2) - (b - t) / 2 + radius
    distance = np.hypot(np.maximum(qx, 0), np.maximum(qy, 0)) + np.minimum(np.maximum(qx, qy), 0) - radius
    l, t, r, b = clip
    inside = (X >= l) & (X < r) & (Y >= t) & (Y < b)
    return (opacity * inside * np.clip(.5 - distance, 0, 1))[..., None]


def over(top, below):
    return top + (1 - top[..., 3:4]) * below


def coat(src, blur, tint, k):
    return (1 - k) * src + k * over(tint, blur)


def byte_image(image):
    return np.clip(np.rint(image * 255), 0, 255).astype(np.uint8)


def errors(image, reference, roi):
    diff = np.abs(byte_image(image).astype(float) - byte_image(reference))[roi]
    return {"mae": round(float(diff.mean()), 3), "p99": float(np.percentile(diff, 99)), "max": int(diff.max())}


def png(path, rgb):
    def chunk(tag, body):
        checksum = zlib.crc32(tag + body) & 0xffffffff
        return struct.pack(">I", len(body)) + tag + body + struct.pack(">I", checksum)
    h, w, _ = rgb.shape
    rows = b"".join(b"\0" + row.tobytes() for row in rgb)
    path.write_bytes(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">2I5B", w, h, 8, 2, 0, 0, 0))
                     + chunk(b"IDAT", zlib.compress(rows, 9)) + chunk(b"IEND", b""))


def rgb(image):
    # The captures are premultiplied. Put them on a neutral checker for human viewing.
    checker = (.62 + ((X.astype(int) // 8 + Y.astype(int) // 8) % 2) * .14)[..., None]
    return byte_image(image[..., :3] + (1 - image[..., 3:4]) * checker)


def check(directory):
    def load(name):
        return np.fromfile(directory / f"{name}.rgba", np.uint8).reshape(H, W, 4).astype(float) / 255
    def require(test, message):
        if not test:
            raise ValueError(message)
    src = [load(f"bg-{i}") for i in range(2)]
    fg = load("fg")
    kernels = [gaussian(s, 6) for s in src]
    k = mask(BAR, CLIP, 40, .875)
    inside = k[..., 0] > 0
    empty = fg[..., 3] == 0
    opaque = fg[..., 3] == 1
    roi = (k[..., 0] > .85) & empty
    partial = (k[..., 0] > 0) & (k[..., 0] < .87) & empty
    outside = ~inside & empty
    require(opaque.sum() > 80 and (fg[..., 3] > 0).sum() > opaque.sum(), "missing opaque/thin or translucent foreground")
    require(roi.sum() > 8000 and partial.sum() > 20, "invalid ROI/mask fixture")
    require(np.any(src[0][..., 3] < .5), "premultiplied alpha not exercised")
    results = {}
    actual = {}
    reference = {}
    visuals = []
    for style, tint in TINTS.items():
        actual[style] = [load(f"{style}-{i}") for i in range(2)]
        reference[style] = []
        for i, image in enumerate(actual[style]):
            expect = over(fg, coat(src[i], kernels[i], tint, k))
            reference[style].append(expect)
            e = errors(image, expect, inside)
            # Three RGBA8 intermediate writes, two blend rounds, finite down/upsampling.
            require(e["mae"] < 2.0 and e["p99"] <= 8 and e["max"] <= 16, f"{style}-{i} Gaussian ROI: {e}")
            curve = errors(image, expect, partial)
            require(curve["p99"] <= 8, f"{style}-{i} corner coverage: {curve}")
            require(errors(image, src[i], outside)["max"] == 0, f"{style}-{i} outside clip/rounded shape changed")
            require(errors(image, fg, opaque)["max"] == 0, f"{style}-{i} blurred or occluded foreground")
            require(np.max(image[..., :3] - image[..., 3:4]) <= 1/255 + 1e-8, "invalid premultiplied output")
            # Independent wrong images must fail the same ROI check that the GPU passes.
            negatives = {
                "flat_fill": over(fg, (1-k)*src[i] + k*np.array([.55,.55,.55,1.])),
                "flat_tint_over_unblurred": over(fg, coat(src[i], src[i], tint, k)),
                "stale_filtered_background": over(fg, coat(src[i], kernels[1-i], tint, k)),
                "whole_frame_and_foreground_blurred": over(tint, gaussian(over(fg, src[i]), 6)),
            }
            wrong = {name: errors(n, expect, roi)["mae"] for name, n in negatives.items()}
            # A whole-scene filter can resemble a correct material inside its ROI; its
            # unblurred exterior and exact opaque glyphs are separate acceptance conditions.
            for name in ("flat_fill", "flat_tint_over_unblurred", "stale_filtered_background"):
                require(wrong[name] > 4, f"weak {name} negative fixture: {wrong[name]}")
            whole = negatives["whole_frame_and_foreground_blurred"]
            wrong["whole_frame_outside_mae"] = errors(whole, src[i], outside)["mae"]
            wrong["whole_frame_foreground_mae"] = errors(whole, fg, opaque)["mae"]
            require(min(wrong["whole_frame_outside_mae"],wrong["whole_frame_foreground_mae"]) > 8,"whole-image negative did not fail")
            # Distinguish importing scene neighbors from clamping to the visible bar.
            left, top, right, _ = CLIP
            bottom = int(np.ceil(BAR[3]))
            clamped = np.pad(src[i][top:bottom, left:right], ((top,H-bottom),(left,W-right),(0,0)), mode="edge")
            no_halo = over(fg, coat(src[i], gaussian(clamped, 6), tint, k))
            edge = roi & ((X < left+3) | (X > right-3) | (Y < top+3) | (Y > bottom-3))
            halo = errors(image, expect, edge)["mae"]
            bad_halo = errors(image, no_halo, edge)["mae"]
            require(bad_halo > halo+2.0, f"{style}-{i}: no evidence of halo: {halo}, {bad_halo}")
            results[f"{style}-{i}"] = {"gpu_vs_gaussian_8bit":e, "corner":curve, "halo_edge_mae":halo, "missing_halo_mae":bad_halo, "negative_mae":wrong}
        motion = errors(actual[style][0], actual[style][1], roi)["mae"]
        require(motion > 5, f"stale {style} frames")
        results[f"{style}_moving_roi_mae"] = motion
    require(errors(actual["light"][0],actual["dark"][0],roi)["mae"] > 15,"styles indistinguishable")
    # Second backdrop includes the first effect, foreground and an intervening color band.
    stack_src = load("stack-input")
    stack = load("stack")
    stripe = (X>=21) & (X<53) & (Y>=64) & (Y<73)
    require(errors(stack_src,actual["light"][1],~stripe)["max"] == 0,"wrong stacking input")
    require(errors(stack_src,actual["light"][1],stripe)["mae"] > 25,"missing intervening layer")
    k2 = mask((-11.5,51.,109.,141.),(0,0,W,H),14,.78)
    tint2 = np.array([.02,.08,.02,.15])
    expected = coat(stack_src, gaussian(stack_src,3), tint2,k2)
    e = errors(stack,expected,k2[...,0]>0)
    require(e["mae"] < 2.0 and e["p99"] <= 8 and e["max"] <= 16, f"stack/scene edge: {e}")
    require(errors(stack,stack_src,k2[...,0]==0)["max"] == 0,"stack changed uncovered samples")
    reordered = coat(stack_src, gaussian(src[1],3),tint2,k2)
    bad_order = errors(stack,reordered,stripe)["mae"]
    require(bad_order > 10, f"stack order negative too similar: {bad_order}")
    results["stack"] = {"gpu_vs_gaussian_8bit":e,"reordered_stripe_mae":bad_order}
    strip = load("strip")
    rows = (Y >= 35) & (Y < 63)
    e = errors(strip, over(np.array([.1]*4),gaussian(stack,16)), rows)
    require(e["mae"] < 2 and e["p99"] <= 8 and e["max"] <= 16, f"one-draw classic toolbar: {e}")
    require(errors(strip,stack,~rows)["max"] == 0,"pixels outside full-coverage render area changed")
    results["full_coverage_strip"] = e
    require(np.array_equal(load("identity"), strip), "sigma=0 and tint=0 changed colors")
    # Columns: moving input, light GPU, full-res light reference, dark GPU, dark reference.
    for i in range(2):
        row = [src[i], actual["light"][i], reference["light"][i], actual["dark"][i], reference["dark"][i]]
        visuals.append(np.concatenate([rgb(img) for img in row], axis=1))
    png(directory/"frames.png", np.concatenate(visuals,axis=0))
    # Zoom into the same location to see sharper foreground on changing material.
    zoom = [rgb(img)[44:89,64:137].repeat(3,0).repeat(3,1) for img in (src[0],actual["light"][0],actual["light"][1],actual["dark"][1])]
    png(directory/"roi.png", np.concatenate(zoom,axis=1))
    png(directory/"stack.png",np.concatenate([rgb(stack_src),rgb(stack),rgb(expected)],axis=1))
    results["samples"] = {"interior":int(roi.sum()),"outside_exact":int(outside.sum()),"foreground_exact":int(opaque.sum()),"partial_edge":int(partial.sum())}
    report = json.dumps(results,indent=2,sort_keys=True)
    (directory/"pixels.json").write_text(report+"\n")
    print(report)
    print("PASS: moving GPU backdrops, crop halo, coverage, premultiplied alpha, sharp foreground and stacking; negative controls rejected")


if __name__ == "__main__":
    if len(sys.argv) != 2:
        raise SystemExit("usage: check-evidence.py DIRECTORY")
    check(Path(sys.argv[1]))
