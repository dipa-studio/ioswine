#!/usr/bin/env python3
"""Regenerate tbd/*.tbd for UIKitCTS from a symbol->image map.

usage: gen_tbd.py <symimg.txt>
symimg.txt lines are "<symbol> <image-leaf>" as printed by
  llvm-nm -u UIKitCTS.o | while read s; do ipsw dyld symaddr DSC "$s" | head -1; done
Only symbol names are written; no Apple binary content is copied.
"""
import collections
import sys
from pathlib import Path

INSTALL = {
    'libobjc.A.dylib': '/usr/lib/libobjc.A.dylib',
    'Foundation': '/System/Library/Frameworks/Foundation.framework/Foundation',
    'CoreFoundation': '/System/Library/Frameworks/CoreFoundation.framework/CoreFoundation',
    'QuartzCore': '/System/Library/Frameworks/QuartzCore.framework/QuartzCore',
    'CoreGraphics': '/System/Library/Frameworks/CoreGraphics.framework/CoreGraphics',
    'UIKitCore': '/System/Library/PrivateFrameworks/UIKitCore.framework/UIKitCore',
    'UIFoundation': '/System/Library/PrivateFrameworks/UIFoundation.framework/UIFoundation',
    'ShareSheet': '/System/Library/PrivateFrameworks/ShareSheet.framework/ShareSheet',
    'libMobileGestalt.dylib': '/usr/lib/libMobileGestalt.dylib',
    'CoreAutoLayout': '/System/Library/PrivateFrameworks/CoreAutoLayout.framework/CoreAutoLayout',
}
LIBSYSTEM = '/usr/lib/libSystem.B.dylib'


def main():
    groups = collections.defaultdict(lambda: ([], []))
    for line in Path(sys.argv[1]).read_text().splitlines():
        sym, image = line.split()[:2]
        install = INSTALL.get(image) or (LIBSYSTEM if image.startswith('lib') else None)
        if not install:
            raise SystemExit(f'no install name for {sym} in {image}')
        classes, symbols = groups[install]
        if sym.startswith('_OBJC_CLASS_$_'):
            classes.append(sym[len('_OBJC_CLASS_$_'):])
        elif sym.startswith('_OBJC_METACLASS_$_'):
            pass
        else:
            symbols.append(sym)
    out = Path(__file__).resolve().parent/'tbd'
    out.mkdir(exist_ok=True)
    for f in out.glob('*.tbd'):
        f.unlink()
    for install, (classes, symbols) in sorted(groups.items()):
        name = install.rsplit('/', 1)[1].split('.')[0]
        body = ['--- !tapi-tbd', 'tbd-version: 4', 'targets: [ arm64-ios ]', f"install-name: '{install}'", 'exports:',
                '  - targets: [ arm64-ios ]']
        if classes:
            body.append(f"    objc-classes: [ {', '.join(sorted(set(classes)))} ]")
        if symbols:
            body.append(f"    symbols: [ {', '.join(sorted(set(symbols)))} ]")
        body.append('...')
        (out/f'{name}.tbd').write_text('\n'.join(body) + '\n')
        print(name, len(classes), len(symbols))


if __name__ == '__main__':
    main()
