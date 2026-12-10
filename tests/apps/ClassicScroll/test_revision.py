"""Host controls: only known private Yattee reference PNGs; no image or row data written/logged."""
import ctypes as c
import hashlib
from pathlib import Path
import struct
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[3]
REFS = {
    '071-yattee/pc-after/shot-2.png': '79fa96fef9d6ef284ba78578715df09e966b25114dfc77b221d958f0348d13cb',
    '071-yattee/after-release/1-browsing.png': '0eb75e485e57d09bdc5b304d696c905d73abcd4a731e4ccea6caf0ccb25bb8f5',
}
TAG = b'12345678abcdef01'


class Image(c.Structure):
    _fields_ = [('sha', c.c_ubyte * 32), ('w', c.c_uint32), ('h', c.c_uint32), ('flags', c.c_uint32)]


class Binding(c.Structure):
    _fields_ = [('id', c.c_uint32), ('image', Image)]


def draw(kind, handle, dst, *, clip=(0, 0, 1080, 2400), opacity=1, rgba=(0, 0, 0, 0), uv=None, sigma=0):
    uv = uv if uv is not None else ((0, 0, 1, 1) if kind in (2, 5) else (0, 0, 0, 0))
    return struct.pack('<II23f', kind, handle, *dst, *clip, 0, 0, 0, 0, *uv, *rgba, opacity, 0, sigma)


