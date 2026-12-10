#!/usr/bin/env python3
"""
tools/audit_runtime_bindings.py - Host binding & loader-semantics auditor for ioswine.

Simulates loader/dyld.c, loader/macho.c, loader/dsc.c, and loader/plugin.c against
the pinned 23G90 dyld_shared_cache_arm64e, build/lsk/gen/stubs.S, and real iOS .ipa
app bundles in vendor-local/apps/.

Reports:
  - Dylib dependency resolution gaps (dsc_image vs dylibsTrie, @rpath, plugin.c rejections)
  - Framework address-space growth vs PLUGIN_START (0x420000000)
  - Imports resolved to lsk unimplemented stubs (build/lsk/gen/stubs.S)
  - Chained fixups resolving to valid absolute-0 exports (macho.c:372 bug)
  - Classic LC_DYLD_INFO weak_bind symbols missing from export tries (macho.c:568 NULL overwrite bug)
  - Unresolved strong / weak / lazy binds and re-exports
  - Inlined TPIDRRO_EL0 reads in __TEXT (unpatched by plugin dlopen)
  - TLV section layout anomalies
"""

import argparse
import bisect
import mmap
import os
import re
import struct
import sys
import zipfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
DEFAULT_DSC = os.path.join(ROOT, 'vendor-local/23G90__iPhone17,3/dyld_shared_cache_arm64e')

MH_MAGIC_64 = 0xfeedfacf
FAT_MAGIC = 0xcafebabe
FAT_MAGIC_64 = 0xcafebabf

LC_REQ_DYLD = 0x80000000
LC_SEGMENT_64 = 0x19
LC_ID_DYLIB = 0xd
LC_LOAD_DYLIB = 0xc
LC_LOAD_WEAK_DYLIB = 0x18 | LC_REQ_DYLD
LC_REEXPORT_DYLIB = 0x1f | LC_REQ_DYLD
LC_LAZY_LOAD_DYLIB = 0x20
LC_LOAD_UPWARD_DYLIB = 0x23 | LC_REQ_DYLD
LC_DYLD_INFO = 0x22
LC_DYLD_INFO_ONLY = 0x22 | LC_REQ_DYLD
LC_RPATH = 0x1c | LC_REQ_DYLD
LC_ENCRYPTION_INFO_64 = 0x2c
LC_DYLD_EXPORTS_TRIE = 0x33 | LC_REQ_DYLD
LC_DYLD_CHAINED_FIXUPS = 0x34 | LC_REQ_DYLD

CPU_TYPE_ARM64 = 0x0100000c
CPU_SUBTYPE_MASK = 0x00ffffff
CPU_SUBTYPE_ARM64_ALL = 0
CPU_SUBTYPE_ARM64_V8 = 1
CPU_SUBTYPE_ARM64E = 2

S_ATTR_PURE_INSTRUCTIONS = 0x80000000
S_THREAD_LOCAL_REGULAR = 0x11
S_THREAD_LOCAL_ZEROFILL = 0x12
S_THREAD_LOCAL_VARIABLES = 0x13

PLUGIN_START = 0x420000000


def uleb(b, p):
    v = 0
    sh = 0
    while p < len(b):
        byte = b[p]
        p += 1
        v |= (byte & 0x7f) << sh
        if not (byte & 0x80):
            return v, p
        sh += 7
    return v, p


def sleb(b, p):
    v = 0
    sh = 0
    byte = 0
    while p < len(b):
        byte = b[p]
        p += 1
        v |= (byte & 0x7f) << sh
        sh += 7
        if not (byte & 0x80):
            break
    if sh < 64 and (byte & 0x40):
        v |= -(1 << sh)
    return v, p


