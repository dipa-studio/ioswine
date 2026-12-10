#!/usr/bin/env python3
"""Stub / zero-return auditor for ioswine's libsystem_kernel.

For every libsystem_kernel export that ioswine answers with a generated stub
(build/lsk/gen/stubs.S -> -1/ENOSYS), a hand-written gap stub, or a constant
return, find who calls it and how the caller uses the result:

  * DSC: every BL / B in the 23G90 shared cache whose target is the export
    itself or one of its stubs (ipsw dyld stubs), with the next instructions
    decoded to classify the result use: checked (cbz/tbz/cmp/tst on x0 or a
    register x0 was copied to), stored, passed (argument to the next call or
    returned to our caller), ignored (overwritten before any read), unknown.
  * Apps: the same for the staged App Store binaries (vendor-local/apps):
    chained-fixup GOT slots -> __stubs -> BL sites in __text (numpy).
  * Runtime: [gap] lines in real launcher logs (build/092-live/all), per app.

Output: build/stub-audit/report.json and report.md (ranked by danger).

  tools/stub_audit.py [--lsk DYLIB] [--logs DIR] [--no-apps] [--refresh]

Caches the expensive steps in build/stub-audit/ (ipsw stubs dump, DSC sites,
per-app disassembly summaries). Never uses `ipsw dyld a2s --cache`.
"""
import argparse
import bisect
import collections
import glob
import json
import os
import re
import struct
import subprocess
import sys

sys.dont_write_bytecode = True
ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
# build products and logs live in the main tree when run from a worktree
sys.path.insert(0, os.path.join(ROOT, "tools"))
from symbolicate import MAIN_ROOT
MAIN = os.environ.get("IOSWINE_MAIN") or (ROOT if os.path.isdir(os.path.join(ROOT, "build/092-live")) else MAIN_ROOT)
import importcheck as ic  # noqa: E402

CACHE_DIR = os.path.join(ROOT, "vendor-local/23G90__iPhone17,3")
DSC = os.path.join(CACHE_DIR, "dyld_shared_cache_arm64e")
OUT = os.path.join(ROOT, "build/stub-audit")
OBJDUMP = os.environ.get("OBJDUMP", "llvm-objdump")

# Multiplexed entry points: implemented, but each has per-selector gaps
# that the runtime [gap] lines name. Scanned so the report can show how
# often callers check them.
MULTIPLEX = ["_sysctl", "_sysctlbyname", "_ioctl", "_fcntl", "_task_info", "_host_info",
             "_task_get_special_port", "_fsctl", "_ffsctl", "_proc_pidinfo", "_csops",
             "_csops_audittoken", "_thread_info", "_host_statistics64", "_mach_msg",
             "_bootstrap_look_up"]


# --------------------------------------------------------------- lsk side

def load_exports():
    rows = {}
    with open(os.path.join(ROOT, "gen/data/libsystem_kernel.exports.tsv")) as f:
        next(f)
        for line in f:
            p = line.rstrip("\n").split("\t")
            if len(p) >= 3 and p[1] == "code":
                rows[p[0]] = int(p[2], 16)
    return rows


def generated_stubs(path):
    names = set()
    with open(path) as f:
        for line in f:
            m = re.match(r'^\.globl ("?)(\S+?)\1$', line.strip())
            if m:
                names.add(m.group(2))
    return names


FUNC_RE = re.compile(r'^(\S+):$')
INSN_RE = re.compile(r'^\s*([0-9a-f]+):\s+(\S+)\s*(.*)$')


def classify_lsk(dylib, gen):
    """name -> (class, detail). class: gen-stub, gap-stub, const, impl."""
    out = subprocess.run([OBJDUMP, "--macho", "-d", "--no-show-raw-insn", dylib],
                         capture_output=True, text=True, check=True).stdout
    funcs = {}
    cur, body = None, []
    for line in out.splitlines():
        m = FUNC_RE.match(line)
        if m and not line.startswith(" "):
            if cur:
                funcs[cur] = body
            cur, body = m.group(1), []
            continue
        m = INSN_RE.match(line)
        if m and cur:
            body.append((m.group(2), m.group(3)))
    if cur:
        funcs[cur] = body
    res = {}
    for name, body in funcs.items():
        res[name] = _classify_body(name, body, gen, funcs)
    return res


def _classify_body(name, body, gen, funcs, depth=0):
    if name in gen:
        return ("gen-stub", "-1/ENOSYS")
    ops = [o for o, _ in body]
    text = " ".join(a for _, a in body)
    if 'literal pool for: "stub"' in text and len(body) < 60:
        return ("gap-stub", "hand stub (gap kind=stub)")
    if len(body) <= 10 and not any(o in ("bl", "blr", "blraa", "blraaz", "svc", "ldr", "ldp", "ldrb", "ldrh",
                                         "ldar", "ldxr", "ldaxr", "str", "stp", "cas", "swp") for o in ops):
        # leaf without memory traffic: look for an immediate in x0/w0
        val = None
        for o, a in body:
            m = re.match(r'^[wx]0, (#(-?0x[0-9a-f]+|-?\d+)|wzr|xzr)', a)
            if o in ("mov", "movn", "movz") and m:
                val = 0 if m.group(1) in ("wzr", "xzr") else int(m.group(2), 0)
            if o == "b" and depth < 3:
                t = a.split()[0]
                if t in funcs:
                    c = _classify_body(t, funcs[t], gen, funcs, depth + 1)
                    if c[0] != "impl":
                        return (c[0], "tail->" + t + " " + c[1])
                return ("impl", "")
        if val is not None and ops and ops[-1] in ("ret", "retab"):
            return ("const", "returns %d" % val)
    return ("impl", "")


# --------------------------------------------------------------- A64 result-use classifier