def exercise(lib, path):
    # Fixed label-side crops from two different rows, in the same private
    # references as pixels.py. This constructs op20 controls, not native wire captures.
    crops = []
    for top in [352, 432]:
        p = subprocess.run(['magick', str(path), '-resize', '360x800!', '-crop', f'236x32+30+{top}',
                            '+repage', '-alpha', 'on', '-depth', '8', 'bgra:-'], capture_output=True, check=True)
        assert len(p.stdout) == 236*32*4
        crops.append(p.stdout)

    def uploaded(data):
        im = Image()
        lib.scroll_image_id(data, len(data), 236, 32, lib.cs_sha256, c.byref(im))
        return im

    images = list(map(uploaded, crops))
    assert all(im.flags == 3 and bytes(im.sha) == hashlib.sha256(crop).digest() for im, crop in zip(images, crops))
    assert bytes(images[0].sha) != bytes(images[1].sha)
    rows = [(90, 900, 708, 96), (90, 1140, 708, 96)]
    def scene(ids=(5, 7), dy=0):
        return [draw(2, id, (x, y+dy, w, h)) for id, (x, y, w, h) in zip(ids, rows)]
    def key(draws, ids=(5, 7), tex=None, seq=4, run=TAG, output=1):
        im = tex if tex is not None else images
        bindings = (Binding * len(ids))(*(Binding(id, image) for id, image in zip(ids, im)))
        packet = struct.pack('<5I', 1080, 2400, len(draws), output, seq) + b''.join(draws)
        return lib.scroll_rows_id(packet, len(packet), bindings, len(bindings), run, lib.cs_sha256)

    a = key(scene())
    assert a and key(scene((9, 99)), ids=(9, 99), seq=952) == a
    assert key(scene()[::-1]) == a  # disjoint opaque patches: paint order has no visual effect
    assert key(scene(dy=-12)) not in (0, a)
    assert key(scene(), tex=images[::-1]) not in (0, a)  # identical rectangles with changed actual content
    assert key(scene(), run=b'abcdef0123456789') not in (0, a)
    assert key(scene(), output=0) == key([]) == 0
    assert key(scene(), ids=(5, 8)) == 0
    for other in [draw(1, 0, (1000, -90, 10, 10), rgba=(1, 1, 1, 1)),
                  draw(2, 555, rows[0], opacity=0), draw(2, 12, rows[1], clip=(0, 0, 0, 0))]:
        assert key(scene()+[other]) == a
    assert key([draw(2, 55, rows[0])] + scene()) == a  # fully covered older draw can't advance key
    assert key(scene() + [draw(1, 0, rows[0], rgba=(1, 1, 1, 1))]) == 0
    assert key(scene() + [draw(1, 0, (92, 912, 2, 3), rgba=(1, 1, 1, .4))]) == 0
    assert key([draw(2, 5, rows[0], uv=(.1, 0, .9, 1)), scene()[1]]) == 0
    assert key(scene(), tex=[uploaded(bytes(236*32*4)), images[1]]) == 0
    mask = uploaded((bytes([0,0,0,255])*118 + bytes(118*4))*32)
    assert mask.flags == 1
    assert key(scene(), tex=[mask, mask]) == 0
    assert key([draw(1, 0, (0,0,1080,2400), rgba=(1,1,1,1))] + scene(), tex=[mask, mask]) != 0
    assert key([draw(1, 0, (0,0,1080,2400), rgba=(0,0,0,1))] + scene(), tex=[mask, mask]) == 0
    # Kind 5 (IW_SCENE_VIBRANT_MASK): valid outside body without hashing matrix/texture handles.
    assert key(scene() + [draw(5, 88, (120, 2200, 60, 60), rgba=(3, 1, 0, 0))]) == a
    assert key(scene() + [draw(5, 999, (120, 40, 60, 60), rgba=(16777216, 1, 0, 0))]) == a
    # Kind 5 overlapping body is a conservative occluder, unless zero opacity / empty clip.
    assert key(scene() + [draw(5, 88, (92, 912, 20, 20), opacity=0.5, rgba=(3, 1, 0, 0))]) == 0
    assert key(scene() + [draw(5, 88, rows[0], opacity=0, rgba=(3, 1, 0, 0))]) == a
    assert key(scene() + [draw(5, 88, rows[0], clip=(0, 0, 0, 0), rgba=(3, 1, 0, 0))]) == a
    # Kind 5 is never an eligible text row and never satisfies light_underlay for a mask row.
    assert key([draw(5, 5, rows[0], rgba=(3, 1, 0, 0)), scene()[1]]) == 0
    assert key([draw(1, 0, (0, 0, 1080, 2400), rgba=(1, 1, 1, 1)),
                draw(5, 88, rows[0], rgba=(3, 1, 0, 0))] + scene(), tex=[mask, mask]) == 0
    # Kind 6 (IW_SCENE_BACKDROP_MATERIAL): valid outside body (e.g. nav bar) without hashing handles.
    assert key(scene() + [draw(6, 0, (0, 0, 1080, 300), rgba=(1, 0, 0, 0), sigma=67.5)]) == a
    assert key(scene() + [draw(6, 0, (0, 0, 1080, 300), rgba=(16777216, 0, 0, 0), sigma=0)]) == a
    # Kind 6 overlapping body is a conservative occluder, unless zero opacity / empty clip.
    assert key(scene() + [draw(6, 0, (0, 880, 1080, 140), opacity=0.8, rgba=(1, 0, 0, 0), sigma=67.5)]) == 0
    assert key(scene() + [draw(6, 0, rows[0], opacity=0, rgba=(1, 0, 0, 0), sigma=67.5)]) == a
    assert key(scene() + [draw(6, 0, rows[0], clip=(0, 0, 0, 0), rgba=(1, 0, 0, 0), sigma=67.5)]) == a
    # Kind 6 is never an eligible text row and never satisfies light_underlay for a mask row.
    assert key([draw(6, 0, rows[0], rgba=(1, 0, 0, 0), sigma=10), scene()[1]]) == 0
    assert key([draw(1, 0, (0, 0, 1080, 2400), rgba=(1, 1, 1, 1)),
                draw(6, 0, rows[0], rgba=(1, 0, 0, 0), sigma=10)] + scene(), tex=[mask, mask]) == 0
    # Malformed kind 5, kind 6 and unknown draw kinds are rejected.
    for bad in [
        draw(5, 0, (120, 2200, 60, 60), rgba=(3, 1, 0, 0)),
        draw(5, 88, (120, 2200, 60, 60), rgba=(0, 1, 0, 0)),
        draw(5, 88, (120, 2200, 60, 60), rgba=(1.5, 1, 0, 0)),
        draw(5, 88, (120, 2200, 60, 60), rgba=(16777218, 1, 0, 0)),
        draw(5, 88, (120, 2200, 60, 60), rgba=(float('nan'), 1, 0, 0)),
        draw(5, 88, (120, 2200, 60, 60), rgba=(float('inf'), 1, 0, 0)),
        draw(5, 88, (120, 2200, 60, 60), rgba=(3, 0, 0, 0)),
        draw(5, 88, (120, 2200, 60, 60), rgba=(3, 1, 0.5, 0)),
        draw(5, 88, (120, 2200, 60, 60), rgba=(3, 1, 0, 0.5)),
        draw(5, 88, (120, 2200, 60, 60), rgba=(3, 1, 0, 0), sigma=1),
        draw(6, 5, (0, 0, 1080, 300), rgba=(1, 0, 0, 0), sigma=67.5),
        draw(6, 0, (0, 0, 1080, 300), rgba=(0, 0, 0, 0), sigma=67.5),
        draw(6, 0, (0, 0, 1080, 300), rgba=(1.5, 0, 0, 0), sigma=67.5),
        draw(6, 0, (0, 0, 1080, 300), rgba=(16777218, 0, 0, 0), sigma=67.5),
        draw(6, 0, (0, 0, 1080, 300), rgba=(float('nan'), 0, 0, 0), sigma=67.5),
        draw(6, 0, (0, 0, 1080, 300), rgba=(float('inf'), 0, 0, 0), sigma=67.5),
        draw(6, 0, (0, 0, 1080, 300), rgba=(1, 0.5, 0, 0), sigma=67.5),
        draw(6, 0, (0, 0, 1080, 300), rgba=(1, 0, 0.5, 0), sigma=67.5),
        draw(6, 0, (0, 0, 1080, 300), rgba=(1, 0, 0, 0.5), sigma=67.5),
        draw(6, 0, (0, 0, 1080, 300), rgba=(1, 0, 0, 0), uv=(0, 0, 1, 1), sigma=67.5),
        draw(6, 0, (0, 0, 1080, 300), rgba=(1, 0, 0, 0), uv=(float('nan'), 0, 0, 0), sigma=67.5),
        draw(6, 0, (0, 0, 1080, 300), rgba=(1, 0, 0, 0), sigma=-1),
        draw(6, 0, (0, 0, 1080, 300), rgba=(1, 0, 0, 0), sigma=129),
        draw(7, 0, (120, 2200, 60, 60), rgba=(0, 0, 0, 0)),
    ]:
        assert key(scene() + [bad]) == 0