class DSC:
    def __init__(self, main_path):
        self.files = []
        self.maps = []
        self.ranges = []
        self._load_file(main_path, True)
        so, sc = struct.unpack_from("<II", self.hdr, 0x188)
        for i in range(sc):
            suffix = self.hdr[so + i * 56 + 24 : so + (i + 1) * 56].split(b"\x00", 1)[0].decode()
            self._load_file(main_path + suffix, False)
        self.ranges.sort(key=lambda r: r[0])

        io, ic = struct.unpack_from("<II", self.hdr, 0x1c0)
        self.images_raw = {}
        self.image_list = []
        for i in range(ic):
            addr, mtime, inode, poff, pad = struct.unpack_from("<QQQII", self.hdr, io + i * 32)
            end = self.hdr.find(b"\x00", poff)
            p = self.hdr[poff:end].decode("utf-8", "replace")
            if p not in self.images_raw:
                self.images_raw[p] = addr
            self.image_list.append((p, addr))

        tva, tsz = struct.unpack_from("<QQ", self.hdr, 0x108)
        self.path_trie = self.read(tva, tsz) if tsz else b""
        self._exports_cache = {}
        self._deps_cache = {}

    def _load_file(self, path, is_main):
        f = open(path, "rb")
        mm = mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ)
        self.files.append(f)
        self.maps.append(mm)
        if is_main:
            self.hdr = mm
        mo, mc = struct.unpack_from("<II", mm, 0x138)
        for i in range(mc):
            addr, size, foff = struct.unpack_from("<QQQ", mm, mo + i * 56)
            self.ranges.append((addr, addr + size, mm, foff))

    def read(self, va, size):
        idx = bisect.bisect_right(self.ranges, (va, float("inf"))) - 1
        if idx < 0:
            raise KeyError(f"VA {hex(va)} not in DSC")
        s, e, mm, foff = self.ranges[idx]
        if not (s <= va and va + size <= e):
            raise KeyError(f"VA {hex(va)}+{size} out of DSC range")
        off = foff + (va - s)
        return mm[off : off + size]

    def path_trie_lookup(self, path):
        trie = self.path_trie
        if not trie:
            return None
        p = 0
        rem = path.encode()
        while p < len(trie):
            length, p = uleb(trie, p)
            children = p + length
            if not rem:
                if length:
                    idx, _ = uleb(trie, p)
                    if idx < len(self.image_list):
                        return self.image_list[idx][1]
                return None
            p = children
            n = trie[p]
            p += 1
            nxt = None
            for _ in range(n):
                z = trie.find(b"\x00", p)
                edge = trie[p:z]
                p = z + 1
                co, p = uleb(trie, p)
                if edge and rem.startswith(edge):
                    nxt = co
                    rem = rem[len(edge) :]
                    break
            if nxt is None:
                return None
            p = nxt
        return None

    def resolve_alias(self, name):
        if name == "/usr/lib/swift/libswiftNetwork.dylib":
            t = "/System/Library/Frameworks/Network.framework/Network"
            if t in self.images_raw:
                return t
        if name == "/usr/lib/swift/libswiftWebKit.dylib":
            t = "/System/Library/Frameworks/WebKit.framework/WebKit"
            if t in self.images_raw:
                return t
        pfx = "/usr/lib/swift/libswift"
        sfx = ".dylib"
        if name.startswith(pfx) and name.endswith(sfx) and len(name) > len(pfx) + len(sfx):
            foo = name[len(pfx) : -len(sfx)]
            cand = f"/System/Library/Frameworks/{foo}.framework/{foo}"
            if cand in self.images_raw:
                return cand
        return None

    def dsc_image(self, name):
        if name in self.images_raw:
            return self.images_raw[name]
        alt = self.resolve_alias(name)
        if alt:
            return self.images_raw.get(alt)
        return None

    def dsc_cached_image(self, name):
        a = self.images_raw.get(name)
        if a:
            return a
        return self.path_trie_lookup(name)

    def _parse_macho_meta(self, mh):
        if mh in self._exports_cache:
            return
        hdr = self.read(mh, 32)
        ncmds, sizeofcmds = struct.unpack_from("<II", hdr, 16)
        cmds = self.read(mh + 32, sizeofcmds)
        off = 0
        le_slide = 0
        et_off = et_sz = 0
        deps = []
        reexports = []
        for _ in range(ncmds):
            cmd, cmdsize = struct.unpack_from("<II", cmds, off)
            if cmd == LC_SEGMENT_64:
                segname = cmds[off + 8 : off + 24].split(b"\x00", 1)[0].decode("utf-8", "replace")
                vmaddr, vmsize, fileoff, filesize = struct.unpack_from("<QQQQ", cmds, off + 24)
                if segname == "__LINKEDIT":
                    le_slide = vmaddr - fileoff
            elif cmd == LC_DYLD_EXPORTS_TRIE:
                et_off, et_sz = struct.unpack_from("<II", cmds, off + 8)
            elif cmd in (LC_DYLD_INFO, LC_DYLD_INFO_ONLY):
                vals = struct.unpack_from("<IIIIIIIIIIII", cmds, off)
                if not et_sz and vals[11]:
                    et_off, et_sz = vals[10], vals[11]
            elif cmd in (LC_LOAD_DYLIB, LC_LOAD_WEAK_DYLIB, LC_REEXPORT_DYLIB, LC_LOAD_UPWARD_DYLIB, LC_LAZY_LOAD_DYLIB):
                noff = struct.unpack_from("<I", cmds, off + 8)[0]
                dn = cmds[off + noff : off + cmdsize].split(b"\x00", 1)[0].decode("utf-8", "replace")
                deps.append((cmd, dn))
                if cmd == LC_REEXPORT_DYLIB:
                    reexports.append(dn)
            off += cmdsize
        trie = self.read(le_slide + et_off, et_sz) if et_sz else b""
        self._exports_cache[mh] = (trie, reexports)
        self._deps_cache[mh] = deps

    def get_deps(self, mh):
        self._parse_macho_meta(mh)
        return self._deps_cache[mh]

    def lookup(self, mh, sym, depth=0, extra_reexport_cb=None):
        if depth > 8:
            return None
        self._parse_macho_meta(mh)
        trie, reexports = self._exports_cache[mh]
        if trie:
            res = self._trie_lookup(mh, trie, sym, depth, extra_reexport_cb)
            if res is not None:
                return res
        for dn in reexports:
            dmh = self.dsc_image(dn)
            if not dmh and dn.startswith("@") and extra_reexport_cb:
                dmh = extra_reexport_cb(dn, mh)
            if dmh:
                res = self.lookup(dmh, sym, depth + 1, extra_reexport_cb)
                if res is not None:
                    return res
        return None

    def _trie_lookup(self, mh, trie, sym, depth, extra_reexport_cb):
        p = 0
        s = sym.encode()
        empty_hops = 0
        while p < len(trie):
            tsize, p = uleb(trie, p)
            ch = p + tsize
            if not s and tsize:
                fl, p2 = uleb(trie, p)
                if fl & 0x08:
                    ord_, p2 = uleb(trie, p2)
                    z = trie.find(b"\x00", p2)
                    imp = trie[p2:z].decode("utf-8", "replace")
                    deps = self.get_deps(mh)
                    if 1 <= ord_ <= len(deps):
                        dn = deps[ord_ - 1][1]
                        dmh = self.dsc_image(dn)
                        if not dmh and dn.startswith("@") and extra_reexport_cb:
                            dmh = extra_reexport_cb(dn, mh)
                        if dmh:
                            return self.lookup(dmh, imp if imp else sym, depth + 1, extra_reexport_cb)
                    return None
                v, _ = uleb(trie, p2)
                if fl & 0x10:
                    return ("stub", mh + v)
                if (fl & 3) == 2:
                    return ("abs", v)
                return ("rel", mh + v)
            p = ch
            n = trie[p]
            p += 1
            nxt = None
            emp = None
            for _ in range(n):
                z = trie.find(b"\x00", p)
                edge = trie[p:z]
                p = z + 1
                co, p = uleb(trie, p)
                if not edge:
                    if emp is None:
                        emp = co
                elif s.startswith(edge):
                    nxt = co
                    s = s[len(edge) :]
                    break
            if nxt is not None:
                empty_hops = 0
                p = nxt
            elif emp is not None:
                empty_hops += 1
                if empty_hops > 32:
                    return None
                p = emp
            else:
                return None
        return None