def _sx(v, bits):
    return v - (1 << bits) if v & (1 << (bits - 1)) else v


def regs_rw(w):
    """(reads, writes, kind) for one A64 instruction word; best effort.
    kind: 'cbr' (compare-and-branch / test-and-branch), 'cmp' (flag setter
    with no GPR result), 'call', 'ret', 'b', 'br', 'store', 'other'."""
    rd, rn, rm, ra = w & 31, (w >> 5) & 31, (w >> 16) & 31, (w >> 10) & 31
    if (w & 0x7e000000) == 0x34000000:  # CBZ/CBNZ
        return {rd}, set(), "cbr"
    if (w & 0x7e000000) == 0x36000000:  # TBZ/TBNZ
        return {rd}, set(), "cbr"
    if (w & 0xfc000000) == 0x94000000:
        return set(range(8)), set(range(19)) | {30}, "call"
    if (w & 0xfc000000) == 0x14000000:
        return set(), set(), "b"
    if (w & 0xff000010) == 0x54000000:
        return set(), set(), "bcond"
    if (w & 0xfe000000) == 0xd6000000:  # branch (register), incl. pointer-auth forms
        opc = (w >> 21) & 0xf
        if opc == 2:
            return {0, 1}, set(), "ret"
        if opc in (1, 9):
            return set(range(8)) | {rn}, set(range(19)) | {30}, "call"
        if opc in (0, 8):
            return set(range(8)) | {rn}, set(), "br"
        return set(), set(), "other"
    if (w & 0xfffff01f) == 0xd503201f:
        return set(), set(), "other"  # hint (pacibsp, nop, bti...)
    op0 = (w >> 25) & 0xf
    if op0 in (8, 9):  # data processing immediate
        sub = (w >> 23) & 7
        if sub in (0, 1):  # ADR/ADRP
            return set(), {rd}, "other"
        if sub == 5:  # move wide
            opc = (w >> 29) & 3
            return ({rd} if opc == 3 else set()), {rd}, "other"
        s = (w >> 29) & 1
        if sub in (2, 3):  # add/sub imm
            if s and rd == 31:
                return {rn}, set(), "cmp"
            return {rn}, {rd}, "other"
        if sub == 4:  # logical imm
            if ((w >> 29) & 3) == 3 and rd == 31:
                return {rn}, set(), "cmp"
            return {rn}, {rd}, "other"
        return {rn}, {rd}, "other"  # bitfield / extract
    if op0 in (5, 13):  # data processing register
        if (w & 0x1f000000) == 0x0a000000:  # logical shifted reg
            opc = (w >> 29) & 3
            if opc == 1 and rn == 31 and ((w >> 10) & 0x3f) == 0 and not (w >> 21) & 1:
                return {rm}, {rd}, "mov"
            if opc == 3 and rd == 31:
                return {rn, rm}, set(), "cmp"
            return {rn, rm}, {rd}, "other"
        if (w & 0x1f000000) == 0x0b000000:  # add/sub shifted/extended
            if (w >> 29) & 1 and rd == 31:
                return {rn, rm}, set(), "cmp"
            return {rn, rm}, {rd}, "other"
        if (w & 0x1fe00000) == 0x1a400000:  # CCMP/CCMN
            return {rn} | (set() if (w >> 11) & 1 else {rm}), set(), "cmp"
        if (w & 0x1f000000) == 0x1b000000:  # 3-source
            return {rn, rm, ra}, {rd}, "other"
        return {rn, rm}, {rd}, "other"
    if op0 in (4, 6, 12, 14):  # loads and stores
        is_pair = (w & 0x3a000000) == 0x28000000
        load = (w >> 22) & 1
        simd = (w >> 26) & 1
        rt2 = (w >> 10) & 31
        base = {rn}
        if (w & 0x3b200c00) == 0x38200800:  # register offset
            base.add(rm)
        if (w & 0x3f000000) == 0x08000000:  # exclusives/atomics: approximate
            return base | {rd, rm}, {rd}, "other"
        if simd:
            return base, set(), ("other" if load else "store")
        if load:
            return base, ({rd, rt2} if is_pair else {rd}), "other"
        return base | ({rd, rt2} if is_pair else {rd}), set(), "store"
    return set(), set(), "other"


def _movw(w):
    """(rd, kind, value, shift) for MOVZ/MOVN/MOVK, else None."""
    if (w & 0x1f800000) != 0x12800000:
        return None
    opc = (w >> 29) & 3
    hw = (w >> 21) & 3
    imm = (w >> 5) & 0xffff
    kind = {0: "movn", 2: "movz", 3: "movk"}.get(opc)
    if not kind:
        return None
    return w & 31, kind, imm, hw * 16, (w >> 31) & 1


# Multiplexers whose selector (an immediate in x<reg>) or name (a C string
# in x<reg>) is recovered from the instructions before each call.
SELECTOR_ARG = {"_task_info": 1, "_host_info": 1, "_host_statistics64": 1, "_thread_info": 1,
                "_fcntl": 1, "_ioctl": 1, "_fsctl": 1, "_ffsctl": 1, "_proc_pidinfo": 1,
                "_task_get_special_port": 1, "_csops": 1, "_csops_audittoken": 1,
                "_memorystatus_control": 0, "_sysctlbyname": 0,
                "_xpc_connection_create_mach_service": 0, "_IOServiceMatching": 0,
                "_IOServiceNameMatching": 0, "_bootstrap_look_up": 1}

# Non-lsk exports scanned for their string argument (name censuses).
EXTRA = {"_sysctlbyname": "libsystem_c.dylib", "_xpc_connection_create_mach_service": "libxpc.dylib",
         "_IOServiceMatching": "IOKit", "_IOServiceNameMatching": "IOKit", "_bootstrap_look_up": "libxpc.dylib"}


