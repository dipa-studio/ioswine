"""Match the staged EGL pair to the lead's successful private zeus GLESProbe."""
import argparse
import hashlib
from pathlib import Path
import re
import shutil

BUNDLE = 'root/System/Library/Extensions/IOSwineGLEngine.bundle/'
ENGINE = BUNDLE + 'IOSwineGLEngine'
PLIST = BUNDLE + 'Info.plist'
LEGACY = {'gles-helper': 'b017a96316852507a0cfb6916e9a4081eb3db51af55ccd1cf6cce058d9c734c2',
          ENGINE: 'e94d336495b7f205c2426a08cb45d2f6dda53ef9305dd12eaf6ffdf84b020fc7',
          PLIST: 'cf0ec5a09d7a42da15fb3518b7786d409825d87bf9ae12894509f24bd7cada99'}


def digests(lines):
    result = {}
    for line in lines:
        match = re.fullmatch(r'([0-9a-f]{64})  (?:\./)?(.+)', line)
        if not match or match[2] in result:
            raise ValueError('invalid or duplicate artifact digest: '+line)
        result[match[2]] = match[1]
    return result


def probe_inputs(manifest):
    run = manifest.parent.name
    lines = manifest.read_text().splitlines()
    if (manifest.name != 'device.log' or not re.fullmatch(r'iwgles-[A-Za-z0-9]+', run) or
            not lines or lines[-1] != '[exit 0]'):
        raise ValueError('expected a completed zeus GLESProbe device.log')
    hashes = digests(lines[:-1])
    probe_bundle = 'sysroot/System/Library/Extensions/IOSwineGLEngine.bundle/'
    files = {'gles-helper':'helper', ENGINE:probe_bundle+'IOSwineGLEngine', PLIST:probe_bundle+'Info.plist'}
    if not {*files.values(), 'GLESProbe', 'kernel.dylib', 'loader'} <= hashes.keys():
        raise ValueError('incomplete GLESProbe device manifest (include engine, helper and plist)')
    if hashes[files[PLIST]] != LEGACY[PLIST]:
        raise ValueError('wrong pinned GLES bundle Info.plist in probe')
    helper = (manifest.parent/'helper.log').read_text().splitlines()
    banner = f'gles-helper: IWG1 listening: /data/local/tmp/ioswine/{run}/g.sock (EGL '
    if not any(line.startswith(banner) and ' | Qualcomm | Adreno (TM) 730 | OpenGL ES ' in line for line in helper):
        raise ValueError('missing Adreno GLESProbe helper for '+run)
    guest = (manifest.parent/'guest.log').read_text(errors='replace').splitlines()
    checks = ('GLESProbe: triangle=ok readback=4096/4096 iosurface=64x64/BGRA',
              'GLESProbe: glkview_layout1=ok iosurface=96x64/BGRA matched=6144/6144 seed=',
              'GLESProbe: glkview_resize=ok iosurface=64x48/BGRA matched=3072/3072 seed=',
              'GLESProbe: glkview_lifecycle=ok (0x0->96x64->64x48->0x0)', 'GLESProbe: PASS')
    for check in checks:
        if check.endswith('='):
            ok = any(re.fullmatch(re.escape(check)+r'[1-9]\d*', line) for line in guest)
        else:
            ok = check in guest
        if not ok:
            raise ValueError('missing native GLESProbe result: '+check)
    return {name: hashes[src] for name,src in files.items()}


def expected_inputs(out):
    evidence = out/'gles-probe'
    if not evidence.exists():
        return LEGACY
    manifests = list(evidence.glob('*/device.log'))
    if len(manifests) != 1:
        raise ValueError('expected one retained GLESProbe device manifest')
    return probe_inputs(manifests[0])


def stage(out, manifest):
    if manifest:
        dest = out/'gles-probe'/manifest.parent.name
        dest.mkdir(parents=True)
        if manifest.name != 'device.log':
            raise ValueError('supply the GLESProbe device.log')
        for name in ('device.log','guest.log','helper.log'):
            shutil.copyfile(manifest.parent/name, dest/name)
    for name, digest in expected_inputs(out).items():
        if hashlib.sha256((out/'payload'/name).read_bytes()).hexdigest() != digest:
            raise ValueError('GLESProbe digest disagrees with staged '+name)


if __name__ == '__main__':
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('out',type=Path); p.add_argument('manifest',type=Path,nargs='?')
    args = p.parse_args(); stage(args.out, args.manifest)