def select_slice(data):
    le_magic = struct.unpack_from("<I", data, 0)[0]
    if le_magic == MH_MAGIC_64:
        return data, 0
    be_magic = struct.unpack_from(">I", data, 0)[0]
    if be_magic not in (FAT_MAGIC, FAT_MAGIC_64):
        return None, None
    is_64 = be_magic == FAT_MAGIC_64
    nfat = struct.unpack_from(">I", data, 4)[0]
    best_prio = 0
    best = None
    off = 8
    for _ in range(nfat):
        if is_64:
            ct, cs, so, sz, al, _ = struct.unpack_from(">IIQQII", data, off)
            off += 32
        else:
            ct, cs, so, sz, al = struct.unpack_from(">IIIII", data, off)
            off += 20
        if ct == CPU_TYPE_ARM64:
            sub = cs & CPU_SUBTYPE_MASK
            prio = {0: 3, 1: 2, 2: 1}.get(sub, 0)
            if prio > best_prio:
                best_prio = prio
                best = (so, sz)
    if not best:
        return None, None
    return data[best[0] : best[0] + best[1]], best[0]


class LooseImage:
    def __init__(self, bundle_path, raw_bytes):
        self.path = bundle_path
        sl, sl_off = select_slice(raw_bytes)
        if sl is None:
            raise ValueError(f"No arm64 slice in {bundle_path}")
        self.data = sl
        self.slice_offset = sl_off
        magic, cputype, cpusubtype, filetype, ncmds, sizeofcmds, flags, res = struct.unpack_from("<IIIIIIII", sl, 0)
        assert magic == MH_MAGIC_64
        self.arm64e = (cpusubtype & CPU_SUBTYPE_MASK) == CPU_SUBTYPE_ARM64E
        self.filetype = filetype
        self.segs = []
        self.deps = []
        self.reexports = []
        self.rpaths = []
        self.chained_cmd = None
        self.dyldinfo_cmd = None
        self.exports_cmd = None
        self.enc_cryptid = 0
        self.req_dyld_cmds = []
        self.tlv_regular = []
        self.tlv_zerofill = []
        self.tlv_vars = []
        self.tpidrro_sites = 0

        off = 32
        le_slide = 0
        text_vm = 0
        for _ in range(ncmds):
            cmd, cmdsize = struct.unpack_from("<II", sl, off)
            if cmd == LC_SEGMENT_64:
                segname = sl[off + 8 : off + 24].split(b"\x00", 1)[0].decode("utf-8", "replace")
                vmaddr, vmsize, fileoff, filesize, maxprot, initprot, nsects, sflags = struct.unpack_from(
                    "<QQQQIIII", sl, off + 24
                )
                if segname == "__TEXT":
                    text_vm = vmaddr
                if segname == "__LINKEDIT":
                    le_slide = vmaddr - fileoff
                sects = []
                soff = off + 72
                for _ in range(nsects):
                    sname = sl[soff : soff + 16].split(b"\x00", 1)[0].decode("utf-8", "replace")
                    s_seg = sl[soff + 16 : soff + 32].split(b"\x00", 1)[0].decode("utf-8", "replace")
                    s_addr, s_size, s_off, s_align, s_reloff, s_nreloc, s_flags = struct.unpack_from(
                        "<QQIIIII", sl, soff + 32
                    )
                    sects.append((sname, s_seg, s_addr, s_size, s_off, s_flags))
                    st = s_flags & 0xff
                    if st == S_THREAD_LOCAL_REGULAR:
                        self.tlv_regular.append((sname, s_addr, s_size))
                    elif st == S_THREAD_LOCAL_ZEROFILL:
                        self.tlv_zerofill.append((sname, s_addr, s_size))
                    elif st == S_THREAD_LOCAL_VARIABLES:
                        self.tlv_vars.append((sname, s_addr, s_size))
                    if (initprot & 4) and (s_flags & S_ATTR_PURE_INSTRUCTIONS) and s_size >= 4 and s_off + s_size <= len(sl):
                        sec_bytes = sl[s_off : s_off + (s_size & ~3)]
                        # Fast scan for 0xd53bd060..0xd53bd07f (little-endian: [60..7f] d0 3b d5)
                        pos = 0
                        pat = b"\xd0\x3b\xd5"
                        while True:
                            idx = sec_bytes.find(pat, pos)
                            if idx < 0:
                                break
                            if idx >= 1 and ((idx - 1) & 3) == 0 and 0x60 <= sec_bytes[idx - 1] <= 0x7f:
                                self.tpidrro_sites += 1
                            pos = idx + 1
                    soff += 80
                self.segs.append((segname, vmaddr, vmsize, fileoff, filesize, initprot, sflags, sects))
            elif cmd in (LC_LOAD_DYLIB, LC_LOAD_WEAK_DYLIB, LC_REEXPORT_DYLIB, LC_LOAD_UPWARD_DYLIB, LC_LAZY_LOAD_DYLIB):
                noff = struct.unpack_from("<I", sl, off + 8)[0]
                dn = sl[off + noff : off + cmdsize].split(b"\x00", 1)[0].decode("utf-8", "replace")
                self.deps.append((cmd, dn))
                if cmd == LC_REEXPORT_DYLIB:
                    self.reexports.append(dn)
            elif cmd == LC_RPATH:
                noff = struct.unpack_from("<I", sl, off + 8)[0]
                rp = sl[off + noff : off + cmdsize].split(b"\x00", 1)[0].decode("utf-8", "replace")
                self.rpaths.append(rp)
            elif cmd == LC_ENCRYPTION_INFO_64:
                self.enc_cryptid = struct.unpack_from("<I", sl, off + 16)[0]
            elif cmd == LC_DYLD_CHAINED_FIXUPS:
                self.chained_cmd = struct.unpack_from("<II", sl, off + 8)
            elif cmd == LC_DYLD_EXPORTS_TRIE:
                self.exports_cmd = struct.unpack_from("<II", sl, off + 8)
            elif cmd in (LC_DYLD_INFO, LC_DYLD_INFO_ONLY):
                self.dyldinfo_cmd = struct.unpack_from("<IIIIIIIIII", sl, off + 8)
            elif cmd & LC_REQ_DYLD:
                self.req_dyld_cmds.append(cmd)
            off += cmdsize

        self.text_vm = text_vm
        self.trie = b""
        if self.exports_cmd and self.exports_cmd[1]:
            doff, dsz = self.exports_cmd
            self.trie = sl[doff : doff + dsz]
        elif self.dyldinfo_cmd and self.dyldinfo_cmd[9]:
            eoff, esz = self.dyldinfo_cmd[8], self.dyldinfo_cmd[9]
            self.trie = sl[eoff : eoff + esz]

    def lookup_export(self, dsc, sym, base_addr, depth=0, reexport_cb=None):
        if depth > 8:
            return None
        if self.trie:
            p = 0
            s = sym.encode()
            empty_hops = 0
            while p < len(self.trie):
                tsize, p = uleb(self.trie, p)
                ch = p + tsize
                if not s and tsize:
                    fl, p2 = uleb(self.trie, p)
                    if fl & 0x08:
                        ord_, p2 = uleb(self.trie, p2)
                        z = self.trie.find(b"\x00", p2)
                        imp = self.trie[p2:z].decode("utf-8", "replace")
                        if 1 <= ord_ <= len(self.deps):
                            dn = self.deps[ord_ - 1][1]
                            return ("__reexport__", dn, imp if imp else sym)
                        return None
                    v, _ = uleb(self.trie, p2)
                    if fl & 0x10:
                        return ("stub", base_addr + v)
                    if (fl & 3) == 2:
                        return ("abs", v)
                    return ("rel", base_addr + v)
                p = ch
                n = self.trie[p]
                p += 1
                nxt = None
                emp = None
                for _ in range(n):
                    z = self.trie.find(b"\x00", p)
                    edge = self.trie[p:z]
                    p = z + 1
                    co, p = uleb(self.trie, p)
                    if not edge:
                        if emp is None:
                            emp = co
                    elif s.startswith(edge):
                        nxt = co
                        s = s[len(edge) :]
                        break
                if nxt is not None:
                    empty_hops = 0
                    p = nxt
                elif emp is not None:
                    empty_hops += 1
                    if empty_hops > 32:
                        return None
                    p = emp
                else:
                    break
        for dn in self.reexports:
            if reexport_cb:
                r = reexport_cb(dn, sym, depth + 1)
                if r is not None:
                    return r
        return None