def extra_targets(refresh):
    """(addr -> name, got slot -> name) for EXTRA via ipsw symaddr / patches."""
    addrs, slots = {}, {}
    for sym, img in EXTRA.items():
        path = os.path.join(OUT, "ipsw-extra-%s.txt" % sym.strip("_"))
        if refresh or not os.path.exists(path):
            with open(path, "w") as f:
                subprocess.run(["ipsw", "dyld", "symaddr", DSC, sym, "--image", img], stdout=f,
                               stderr=subprocess.STDOUT)
                subprocess.run(["ipsw", "dyld", "patches", DSC, "-i", img, "-s", sym], stdout=f,
                               stderr=subprocess.STDOUT)
        for line in open(path):
            m = re.match(r'^\s*(0x[0-9a-f]+):?\s.*?\s' + re.escape(sym) + r'(\s|$)', line)
            if m and "GOT" not in line:
                addrs[int(m.group(1), 16)] = sym
            m = re.match(r'^\s*(0x[0-9a-f]+): GOT', line)
            if m:
                slots[int(m.group(1), 16)] = sym
    return addrs, slots


def outparam_read(cache, site, window=12):
    """Does the caller pass a stack buffer (add xK, sp|x29, #off; K < 8) and
    load from it within the next instructions? -> 'sp+off' or None. Flags the
    bmalloc pattern: f(&buf) returns 0 without writing buf, caller reads it."""
    try:
        before = struct.unpack("<%dI" % window, cache.read(site - 4 * window, 4 * window))
        after = struct.unpack("<16I", cache.read(site + 4, 64))
    except Exception:
        return None
    bufs = {}
    for w in reversed(before):
        if (w & 0xfc000000) == 0x94000000 or (w & 0xfe000000) == 0xd6000000:
            break
        rd, rn = w & 31, (w >> 5) & 31
        if rd < 8 and rd not in bufs and rn in (29, 31) and (w & 0x7f800000) in (0x11000000, 0x51000000):
            imm = (w >> 10) & 0xfff
            if (w >> 22) & 1:
                imm <<= 12
            bufs[rd] = (rn, -imm if (w & 0x7f800000) == 0x51000000 else imm)
        elif rd < 8 and rd not in bufs:
            bufs[rd] = None  # arg register written by something else first
    spans = [b for b in bufs.values() if b]
    if not spans:
        return None
    for w in after:
        if (w & 0xfc000000) == 0x94000000 or (w & 0xfe000000) == 0xd6000000:
            break
        rn = (w >> 5) & 31
        if (w & 31) in (29, 30) or ((w >> 10) & 31) == 30:
            break  # epilogue (ldp fp, lr): the rest restores callee-saved registers
        off = None
        if (w & 0x3b400000) == 0x39400000:  # LDR/LDRB/LDRH unsigned offset
            off = ((w >> 10) & 0xfff) << ((w >> 30) & 3)
        elif (w & 0x3b600c00) == 0x38400000:  # LDUR
            off = _sx((w >> 12) & 0x1ff, 9)
        elif (w & 0x7fc00000) in (0x29400000, 0x69400000) or (w & 0xffc00000) == 0xa9400000:  # LDP
            off = _sx((w >> 15) & 0x7f, 7) * (8 if w >> 31 else 4)
        if off is None:
            continue
        for base, start in spans:
            if rn == base and start <= off < start + 64:
                return "%s%+d" % ("sp" if base == 31 else "fp", start)
    return None


def recover_arg(cache, site, reg, window=16):
    """Best-effort value of x<reg> at a call site: ('imm', v), ('str', s) or None."""
    try:
        raw = cache.read(site - 4 * window, 4 * window)
    except Exception:
        return None
    words = struct.unpack("<%dI" % window, raw)
    pieces = {}
    adrp_need = None  # (reg, add_imm) once an ADD xR, xR, #imm feeds reg
    for i in range(window - 1, -1, -1):
        w = words[i]
        pc = site - 4 * (window - i)
        if adrp_need is not None:
            if (w & 0x9f000000) == 0x90000000 and (w & 31) == adrp_need[0]:  # ADRP
                immlo, immhi = (w >> 29) & 3, (w >> 5) & 0x7ffff
                page = (pc & ~0xfff) + (_sx((immhi << 2) | immlo, 21) << 12)
                addr = page + adrp_need[1]
                try:
                    s = bytes(cache.read(addr, 128)).split(b"\0")[0]
                    if s and all(32 <= c < 127 for c in s):
                        return ("str", s.decode())
                except Exception:
                    pass
                return None
            continue
        if (w & 0xfc000000) in (0x94000000, 0x14000000) or (w & 0xfe000000) == 0xd6000000:
            break  # crossed another call / branch
        m = _movw(w)
        if m and m[0] == reg:
            rd, kind, imm, sh, _sf = m
            if kind == "movk":
                pieces.setdefault(sh, imm)
                continue
            v = imm << sh
            for s2, p in pieces.items():
                v = (v & ~(0xffff << s2)) | (p << s2)
            if kind == "movn":
                v = ~v & (0xffffffffffffffff if _sf else 0xffffffff)
            return ("imm", v)
        if (w & 0x7f800000) == 0x11000000 and (w & 31) == reg and ((w >> 5) & 31) == reg:  # ADD xR, xR, #imm
            imm = (w >> 10) & 0xfff
            if (w >> 22) & 1:
                imm <<= 12
            adrp_need = (reg, imm)
            continue
        if (w & 0x7f2003e0) == 0x2a0003e0 and (w & 31) == reg:  # MOV xR, xN
            reg = (w >> 16) & 31
            continue
        if (w & 0x7f800000) == 0x32000000 and (w & 31) == reg and ((w >> 5) & 31) == 31:
            return None  # ORR imm (bitmask) - not decoded
        _r, wr, _k = regs_rw(w)
        if reg in wr:
            return None
    return None