def main(build):
    with tempfile.TemporaryDirectory(dir=ROOT/'build') as tmp:
        shared = str(Path(tmp)/'revision.so')
        subprocess.run(['clang', '-std=c11', '-shared', '-fPIC', '-Wall', '-Wextra', '-Werror', '-O2',
                        '-Ilibsystem_kernel/src', 'tests/apps/ClassicScroll/revision.c',
                        'libsystem_kernel/src/csops.c', 'libsystem_kernel/src/bplist.c', '-o', shared], cwd=ROOT, check=True)
        lib = c.CDLL(shared)
        lib.scroll_rows_id.restype = c.c_uint64
        lib.scroll_rows_id.argtypes = [c.c_void_p,c.c_size_t,c.POINTER(Binding),c.c_size_t,c.c_void_p,c.c_void_p]
        lib.scroll_image_id.argtypes = [c.c_void_p,c.c_size_t,c.c_uint32,c.c_uint32,c.c_void_p,c.POINTER(Image)]
        for name, expected in REFS.items():
            path = build/name
            assert hashlib.sha256(path.read_bytes()).hexdigest() == expected
            exercise(lib,path)
    print('Private Browsing row controls: both capture references, movement, texture content, reupload, clipping and occlusion passed.')


if __name__ == '__main__':
    main(Path(sys.argv[1]))