def parse_stubs(stubs_path):
    code_stubs = set()
    data_stubs = set()
    if not os.path.isfile(stubs_path):
        return code_stubs, data_stubs
    with open(stubs_path) as f:
        txt = f.read()
    parts = txt.split(".section __DATA,__data")
    code_part = parts[0].split(".section __TEXT,__cstring")[0]
    for m in re.finditer(r'^"?([^"\n:]+)"?:', code_part, re.M):
        code_stubs.add(m.group(1))
    if len(parts) > 1:
        for m in re.finditer(r'^"?([^"\n:]+)"?:', parts[1], re.M):
            data_stubs.add(m.group(1))
    return code_stubs, data_stubs


def parse_chained_imports(img):
    if not img.chained_cmd or not img.chained_cmd[1]:
        return []
    doff, dsz = img.chained_cmd
    blob = img.data[doff : doff + dsz]
    ver, starts_off, imp_off, sym_off, count, imp_fmt, sym_fmt = struct.unpack_from("<IIIIIII", blob, 0)
    if not count:
        return []
    stride = {1: 4, 2: 8, 3: 16}[imp_fmt]
    out = []
    for i in range(count):
        pos = imp_off + i * stride
        if imp_fmt in (1, 2):
            v = struct.unpack_from("<I", blob, pos)[0]
            ord_ = v & 0xff
            if ord_ > 0xf0:
                ord_ -= 0x100
            weak = (v >> 8) & 1
            noff = v >> 9
        else:
            v = struct.unpack_from("<Q", blob, pos)[0]
            ord_ = v & 0xffff
            if ord_ > 0xfff0:
                ord_ -= 0x10000
            weak = (v >> 16) & 1
            noff = v >> 32
        z = blob.find(b"\x00", sym_off + noff)
        sym = blob[sym_off + noff : z].decode("utf-8", "replace")
        out.append(("chained", ord_, sym, weak))
    return out


