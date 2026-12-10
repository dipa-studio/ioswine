#!/usr/bin/env python3
"""Witness one real guest scene on a private fixture socket; never claim GPU completion."""
import argparse
import os
import socket
import struct
import sys
from collections import Counter
from math import isfinite

HEADER = struct.Struct('<6I')
SCENE = struct.Struct('<5I')
DRAW = struct.Struct('<2I23f')
MAGIC = (0x314D5749, 0x324D5749)


def exact(stream, n):
    data = stream.read(n)
    if len(data) != n:
        raise ValueError('short guest packet')
    return data


def receive(stream, expect_backdrop):
    textures = {}
    matrices = {}
    materials = {}
    serial = 0
    hello = False
    while True:
        envelope = stream.read(HEADER.size)
        if not envelope:
            return False  # a normal session close before any complete scene
        magic, version, op, n, status, flags = HEADER.unpack(envelope)
        if ((magic, version) != (MAGIC[op > 8], 1 + (op > 8)) or n > 64 << 20 or status or flags):
            raise ValueError('invalid IWM envelope')
        data = exact(stream, n)
        if op == 1 and not n and not hello:
            hello = True
            reply = b'CPU wire observer; no GPU'
        elif not hello:
            raise ValueError('missing HELLO')
        elif op == 10:
            fmt, w, h = struct.unpack_from('<3I', data)
            if fmt != 80 or not (0 < w <= 4096 and 0 < h <= 4096) or len(data) != 12 + w*h*4:
                raise ValueError('invalid packed texture')
            serial += 1
            # Count resources with actual spatial variation. Do not retain,
            # print or write image bytes, app data, paths or guest addresses.
            pixels = memoryview(data)[12:].cast('I')
            textures[serial] = any(value != pixels[0] for value in pixels)
            reply = struct.pack('<I', serial)
        elif op == 7:
            handle, = struct.unpack('<I', data)
            del textures[handle]
            reply = b''
        elif op == 21:
            coeff = struct.unpack('<20f', data)
            if not all(map(isfinite, coeff)):
                raise ValueError('non-finite matrix')
            if data not in matrices:
                if len(matrices) >= 64 or serial >= 1 << 24:
                    raise ValueError('matrix limit')
                serial += 1
                matrices[data] = serial
            reply = struct.pack('<I', matrices[data])
        elif op == 22:
            flags, v0, v1, v2, v3, luma_amt, sat, bright = struct.unpack('<I7f', data)
            if not flags or (flags & ~7) or not all(map(isfinite, (v0, v1, v2, v3, luma_amt, sat, bright))):
                raise ValueError('invalid backdrop material')
            if flags & 1:
                if not all(-4.0 <= c <= 4.0 for c in (v0, v1, v2, v3)) or not (0.0 <= luma_amt <= 1.0):
                    raise ValueError('invalid luma curve')
            elif (v0, v1, v2, v3, luma_amt) != (0.0, 0.0, 0.0, 0.0, 0.0):
                raise ValueError('non-canonical luma curve')
            if (flags & 2 and not (0.0 <= sat <= 4.0)) or (not (flags & 2) and sat != 1.0):
                raise ValueError('invalid material saturation')
            if (flags & 4 and not (-1.0 <= bright <= 1.0)) or (not (flags & 4) and bright != 0.0):
                raise ValueError('invalid material brightness')
            if data not in materials:
                if len(materials) >= 64 or serial >= 1 << 24:
                    raise ValueError('material limit')
                serial += 1
                materials[data] = serial
            reply = struct.pack('<I', materials[data])
        elif op == 20:
            w, h, count, output, frame = SCENE.unpack_from(data)
            if not (0 < w <= 4096 and 0 < h <= 4096 and count <= 2048 and output in (0, 1) and frame and
                    len(data) == SCENE.size + DRAW.size*count):
                raise ValueError('invalid scene')
            uses = Counter()
            varied = 0
            foreground = 0
            interior = 0
            amounts = []
            for kind, texture, *v in DRAW.iter_unpack(data[SCENE.size:]):
                if not all(map(isfinite, v)) or kind not in (1, 2, 3, 4, 5, 6) or not 0 < v[20] <= 1:
                    raise ValueError('invalid layer draw')
                if kind in (2, 5):
                    varied += textures[texture]
                    if kind == 5 and (v[16] not in matrices.values() or v[17:20] != [1., 0., 0.] or v[22]):
                        raise ValueError('incorrect vibrant mask parameters')
                    if (uses[3] or uses[4] or uses[6]) and textures[texture]:
                        foreground += 1
                elif texture:
                    raise ValueError('unexpected texture')
                if kind in (3, 4, 6) and (not sum(uses.values()) or not 0 <= v[22] <= 128):
                    raise ValueError('backdrop without preceding scene or sigma')
                if kind in (3, 4, 6) and v[3] < h and v[22] > 0:
                    interior += 1
                if kind == 4:
                    if not 0 <= v[16] <= 4 or any(v[17:20]):
                        raise ValueError('invalid saturate stage')
                    amounts.append((round(v[22], 3), round(v[16], 3)))
                if kind == 6:
                    if v[16] not in materials.values() or any(v[17:20]) or any(v[12:16]):
                        raise ValueError('incorrect backdrop material parameters')
                uses[kind] += 1
            # Intentionally fail the submit. Never forge an AHB ACK or return
            # CPU-generated pixels that could masquerade as a GPU result.
            reply = b'wire capture only'
            stream.write(HEADER.pack(magic, version, op, len(reply), 1, 0) + reply)
            stream.flush()
            print(f'captured frame={frame} extent={w}x{h} solid={uses[1]} textured={uses[2]} '
                  f'vibrant={uses[5]} nonuniform_textures={varied} backdrop={uses[3] + uses[4] + uses[6]} '
                  f'foreground_textures={foreground} sigma_px_and_saturation={amounts} '
                  'gpu=not-run', flush=True)
            if uses[1] and varied and (not expect_backdrop or interior and foreground):
                return True
            return False
        else:
            raise ValueError(f'unexpected opcode {op}')
        stream.write(HEADER.pack(magic, version, op, len(reply), 0, 0) + reply)
        stream.flush()


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('socket')
    p.add_argument('--expect-backdrop', action='store_true')
    args = p.parse_args()
    os.umask(0o077)
    with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as server:
        server.bind(args.socket)
        server.listen(1)
        print('ready: wire observer (fixture only)', flush=True)
        try:
            while True:
                conn, _ = server.accept()
                with conn, conn.makefile('rwb') as stream:
                    try:
                        if receive(stream, args.expect_backdrop):
                            return
                    except (OSError, ValueError, KeyError, struct.error) as exc:
                        print(f'declined: {exc}', file=sys.stderr, flush=True)
        finally:
            os.unlink(args.socket)


if __name__ == '__main__':
    main()
