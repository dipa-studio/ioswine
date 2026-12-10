#!/usr/bin/env python3
"""Compare the plugin's Metal classes against the 23G90 Metal protocol surface.

  protocol_coverage.py generate <class-dump.txt>... > mtl23g90-methods.txt
      Compact the `ipsw class-dump <DSC> Metal --proto '^MTL'` (+ `--class` for the Apple
      superclasses) output into "P <proto> <parents>" / "C <class> <super>" blocks of
      "<kind> <selector> <return type>" lines (kind: req / opt / inst / cls).
  protocol_coverage.py check <mtl23g90-methods.txt> <plugin.o> <IOSwineMetal.m> [allowlist]
      For every class that adopt()s a protocol, list required instance selectors that neither
      the class, its plugin superclasses nor its Apple superclass implement. Selectors in the
      allowlist ("<Class> <selector>" lines) are tolerated; anything else fails.
"""
import re, subprocess, sys


def selector(decl):
    body = re.sub(r'^[-+]\s*\([^)]*(?:\([^)]*\)[^)]*)*\)\s*', '', decl.strip().rstrip(';'))
    parts = re.findall(r'(\w+)\s*:', body)
    return ''.join(p + ':' for p in parts) if parts else body.split()[0]


def generate(paths):
    out = []
    for path in paths:
        kind, mode = None, 'req'
        for line in open(path, encoding='utf-8', errors='replace'):
            line = line.rstrip()
            m = re.match(r'@protocol (\w+)(?: <([^>]*)>)?', line)
            if m:
                parents = (m.group(2) or '').replace(' ', '')
                out.append(f'P {m.group(1)} {parents}'); kind, mode = 'P', 'req'; continue
            m = re.match(r'@interface (\w+) : (\w+)', line)
            if m:
                out.append(f'C {m.group(1)} {m.group(2)}'); kind = 'C'; continue
            if line.startswith('@required'): mode = 'req'; continue
            if line.startswith('@optional'): mode = 'opt'; continue
            if line.startswith('@end'): kind = None; continue
            if kind and re.match(r'[-+] \(', line):
                ret = re.match(r'[-+] \(([^)]*)\)', line).group(1).replace(' ', '')
                if kind == 'P':
                    k = mode if line[0] == '-' else 'cls'
                else:
                    k = 'inst' if line[0] == '-' else 'cls'
                out.append(f'  {k} {selector(line)} {ret}')
    print('\n'.join(out))


def load(path):
    protos, classes, cur = {}, {}, None
    for line in open(path):
        f = line.split()
        if not f: continue
        if f[0] == 'P':
            cur = protos.setdefault(f[1], {'parents': [p for p in (f[2] if len(f) > 2 else '').split(',') if p],
                                           'req': set(), 'opt': set()})
        elif f[0] == 'C':
            cur = classes.setdefault(f[1], {'super': f[2], 'inst': set()})
        elif f[0] in ('req', 'opt') and 'req' in cur:
            cur[f[0]].add(f[1])
        elif f[0] == 'inst' and 'inst' in cur:
            cur['inst'].add(f[1])
    return protos, classes


def required(protos, name, seen=None):
    seen = set() if seen is None else seen
    if name in seen or name == 'NSObject' or name not in protos: return set()
    seen.add(name)
    out = set(protos[name]['req'])
    for p in protos[name]['parents']:
        out |= required(protos, p, seen)
    return out


def check(fixture, obj, source, allow_path=None):
    protos, apple = load(fixture)
    meta = subprocess.check_output(['llvm-objdump', '--macho', '--objc-meta-data', obj], text=True)
    impl = {}
    for cls, sel in re.findall(r'imp -\[(\w+) ([^\]]+)\]', meta):
        impl.setdefault(cls, set()).add(sel)
    src = open(source).read()
    supers = dict(re.findall(r'@interface (\w+) : (\w+)', src))
    adopts = {}
    for m in re.finditer(r'@implementation (\w+)(.*?)@end', src, re.S):
        for p in re.findall(r'adopt\((?:self|\[\w+ class\]), "(\w+)"\)', m.group(2)):
            adopts.setdefault(m.group(1), set()).add(p)
    for cls, p in re.findall(r'adopt\(\[(\w+) class\], "(\w+)"\)', src):
        adopts.setdefault(cls, set()).add(p)
    allow = set()
    if allow_path:
        allow = {tuple(l.split()[:2]) for l in open(allow_path) if l.strip() and not l.startswith('#')}
    bad, tolerated = [], 0
    for cls in sorted(adopts):
        have, c = set(), cls
        while c and c != 'NSObject':
            have |= impl.get(c, set()) | apple.get(c, {}).get('inst', set())
            c = supers.get(c) or apple.get(c, {}).get('super')
        need = set()
        for p in adopts[cls]:
            if p not in protos:
                print(f'note: {cls} adopts {p}, which has no 23G90 definition in the fixture')
            need |= required(protos, p)
        missing = sorted(need - have)
        for sel in missing:
            if (cls, sel) in allow:
                tolerated += 1
            else:
                bad.append(f'{cls} {sel}')
        print(f'{cls}: {len(need)} required, {len(missing)} missing ({" ".join(sorted(adopts[cls]))})')
    stale = sorted(f'{c} {s}' for c, s in allow if s in impl.get(c, set()))
    for line in bad: print('MISSING', line)
    for line in stale: print('STALE-ALLOW', line)
    print(f'protocol coverage: {len(bad)} unexpected gaps, {tolerated} allowlisted, {len(stale)} stale')
    return 1 if bad or stale else 0


if __name__ == '__main__':
    if sys.argv[1:2] == ['generate']:
        generate(sys.argv[2:])
    elif sys.argv[1:2] == ['check']:
        sys.exit(check(*sys.argv[2:]))
    else:
        sys.exit(__doc__)