def parse_dyldinfo_binds(img):
    if not img.dyldinfo_cmd:
        return []
    roff, rsz, boff, bsz, wboff, wbsz, lboff, lbsz, eoff, esz = img.dyldinfo_cmd
    out = []
    for kind, off, sz in [("bind", boff, bsz), ("weak_bind", wboff, wbsz), ("lazy_bind", lboff, lbsz)]:
        if not sz:
            continue
        b = img.data[off : off + sz]
        p = 0
        ord_ = -3 if kind == "weak_bind" else 0
        weak = 1 if kind == "weak_bind" else 0
        sym = None
        imm_flags = 0
        while p < len(b):
            byte = b[p]
            p += 1
            op = byte & 0xf0
            imm = byte & 0x0f
            if op == 0x00:
                if kind == "lazy_bind":
                    continue
                break
            elif op == 0x10:
                ord_ = imm
            elif op == 0x20:
                ord_, p = uleb(b, p)
            elif op == 0x30:
                ord_ = struct.unpack("<b", bytes([0xf0 | imm]))[0] if imm else 0
            elif op == 0x40:
                z = b.find(b"\x00", p)
                sym = b[p:z].decode("utf-8", "replace")
                p = z + 1
                imm_flags = imm
                weak = 1 if kind == "weak_bind" else (imm & 1)
            elif op == 0x50:
                pass
            elif op == 0x60:
                _, p = sleb(b, p)
            elif op == 0x70:
                _, p = uleb(b, p)
            elif op == 0x80:
                _, p = uleb(b, p)
            elif op in (0x90, 0xa0, 0xb0, 0xc0):
                if op == 0xc0:
                    _, p = uleb(b, p)
                    _, p = uleb(b, p)
                elif op == 0xa0:
                    _, p = uleb(b, p)
                out.append((kind, ord_, sym, weak, imm_flags))
    return out