def classify_use(words):
    """Follow x0 (and registers it is copied to) through straight-line code."""
    live = {0}
    for i, w in enumerate(words):
        reads, writes, kind = regs_rw(w)
        hit = live & reads
        if kind == "cbr" and hit:
            return "checked"
        if kind == "cmp" and hit:
            return "checked"
        if kind == "ret":
            return "passed" if 0 in live else "ignored"
        if kind in ("call", "br"):
            return "passed" if hit else ("ignored" if not live - set(range(19)) else "unknown")
        if kind == "store" and hit:
            return "stored"
        if kind == "mov" and hit:
            live |= writes
            continue
        if kind in ("b", "bcond"):
            return "unknown" if live else "ignored"
        if hit:
            # consumed by arithmetic: track the result too (e.g. lsr w8, w0, #31; cbz w8)
            live |= writes
            continue
        live -= writes
        if not live:
            return "ignored"
    return "unknown"


# --------------------------------------------------------------- DSC scan

def dsc_stub_targets(names, refresh):
    path = os.path.join(OUT, "ipsw-stubs.txt")
    if refresh or not os.path.exists(path):
        with open(path, "w") as f:
            subprocess.run(["ipsw", "dyld", "stubs", DSC], stdout=f, stderr=subprocess.DEVNULL, check=True)
    tgt = {}
    with open(path) as f:
        for line in f:
            a, _, n = line.strip().partition(": ")
            if n in names:
                tgt[int(a, 16)] = n
    return tgt


def exec_mappings(cache):
    out = []
    for p, m in cache.mm.items():
        moff, mcnt = struct.unpack_from("<II", m, 0x138)
        for i in range(mcnt):
            addr, size, fo, _so, _ss, _fl, _mp, ip = struct.unpack_from("<QQQQQQII", m, moff + i * 56)
            if ip & 4:
                out.append((addr, size, p, fo))
    return out


def got_slots(refresh):
    """GOT slot address -> lsk symbol, from `ipsw dyld patches -i libsystem_kernel.dylib`."""
    path = os.path.join(OUT, "ipsw-patches-lsk.txt")
    if refresh or not os.path.exists(path):
        with open(path, "w") as f:
            subprocess.run(["ipsw", "dyld", "patches", DSC, "-i", "libsystem_kernel.dylib"], stdout=f,
                           stderr=subprocess.DEVNULL, check=True)
    slots, cur = {}, None
    for line in open(path):
        m = re.match(r'^(0x[0-9a-f]+): (\S+)$', line.strip())
        if m:
            cur = m.group(2)
            continue
        m = re.match(r'^(0x[0-9a-f]+): GOT', line.strip())
        if m and cur:
            slots[int(m.group(1), 16)] = cur
    return slots


