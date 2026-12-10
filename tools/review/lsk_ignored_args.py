#!/usr/bin/env python3
"""lsk_ignored_args.py - list guest-visible libsystem_kernel entry points that
silently ignore some of their arguments.

A Darwin syscall/MIG emulation that drops an argument is the most common
shape of "silent wrong behaviour": the guest passed a mutex the kernel had to
drop (__psynch_cvwait), a stack it had to free (__bsdthread_terminate), a flag
that turns a timeout into an absolute deadline (__ulock_wait2 ULF_DEADLINE),
a relative/absolute selector (__semwait_signal) ... and nothing ever logs it.

Heuristic: for every function whose prototype carries __asm__("_name") (the
guest-visible symbol), find its definition body and report each parameter
that is either never referenced or referenced only as `(void)param;`.
Wrappers that forward all arguments are clean by construction.

Usage: tools/review/lsk_ignored_args.py [libsystem_kernel/src] [--all]
Output: one line per entry point: symbol  file:line  ignored=[...]
"""
import os
import re
import sys

ASM_PROTO = re.compile(r'^[^\n;{}]*?\b(\w+)\s*\(([^;{}]*?)\)\s*(?:LSK_ASM|__asm__)\s*\(\s*"([^"]+)"\s*\)\s*;', re.M)


def params_of(sig):
    out = []
    sig = sig.strip()
    if sig in ('', 'void'):
        return out
    depth = 0
    cur = ''
    for ch in sig:
        if ch == '(':
            depth += 1
        elif ch == ')':
            depth -= 1
        if ch == ',' and depth == 0:
            out.append(cur)
            cur = ''
        else:
            cur += ch
    out.append(cur)
    names = []
    for p in out:
        p = p.strip()
        if p == '...':
            continue
        m = re.search(r'\(\s*\*\s*(\w+)\s*\)', p)  # function pointer
        if m:
            names.append(m.group(1))
            continue
        m = re.search(r'(\w+)\s*(\[[^\]]*\])*\s*$', p)
        if m:
            names.append(m.group(1))
    return names


def body_after(text, start):
    i = text.find('{', start)
    if i < 0:
        return None, None
    depth = 0
    for j in range(i, len(text)):
        if text[j] == '{':
            depth += 1
        elif text[j] == '}':
            depth -= 1
            if depth == 0:
                return text[i:j + 1], i
    return None, None


def strip_comments(s):
    s = re.sub(r'/\*.*?\*/', lambda m: ' ' * len(m.group(0)), s, flags=re.S)
    return re.sub(r'//[^\n]*', '', s)


def main():
    src = 'libsystem_kernel/src'
    show_all = '--all' in sys.argv
    args = [a for a in sys.argv[1:] if not a.startswith('--')]
    if args:
        src = args[0]
    rows = []
    for fn in sorted(os.listdir(src)):
        if not fn.endswith('.c'):
            continue
        path = os.path.join(src, fn)
        raw = open(path, encoding='utf-8', errors='replace').read()
        text = strip_comments(raw)
        for m in ASM_PROTO.finditer(text):
            cname, sig, sym = m.group(1), m.group(2), m.group(3)
            # definition: same C name followed by a body
            dm = re.compile(r'\b' + re.escape(cname) + r'\s*\(([^;{}]*?)\)\s*\{', re.S).search(text, m.end())
            if not dm:
                continue
            body, _ = body_after(text, dm.start())
            if body is None:
                continue
            names = params_of(dm.group(1))
            ignored = []
            for n in names:
                uses = re.findall(r'\b' + re.escape(n) + r'\b', body)
                voids = re.findall(r'\(\s*void\s*\)\s*' + re.escape(n) + r'\s*;', body)
                if len(uses) == len(voids):
                    ignored.append(n)
            if ignored or show_all:
                line = raw.count('\n', 0, dm.start()) + 1
                rows.append((sym, f'{path}:{line}', ignored, len(names)))
    for sym, loc, ign, n in rows:
        tag = 'ALL-IGNORED' if n and len(ign) == n else ''
        print(f'{sym:40s} {loc:55s} ignored={ign} {tag}')
    print(f'# {len(rows)} entry points with ignored arguments', file=sys.stderr)


if __name__ == '__main__':
    main()