def audit_ipa(ipa_path, dsc, code_stubs, data_stubs, lsk_exports):
    print(f"\n==================== {os.path.basename(ipa_path)} ====================")
    with zipfile.ZipFile(ipa_path) as z:
        app_dirs = sorted({n.split("/")[1] for n in z.namelist() if len(n.split("/")) >= 3 and n.split("/")[1].endswith(".app")})
        if not app_dirs:
            print("  No .app found")
            return
        app_dir = app_dirs[0]
        app_name = app_dir[:-4]
        exe_zip = f"Payload/{app_dir}/{app_name}"
        if exe_zip not in z.namelist():
            # fallback CFBundleExecutable not parsed, find any macho in app root
            cands = [n for n in z.namelist() if n.startswith(f"Payload/{app_dir}/") and n.count("/") == 2 and not n.endswith(".plist")]
            exe_zip = cands[0]

        loose_by_bundle_path = {}
        for n in z.namelist():
            if n.endswith("/"):
                continue
            parts = n.split("/")
            is_exe = n == exe_zip
            is_fw = (len(parts) == 5 and parts[1] == app_dir and parts[2] == "Frameworks" and
                     parts[3].endswith(".framework") and parts[4] == parts[3][:-10])
            is_dylib = (len(parts) == 4 and parts[1] == app_dir and parts[2] == "Frameworks" and
                        parts[3].endswith(".dylib"))
            if is_exe or is_fw or is_dylib:
                bpath = "/" + "/".join(parts[1:])
                loose_by_bundle_path[bpath] = LooseImage(bpath, z.read(n))

    exe_bpath = "/" + "/".join(exe_zip.split("/")[1:])
    exe = loose_by_bundle_path[exe_bpath]
    app_dir_guest = "/" + app_dir

    # Simulate build_image_list() + resolve_embedded_framework()
    fw_base = 0x310000000
    loaded_loose = {}  # bpath -> (base, LooseImage)
    loaded_by_install = {}  # @rpath/... -> base
    loaded_order = []  # (kind, id, base, obj)

    def resolve_embedded(name, parent_img):
        if name in loaded_by_install:
            return loaded_by_install[name]
        rps = []
        if name.startswith("@rpath/"):
            tail = name[7:]
            if parent_img is not None:
                rps.extend(parent_img.rpaths[:16])
            if parent_img is not exe:
                rps.extend(exe.rpaths[: 32 - len(rps)])
        elif name.startswith("@executable_path/"):
            tail = name[17:]
            rps = ["@executable_path"]
        elif name.startswith("@loader_path/"):
            tail = name[13:]
            rps = ["@loader_path"]
        else:
            return None

        parent_dir = os.path.dirname(parent_img.path) if parent_img else app_dir_guest
        for rp in rps:
            if rp.startswith("@executable_path"):
                exp_rp = app_dir_guest + rp[16:]
            elif rp.startswith("@loader_path"):
                exp_rp = parent_dir + rp[12:]
            else:
                exp_rp = rp
            cand = os.path.normpath(exp_rp + "/" + tail)
            if cand.startswith("/") and dsc.dsc_image(cand):
                return dsc.dsc_image(cand)
            if cand in loose_by_bundle_path:
                if cand not in loaded_loose:
                    nonlocal fw_base
                    img = loose_by_bundle_path[cand]
                    base = fw_base
                    max_end = base + 0x1000000
                    for _, vm, vsz, _, _, _, _, _ in img.segs:
                        if vm == 0 and vsz == 0:
                            continue
                        seg_end = base + (vm - img.text_vm) + vsz
                        if seg_end > max_end:
                            max_end = seg_end
                    fw_base = ((max_end + 0xffffff) & ~0xffffff) + 0x1000000
                    loaded_loose[cand] = (base, img)
                loaded_by_install[name] = loaded_loose[cand][0]
                return loaded_loose[cand][0]
        return None

    seen_mh = set()
    via_upward = {}
    queue = []

    def add_img(kind, ident, mh, obj):
        if mh in seen_mh:
            return
        seen_mh.add(mh)
        via_upward[mh] = False
        queue.append((kind, ident, mh, obj))

    add_img("loose", exe.path, 0x100000000, exe)
    missing_deps = []
    alias_only_trie = []
    i = 0
    while i < len(queue):
        kind, ident, mh, obj = queue[i]
        i += 1
        deps = obj.deps if kind == "loose" else dsc.get_deps(mh)
        for cmd, dn in deps:
            is_weak = cmd == LC_LOAD_WEAK_DYLIB
            up = 1 if cmd == LC_LOAD_UPWARD_DYLIB else 2 if cmd == LC_LAZY_LOAD_DYLIB else 0
            if up == 2 or (up and via_upward[mh]):
                continue
            target_mh = None
            if dn.startswith("@"):
                target_mh = resolve_embedded(dn, obj if kind == "loose" else None)
            if not target_mh:
                target_mh = dsc.dsc_image(dn)
            if not target_mh:
                trie_mh = dsc.dsc_cached_image(dn)
                if trie_mh:
                    alias_only_trie.append((ident, dn, trie_mh))
                else:
                    missing_deps.append((ident, dn, is_weak))
                continue
            if target_mh not in seen_mh:
                if target_mh in {b for b, _ in loaded_loose.values()}:
                    l_obj = next(im for b, im in loaded_loose.values() if b == target_mh)
                    add_img("loose", l_obj.path, target_mh, l_obj)
                else:
                    add_img("dsc", dn, target_mh, None)
                via_upward[target_mh] = bool(up == 1 or via_upward[mh])

    print(f"  Images in closure: {len(queue)} (loose={1 + len(loaded_loose)}, next_fw_base={hex(fw_base)}, overlap_plugin={fw_base >= PLUGIN_START})")
    if alias_only_trie:
        print(f"  [!] dsc_image MISSES dylibsTrie alias (only dsc_cached_image finds): {alias_only_trie[:5]}")
    if missing_deps:
        print(f"  Missing deps ({len(missing_deps)}): {missing_deps[:10]}")

    # Check plugin.c compatibility on bundled frameworks
    plugin_rejects = []
    for cand, (_, fw) in loaded_loose.items():
        reasons = []
        if fw.enc_cryptid:
            reasons.append("encrypted")
        if fw.dyldinfo_cmd and any(fw.dyldinfo_cmd[k] for k in (1, 3, 5, 7)):
            reasons.append("dyld-info-opcodes")
        for _, dn in fw.deps:
            if not dn.startswith("/"):
                reasons.append(f"non-slash-dep({dn})")
                break
        if fw.tpidrro_sites:
            reasons.append(f"tpidrro_sites={fw.tpidrro_sites}")
        if reasons:
            plugin_rejects.append((os.path.basename(cand), reasons))
    if plugin_rejects:
        print(f"  Bundled frameworks vs plugin.c / TPIDRRO_EL0: {plugin_rejects[:8]} (total {len(plugin_rejects)})")

    # Audit every import of every loose image!
    loose_by_mh = {0x100000000: exe}
    for cand, (b, im) in loaded_loose.items():
        loose_by_mh[b] = im

    lookup_cache = {}
    def lookup_in_mh(mh, sym, depth=0):
        if depth == 0 and (mh, sym) in lookup_cache:
            return lookup_cache[(mh, sym)]
        if depth > 8:
            return None
        if mh in loose_by_mh:
            im = loose_by_mh[mh]
            def reexp_cb(dn, s, d):
                tmh = resolve_embedded(dn, im) if dn.startswith("@") else dsc.dsc_image(dn)
                return lookup_in_mh(tmh, s, d) if tmh else None
            r = im.lookup_export(dsc, sym, mh, depth, reexp_cb)
            if r and r[0] == "__reexport__":
                _, dn, imp_sym = r
                tmh = resolve_embedded(dn, im) if dn.startswith("@") else dsc.dsc_image(dn)
                res = lookup_in_mh(tmh, imp_sym, depth + 1) if tmh else None
                if depth == 0:
                    lookup_cache[(mh, sym)] = res
                return res
            if depth == 0:
                lookup_cache[(mh, sym)] = r
            return r
        def dsc_reexp_cb(dn, parent_mh):
            return resolve_embedded(dn, loose_by_mh.get(parent_mh))
        res = dsc.lookup(mh, sym, depth, dsc_reexp_cb)
        if depth == 0:
            lookup_cache[(mh, sym)] = res
        return res

    lsk_mh = dsc.dsc_image("/usr/lib/system/libsystem_kernel.dylib")
    stub_hits = set()
    abs0_chained = []
    weak_bind_missing = []
    unresolved_strong = []
    unresolved_weak = []
    unresolved_lazy = []
    tlv_anomalies = []

    all_loose = [(0x100000000, exe)] + [(b, im) for b, im in loaded_loose.values()]
    for mh, im in all_loose:
        # Check TLV layout
        if im.tlv_vars:
            if len(im.tlv_vars) > 8:
                tlv_anomalies.append((im.path, f"nv={len(im.tlv_vars)}>8"))
            if im.tlv_regular and im.tlv_zerofill:
                r_end = max(a + sz for _, a, sz in im.tlv_regular)
                z_start = min(a for _, a, _ in im.tlv_zerofill)
                if z_start < min(a for _, a, _ in im.tlv_regular):
                    tlv_anomalies.append((im.path, "zerofill before regular"))
                elif z_start > r_end + 64:
                    tlv_anomalies.append((im.path, f"gap {z_start - r_end}B between regular & zerofill"))

        # Parse imports
        imports = parse_chained_imports(im) + [(k, o, s, w) for (k, o, s, w, _) in parse_dyldinfo_binds(im)]
        for kind, ord_, sym, weak in imports:
            if sym == "__tlv_bootstrap":
                continue
            res = None
            target_mh = None
            if ord_ > 0:
                if ord_ <= len(im.deps):
                    cmd, dn = im.deps[ord_ - 1]
                    is_weak_cmd = cmd == LC_LOAD_WEAK_DYLIB
                    target_mh = resolve_embedded(dn, im) if dn.startswith("@") else dsc.dsc_image(dn)
                    if target_mh:
                        res = lookup_in_mh(target_mh, sym)
                    elif is_weak_cmd:
                        weak = 1
            elif ord_ in (0, -1):
                target_mh = mh if ord_ == 0 else 0x100000000
                res = lookup_in_mh(target_mh, sym)
            else:
                for _, _, qmh, _ in queue:
                    res = lookup_in_mh(qmh, sym)
                    if res is not None:
                        break
                if res is None:
                    res = lookup_in_mh(mh, sym)

            if res is None:
                if kind == "weak_bind":
                    weak_bind_missing.append((os.path.basename(im.path), sym))
                elif kind == "lazy_bind" and not weak:
                    unresolved_lazy.append((os.path.basename(im.path), ord_, sym))
                elif weak:
                    unresolved_weak.append((os.path.basename(im.path), ord_, sym))
                else:
                    unresolved_strong.append((os.path.basename(im.path), kind, ord_, sym))
            else:
                rkind, rval = res
                if kind == "chained" and rkind == "abs" and rval == 0 and not weak:
                    abs0_chained.append((os.path.basename(im.path), sym))
                if sym in code_stubs or sym in data_stubs:
                    # Check if symbol resolves through libsystem_kernel (directly or via libSystem.B reexport)
                    if dsc.lookup(lsk_mh, sym) is not None:
                        stub_hits.add((sym, "code" if sym in code_stubs else "data"))

    print(f"  Imports hitting LSK stubs ({len(stub_hits)}): {sorted(stub_hits)[:15]}")
    if abs0_chained:
        print(f"  [BUG] Strong chained fixup bound to abs 0 (macho.c:372 fails!): {abs0_chained[:10]}")
    if weak_bind_missing:
        print(f"  [BUG] weak_bind symbols missing from export tries (macho.c:568 writes NULL!): {len(weak_bind_missing)} e.g. {weak_bind_missing[:8]}")
    if unresolved_strong:
        print(f"  [BUG] Unresolved strong binds ({len(unresolved_strong)}): {unresolved_strong[:10]}")
    if unresolved_lazy:
        print(f"  Unresolved lazy binds (trapped): {len(unresolved_lazy)} e.g. {unresolved_lazy[:6]}")
    if unresolved_weak:
        print(f"  Unresolved weak_imports (bound to 0): {len(unresolved_weak)} e.g. {unresolved_weak[:8]}")
    if tlv_anomalies:
        print(f"  TLV layout anomalies: {tlv_anomalies[:5]}")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--dsc", default=os.environ.get('IOSWINE_DSC') or DEFAULT_DSC)
    ap.add_argument("--stubs", default=os.path.join(ROOT, 'build/lsk/gen/stubs.S'))
    ap.add_argument("--apps-dir", default=os.path.join(ROOT, 'vendor-local/apps'))
    args = ap.parse_args()

    print("Loading DSC...")
    dsc = DSC(args.dsc)
    code_stubs, data_stubs = parse_stubs(args.stubs)
    print(f"LSK stubs loaded: {len(code_stubs)} code, {len(data_stubs)} data")

    ipas = []
    for root, _, files in os.walk(args.apps_dir):
        for fn in files:
            if fn.endswith(".ipa"):
                ipas.append(os.path.join(root, fn))
    ipas.sort()
    for ipa in ipas:
        audit_ipa(ipa, dsc, code_stubs, data_stubs, None)


if __name__ == "__main__":
    main()