def scan_image_stubs(cache, slots, names):
    """Per-image __auth_stubs / __stubs that load a libsystem_kernel GOT slot.
    auth:  adrp x17, P; add x17, x17, #o; ldr x16, [x17]; braa x16, x17
    plain: adrp x16, P; ldr x16, [x16, #o]; br x16"""
    import numpy as np
    out = {}
    chunk = 32 << 20
    for addr, size, p, fo in exec_mappings(cache):
        mm = cache.mm[p]
        for off in range(0, size, chunk):
            n = min(chunk + 16, size - off) & ~3
            w = np.frombuffer(mm, dtype=np.uint32, count=n // 4, offset=fo + off)
            base = addr + off
            for kind in ("auth", "plain"):
                if kind == "auth":
                    i = np.nonzero(w[3:] == 0xd71f0a11)[0]
                    i = i[(w[i] & 0x9f00001f) == 0x90000011]
                    i = i[(w[i + 1] & 0xffc003ff) == 0x91000231]
                    i = i[w[i + 2] == 0xf9400230]
                    lo = ((w[i + 1] >> 10) & 0xfff).astype(np.int64)
                else:
                    i = np.nonzero(w[2:] == 0xd61f0200)[0]
                    i = i[(w[i] & 0x9f00001f) == 0x90000010]
                    i = i[(w[i + 1] & 0xffc003ff) == 0xf9400210]
                    lo = (((w[i + 1] >> 10) & 0xfff) * 8).astype(np.int64)
                if not len(i):
                    continue
                ad = w[i].astype(np.int64)
                imm = (((ad >> 5) & 0x7ffff) << 2) | ((ad >> 29) & 3)
                imm = np.where(imm & (1 << 20), imm - (1 << 21), imm)
                pc = base + i.astype(np.int64) * 4
                got = (pc & ~0xfff) + (imm << 12) + lo
                for k in range(len(i)):
                    s = slots.get(int(got[k]))
                    if s in names and int(i[k]) * 4 < chunk:
                        out[int(pc[k])] = s
            del w
    return out


def scan_dsc(cache, targets):
    import numpy as np
    keys = np.array(sorted(targets), dtype=np.int64)
    sites = []
    chunk = 32 << 20
    for addr, size, p, fo in exec_mappings(cache):
        mm = cache.mm[p]
        for off in range(0, size, chunk):
            n = min(chunk, size - off) & ~3
            w = np.frombuffer(mm, dtype=np.uint32, count=n // 4, offset=fo + off)
            top = w >> 26
            idx = np.nonzero((top == 0x25) | (top == 0x05))[0]
            if not len(idx):
                continue
            imm = (w[idx] & 0x3ffffff).astype(np.int64)
            imm = np.where(imm & 0x2000000, imm - 0x4000000, imm)
            pc = addr + off + idx.astype(np.int64) * 4
            t = pc + imm * 4
            pos = np.searchsorted(keys, t)
            pos[pos >= len(keys)] = 0
            hit = keys[pos] == t
            for i in np.nonzero(hit)[0]:
                site = int(pc[i])
                is_bl = int(top[idx[i]]) == 0x25
                sites.append((site, targets[int(t[i])], is_bl))
            del w
    return sites


def image_ranges(cache):
    rng = []
    for path, hdr in cache.images.items():
        try:
            img = cache.image(path)
        except Exception:
            continue
        for nm, vm, vs, _fo, _fs in img.segments:
            if nm == "__TEXT":
                rng.append((vm, vm + vs, path))
    rng.sort()
    return rng


def image_of(rng, starts, a):
    i = bisect.bisect_right(starts, a) - 1
    if i >= 0 and rng[i][0] <= a < rng[i][1]:
        return rng[i][2]
    return "?"


# --------------------------------------------------------------- apps

class AppImage:
    """arm64 slice of an app Mach-O: vm reads, sections, GOT slot -> import name."""

    def __init__(self, path):
        self.img = ic.load_macho_file(path)
        self.base = self.img._base
        self.text_vm = next(vm for nm, vm, vs, fo, fs in self.img.segments if nm == "__TEXT")
        self.sections = self._sections()

    def _sections(self):
        d = self.img._data
        ncmds, sizeofcmds = struct.unpack_from("<II", d(self.base, 32), 16)
        cmds = d(self.base + 32, sizeofcmds)
        out, off = {}, 0
        for _ in range(ncmds):
            cmd, size = struct.unpack_from("<II", cmds, off)
            if cmd == ic.LC_SEGMENT_64:
                nsect = struct.unpack_from("<I", cmds, off + 64)[0]
                for k in range(nsect):
                    so = off + 72 + 80 * k
                    sn = cmds[so:so + 16].split(b"\0")[0].decode()
                    sg = cmds[so + 16:so + 32].split(b"\0")[0].decode()
                    addr, size2, foff = struct.unpack_from("<QQI", cmds, so + 32)
                    out[(sg, sn)] = (addr, size2, foff)
            off += size
        return out

    def read(self, va, size):
        for nm, vm, vs, fo, fs in self.img.segments:
            if vm <= va < vm + fs:
                return self.img._data(self.base + fo + (va - vm), size)
        raise ValueError("unmapped %#x" % va)

    def got_names(self):
        if not self.img.fixups:
            return self._bind_opcode_names()
        imports = ic.parse_chained_imports(self.img)
        cf = self.img.linkedit_read(*self.img.fixups)
        starts_off = struct.unpack_from("<I", cf, 4)[0]
        seg_count = struct.unpack_from("<I", cf, starts_off)[0]
        out = {}
        for s in range(seg_count):
            so = struct.unpack_from("<I", cf, starts_off + 4 + 4 * s)[0]
            if not so:
                continue
            o = starts_off + so
            _sz, page_size, fmt, seg_off, _mvp, page_count = struct.unpack_from("<IHHQIH", cf, o)
            stride = 4 if fmt in (2, 6) else 8
            for p in range(page_count):
                start = struct.unpack_from("<H", cf, o + 22 + 2 * p)[0]
                if start == 0xffff:
                    continue
                va = self.text_vm + seg_off + p * page_size + start
                for _ in range(4096):
                    v = struct.unpack("<Q", self.read(va, 8))[0]
                    if fmt in (2, 6):
                        bind, nxt, ordn = v >> 63, (v >> 51) & 0xfff, v & 0xffffff
                    elif fmt in (1, 9, 12):
                        bind, nxt = (v >> 62) & 1, (v >> 51) & 0x7ff
                        ordn = v & (0xffffff if fmt == 12 else 0xffff)
                    else:
                        break
                    if bind and ordn < len(imports):
                        out[va] = imports[ordn]["name"]
                    if not nxt:
                        break
                    va += nxt * stride
        return out

    def _bind_opcode_names(self):
        """Classic LC_DYLD_INFO bind + lazy bind streams: slot address -> name."""
        if not self.img.dyld_info:
            return {}
        di = self.img.dyld_info
        segs = self.img.segments
        out = {}
        for off, size in ((di[2], di[3]), (di[6], di[7])):
            if not size:
                continue
            b = bytes(self.img.linkedit_read(off, size))
            p, name, seg, addr = 0, None, 0, 0

            def uleb():
                nonlocal p
                v = sh = 0
                while True:
                    c = b[p]; p += 1
                    v |= (c & 0x7f) << sh; sh += 7
                    if not c & 0x80:
                        return v
            while p < len(b):
                c = b[p]; p += 1
                op, imm = c & 0xf0, c & 0x0f
                if op == 0x00:
                    continue
                if op == 0x20:
                    uleb()
                elif op == 0x40:
                    e = b.index(0, p); name = b[p:e].decode("utf-8", "replace"); p = e + 1
                elif op == 0x60:
                    while b[p] & 0x80:
                        p += 1
                    p += 1
                elif op == 0x70:
                    seg = imm; addr = segs[seg][1] + uleb() if seg < len(segs) else 0
                elif op == 0x80:
                    addr += uleb()
                elif op in (0x90, 0xa0, 0xb0):
                    out[addr] = name
                    addr += 8
                    if op == 0xa0:
                        addr += uleb()
                    elif op == 0xb0:
                        addr += imm * 8
                elif op == 0xc0:
                    cnt, skip = uleb(), uleb()
                    for _ in range(cnt):
                        out[addr] = name
                        addr += 8 + skip
                elif op == 0xd0:
                    break
                addr &= (1 << 64) - 1
        return out

    def stubs(self, names):
        got = self.got_names()
        res = {}
        for key in (("__TEXT", "__stubs"), ("__TEXT", "__auth_stubs")):
            if key not in self.sections:
                continue
            addr, size, _fo = self.sections[key]
            raw = self.read(addr, size)
            step = 16 if key[1] == "__auth_stubs" or (len(raw) >= 16 and struct.unpack_from("<I", raw, 12)[0] & 0xfffffc1f == 0xd71f081f) else 12
            for i in range(0, size - 8, step):
                w0, w1 = struct.unpack_from("<II", raw, i)
                if (w0 & 0x9f000000) != 0x90000000:
                    continue
                immlo, immhi = (w0 >> 29) & 3, (w0 >> 5) & 0x7ffff
                page = ((addr + i) & ~0xfff) + (_sx((immhi << 2) | immlo, 21) << 12)
                if (w1 & 0xffc00000) == 0xf9400000:  # ldr x16, [x16, #imm]
                    slot = page + ((w1 >> 10) & 0xfff) * 8
                elif (w1 & 0x7f800000) == 0x11000000:  # add x17, x17, #imm
                    slot = page + ((w1 >> 10) & 0xfff)
                else:
                    continue
                n = got.get(slot)
                if n in names:
                    res[addr + i] = n
        return res


def scan_app_binary(path, names):
    """{name: {"uses": Counter, "sel": Counter}} for calls into libsystem stubs."""
    import numpy as np
    res = collections.defaultdict(lambda: {"uses": collections.Counter(), "sel": collections.Counter()})
    try:
        app = AppImage(path)
    except Exception as e:
        print("  skip %s: %s" % (path, e), file=sys.stderr)
        return res
    targets = app.stubs(names)
    if not targets or ("__TEXT", "__text") not in app.sections:
        return res
    keys = np.array(sorted(targets), dtype=np.int64)
    addr, size, _fo = app.sections[("__TEXT", "__text")]
    w = np.frombuffer(bytes(app.read(addr, size & ~3)), dtype=np.uint32)
    top = w >> 26
    idx = np.nonzero((top == 0x25) | (top == 0x05))[0]
    imm = (w[idx] & 0x3ffffff).astype(np.int64)
    imm = np.where(imm & 0x2000000, imm - 0x4000000, imm)
    pc = addr + idx.astype(np.int64) * 4
    t = pc + imm * 4
    pos = np.searchsorted(keys, t)
    pos[pos >= len(keys)] = 0
    for i in np.nonzero(keys[pos] == t)[0]:
        site, n = int(pc[i]), targets[int(t[i])]
        k = int(idx[i])
        use = classify_use([int(x) for x in w[k + 1:k + 13]]) if top[k] == 0x25 else "passed"
        res[n]["uses"][use] += 1
        if n in SELECTOR_ARG:
            arg = recover_arg(app, site, SELECTOR_ARG[n])
            res[n]["sel"]["?" if arg is None else (arg[1] if arg[0] == "str" else "%#x" % arg[1])] += 1
    return res
def app_binaries():
    out = []
    for app in sorted(glob.glob(os.path.join(ROOT, "vendor-local/apps/*/x/Payload/*.app"))):
        label = app.split("/apps/")[1].split("/")[0]
        exe = None
        info = os.path.join(app, "Info.plist")
        try:
            import plistlib
            with open(info, "rb") as f:
                exe = plistlib.load(f).get("CFBundleExecutable")
        except Exception:
            pass
        bins = []
        if exe and os.path.exists(os.path.join(app, exe)):
            bins.append(os.path.join(app, exe))
        for fw in glob.glob(os.path.join(app, "Frameworks/*.framework")):
            b = os.path.join(fw, os.path.basename(fw)[:-len(".framework")])
            if os.path.exists(b):
                bins.append(b)
        out.append((label, bins))
    return out


# --------------------------------------------------------------- runtime gaps

GAP_RE = re.compile(r'\[gap\] kind=(\S+) name=(\S+)(?: detail=(\S+))?(?: caller=(0x[0-9a-f]+))?(?: count=(\d+))?')


def runtime_gaps(logdir):
    per = collections.defaultdict(lambda: {"runs": set(), "hits": 0, "apps": collections.Counter(), "callers": collections.Counter()})
    for f in sorted(glob.glob(os.path.join(logdir, "*.log"))):
        try:
            txt = open(f, "rb").read().decode("utf-8", "replace")
        except OSError:
            continue
        m = re.search(r'launch start=\d+ app=(\S+)', txt[:4000])
        app = m.group(1) if m else os.path.basename(f)
        for g in GAP_RE.finditer(txt):
            key = (g.group(1), g.group(2), g.group(3) or "")
            e = per[key]
            e["runs"].add(f)
            e["apps"][app] += 1
            e["hits"] = max(e["hits"], int(g.group(5) or 1))
            if g.group(4):
                e["callers"][g.group(4)] += 1
    return per


# --------------------------------------------------------------- main

SYSCTL_LIT = re.compile(r'"((?:kern|hw|vm|machdep|security|net|sysctl|debug|user)\.[A-Za-z0-9_.]+)"')


def source_literals():
    lits = set()
    for f in glob.glob(os.path.join(ROOT, "libsystem_kernel/src/*.[ch]")):
        lits.update(re.findall(r'"([A-Za-z0-9_.-]{4,})"', open(f, errors="replace").read()))
    return lits


def source_sysctl_names():
    names = set()
    for f in glob.glob(os.path.join(ROOT, "libsystem_kernel/src/*.c")):
        names.update(SYSCTL_LIT.findall(open(f, errors="replace").read()))
    return names

SITES_VERSION = 3
WEIGHT = {"checked": 3, "stored": 2, "passed": 2, "unknown": 1, "ignored": 0}


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--lsk", default=os.path.join(MAIN, "build/swarm/base-payload/libsystem_kernel.dylib"))
    ap.add_argument("--stubs", default=os.path.join(MAIN, "build/lsk/gen/stubs.S"))
    ap.add_argument("--logs", default=os.path.join(MAIN, "build/092-live/all"))
    ap.add_argument("--no-apps", action="store_true")
    ap.add_argument("--refresh", action="store_true")
    a = ap.parse_args()
    os.makedirs(OUT, exist_ok=True)

    exports = load_exports()
    gen = generated_stubs(a.stubs)
    cls = classify_lsk(a.lsk, gen)
    interest = {}
    for n in exports:
        c = cls.get(n, ("missing", "not in lsk dylib"))
        if c[0] != "impl" or n in MULTIPLEX:
            interest[n] = c
    print("lsk: %d exports, %d of interest (%s)" % (len(exports), len(interest),
          collections.Counter(v[0] for v in interest.values())), file=sys.stderr)

    cache = ic.Cache(CACHE_DIR)
    sites_path = os.path.join(OUT, "dsc-sites.json")
    names = set(interest) | set(EXTRA)
    if a.refresh or not os.path.exists(sites_path) or json.load(open(sites_path)).get("v") != SITES_VERSION or set(json.load(open(sites_path))["names"]) != names:
        targets = dsc_stub_targets(names, a.refresh)
        for n in names:
            if n in exports:
                targets[exports[n]] = n
        x_addrs, x_slots = extra_targets(a.refresh)
        targets.update(x_addrs)
        slots = got_slots(a.refresh)
        slots.update(x_slots)
        print("dsc: scanning per-image stubs...", file=sys.stderr)
        targets.update(scan_image_stubs(cache, slots, names))
        print("dsc: %d call targets, scanning exec mappings..." % len(targets), file=sys.stderr)
        raw = scan_dsc(cache, targets)
        rng = image_ranges(cache)
        starts = [r[0] for r in rng]
        sites = []
        for site, n, is_bl in raw:
            img = image_of(rng, starts, site)
            if img.endswith("/libsystem_kernel.dylib") and n not in EXTRA:
                continue  # replaced wholesale by ioswine's lsk
            if is_bl:
                words = struct.unpack("<12I", cache.read(site + 4, 48))
                use = classify_use(words)
            else:
                use = "passed"  # tail call: result flows to our caller
            sites.append((site, n, img, use))
        json.dump({"v": SITES_VERSION, "names": sorted(names), "sites": sites}, open(sites_path, "w"))
    sites = json.load(open(sites_path))["sites"]

    dsc = collections.defaultdict(lambda: {"uses": collections.Counter(), "images": collections.Counter(), "examples": []})
    for site, n, img, use in sites:
        d = dsc[n]
        d["uses"][use] += 1
        d["images"][os.path.basename(img)] += 1
        if use == "checked" and len(d["examples"]) < 4:
            d["examples"].append("%#x %s" % (site, os.path.basename(img)))

    # success-shaped stubs: callers that read the buffer they passed in
    outp = collections.defaultdict(list)
    for site, n, img, use in sites:
        c = interest.get(n)
        if c and c[0] == "const" and c[1] == "returns 0":
            r = outparam_read(cache, site)
            if r:
                outp[n].append("%#x %s (%s)" % (site, os.path.basename(img), r))

    # selector census for the multiplexers
    census = collections.defaultdict(lambda: collections.defaultdict(lambda: {"sites": 0, "checked": 0, "images": collections.Counter()}))
    for site, n, img, use in sites:
        if n not in SELECTOR_ARG:
            continue
        arg = recover_arg(cache, site, SELECTOR_ARG[n])
        key = "?" if arg is None else (arg[1] if arg[0] == "str" else "%#x" % arg[1])
        e = census[n][key]
        e["sites"] += 1
        e["checked"] += use == "checked"
        e["images"][os.path.basename(img)] += 1
    known_sysctl = source_sysctl_names()
    known_lits = source_literals()

    apps = collections.defaultdict(lambda: {"uses": collections.Counter(), "apps": collections.Counter()})
    app_sel = collections.defaultdict(lambda: collections.defaultdict(collections.Counter))
    if not a.no_apps:
        for label, bins in app_binaries():
            cp = os.path.join(OUT, "app-%s.json" % label)
            if os.path.exists(cp) and not a.refresh and json.load(open(cp)).get("names") == sorted(names):
                res = json.load(open(cp))["res"]
            else:
                res = collections.defaultdict(lambda: {"uses": collections.Counter(), "sel": collections.Counter()})
                for b in bins:
                    print("app: %s %s" % (label, os.path.basename(b)), file=sys.stderr)
                    for n, c in scan_app_binary(b, names).items():
                        res[n]["uses"].update(c["uses"])
                        res[n]["sel"].update(c["sel"])
                json.dump({"names": sorted(names), "res": res}, open(cp, "w"))
            for n, c in res.items():
                apps[n]["uses"].update(c["uses"])
                apps[n]["apps"][label] += sum(c["uses"].values())
                for k, v in c["sel"].items():
                    app_sel[n][k][label] += v

    gaps = runtime_gaps(a.logs) if os.path.isdir(a.logs) else {}
    stub_gap = collections.Counter()
    for (kind, name, _d), e in gaps.items():
        if kind == "stub":
            stub_gap[name] += len(e["runs"])

    rows = []
    for n, (c, detail) in interest.items():
        du, au = dsc[n]["uses"], apps[n]["uses"]
        failing = c in ("gen-stub", "gap-stub") or (c == "const" and detail != "returns 0")
        score = sum(WEIGHT[k] * v for k, v in du.items()) + 3 * sum(WEIGHT[k] * v for k, v in au.items())
        score += 50 * stub_gap.get(n, 0)
        if c == "const" and detail == "returns 0":
            score = score // 2  # success-shaped: only dangerous with out-params
        rows.append({
            "name": n, "class": c, "detail": detail, "failing": failing, "score": score,
            "dsc_sites": sum(du.values()), "dsc_uses": dict(du), "dsc_images": len(dsc[n]["images"]),
            "dsc_top_images": dsc[n]["images"].most_common(6), "dsc_checked_examples": dsc[n]["examples"],
            "app_sites": sum(au.values()), "app_uses": dict(au), "apps": dict(apps[n]["apps"]),
            "runtime_runs": stub_gap.get(n, 0),
            "outparam_reads": outp.get(n, []),
        })
    rows.sort(key=lambda r: -r["score"])
    gap_rows = []
    for (kind, name, detail), e in gaps.items():
        gap_rows.append({"kind": kind, "name": name, "detail": detail, "runs": len(e["runs"]),
                         "max_count": e["hits"], "apps": dict(e["apps"].most_common(8)),
                         "callers": dict(e["callers"].most_common(4))})
    gap_rows.sort(key=lambda r: (-r["runs"], -r["max_count"]))
    gap_names = {(k, n, d) for (k, n, d) in gaps}
    census_out = {}
    for n, sels in census.items():
        census_out[n] = sorted(({"sel": k, "sites": v["sites"], "checked": v["checked"], "images": len(v["images"]),
                                 "top_images": v["images"].most_common(4)} for k, v in sels.items()),
                               key=lambda r: -r["sites"])
    json.dump({"symbols": rows, "runtime_gaps": gap_rows, "selectors": census_out},
              open(os.path.join(OUT, "report.json"), "w"), indent=1)

    with open(os.path.join(OUT, "report.md"), "w") as f:
        f.write("# stub audit\n\nlsk: %s\n\n" % os.path.relpath(a.lsk, ROOT))
        f.write("| score | symbol | ioswine answer | DSC sites (checked/stored/passed/ignored/unknown) | images | app sites (checked) | apps | runtime runs |\n")
        f.write("|---:|---|---|---|---:|---|---|---:|\n")
        for r in rows[:120]:
            du, au = r["dsc_uses"], r["app_uses"]
            f.write("| %d | `%s` | %s %s | %d (%d/%d/%d/%d/%d) | %d | %d (%d) | %s | %d |\n" % (
                r["score"], r["name"], r["class"], r["detail"], r["dsc_sites"], du.get("checked", 0),
                du.get("stored", 0), du.get("passed", 0), du.get("ignored", 0), du.get("unknown", 0),
                r["dsc_images"], r["app_sites"], au.get("checked", 0),
                ",".join(sorted(r["apps"]))[:60], r["runtime_runs"]))
        f.write("\n## success-shaped stubs whose callers read the buffer they passed\n\n"
                "The stub returns 0 without writing; the caller loads from the stack buffer it passed "
                "(likely uninitialized or stale data on the success path).\n\n| symbol | sites | examples |\n|---|---:|---|\n")
        for r in sorted(rows, key=lambda r: -len(r["outparam_reads"])):
            if r["outparam_reads"]:
                f.write("| `%s` | %d | %s |\n" % (r["name"], len(r["outparam_reads"]), "; ".join(r["outparam_reads"][:6])))
        f.write("\n## runtime [gap] lines (distinct runs)\n\n| runs | kind | name | detail | max count | apps |\n|---:|---|---|---|---:|---|\n")
        for g in gap_rows[:150]:
            f.write("| %d | %s | `%s` | %s | %d | %s |\n" % (g["runs"], g["kind"], g["name"], g["detail"],
                    g["max_count"], ", ".join("%s:%d" % kv for kv in g["apps"].items())[:90]))
        f.write("\n## selector census (static DSC call sites per selector)\n\n"
                "`src` = name literal present in libsystem_kernel/src; `gap` = seen in runtime [gap] lines.\n")
        for n in sorted(census_out):
            f.write("\n### %s\n\n| selector | sites | checked | images | flags | top images |\n|---|---:|---:|---:|---|---|\n" % n)
            for r in census_out[n][:60]:
                flags = []
                sel = r["sel"]
                if n in EXTRA:
                    if sel in known_sysctl or sel in known_lits:
                        flags.append("src")
                    if {("syscall", "sysctl." + sel, ""), ("mach-service", sel, ""),
                            ("iokit", sel, "no-match")} & gap_names:
                        flags.append("gap")
                elif sel.startswith("0x"):
                    v = int(sel, 16)
                    short = n.strip("_").replace("ffsctl", "fsctl")
                    for g in (("syscall", "mach.%s" % short, "flavor:%d" % v), ("syscall", "fcntl.%d" % v, ""),
                              ("syscall", "ioctl.%#x" % v, ""), ("syscall", "fsctl.%#x" % v, "")):
                        if g in gap_names and (g[1].startswith(short.split("_")[0]) or g[1] == "mach." + short):
                            flags.append("gap")
                f.write("| `%s` | %d | %d | %d | %s | %s |\n" % (sel, r["sites"], r["checked"], r["images"],
                        ",".join(flags), ", ".join("%s:%d" % tuple(t) for t in r["top_images"])))
        if app_sel:
            f.write("\n## app binaries: selector census (direct calls from app code)\n")
            for n in sorted(app_sel):
                f.write("\n### %s (apps)\n\n| selector | sites | apps |\n|---|---:|---|\n" % n)
                for sel, per in sorted(app_sel[n].items(), key=lambda kv: -sum(kv[1].values()))[:40]:
                    f.write("| `%s` | %d | %s |\n" % (sel, sum(per.values()), ", ".join("%s:%d" % kv for kv in per.most_common(8))))
    print("wrote %s/report.md" % os.path.relpath(OUT, ROOT), file=sys.stderr)


if __name__ == "__main__":
    main()
