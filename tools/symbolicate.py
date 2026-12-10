#!/usr/bin/env python3
"""Symbolicate ioswine guest crash logs ([lsk CRASH], [lsk frame], SIGQUIT [lsk DUMP]).

Usage:
  tools/symbolicate.py <run.log> [--maps maps.txt] [--lsk PATH] [--cache PATH]
                                 [--no-dumps] [--json] [--jobs N]
  tools/symbolicate.py --index <dir_or_log...> --out build/crash-index.md
                                 [--cache PATH] [--jobs N]

Library entry points (used by tools/overnight/hunt.py and tools/ca_prof_report.py):
  Symbolizer, parse_log, symbolize_log, format_log_report, build_crash_index,
  demangle, strip_pac, sig_name
"""
import argparse
import bisect
import concurrent.futures
import datetime
import glob
import json
import os
import re
import shutil
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, ".."))
NDK_HOME = os.environ.get("ANDROID_NDK_HOME")
DSC_REL = "23G90__iPhone17,3/dyld_shared_cache_arm64e"
DSC_LO, DSC_HI = 0x180000000, 0x2c4000000
LSK_BASE = 0x300000000

SIG_NAMES = {
    4: "SIGILL",
    5: "SIGTRAP",
    6: "SIGABRT",
    7: "SIGBUS",
    8: "SIGFPE",
    11: "SIGSEGV",
}

# Known app aliases -> local .app directory names (order = preferred version first).
APP_ALIASES = {
    "aidoku": ["Aidoku.app"],
    "youtube": ["YouTube.app"],
    "telegram": ["Telegram.app"],
    "discord": ["Discord.app"],
    "duckduckgo": ["DuckDuckGo.app"],
    "redditapp": ["RedditApp.app"],
    "reddit": ["RedditApp.app"],
    "claude": ["Claude.app"],
    "chatgpt": ["ChatGPT.app"],
    "gemini": ["Gemini.app"],
    "opencode": ["OpenCode.app"],
    "overcast": ["Overcast.app"],
    "speedtest": ["SpeedTest.app"],
    "aida64": ["AIDA64.app"],
    "feather": ["Feather.app"],
    "yattee": ["Yattee.app"],
    "spotube5": ["stable.app"],
    "spotube": ["Spotube.app"],
    "spotify": ["Spotify.app"],
    "messenger": ["Messenger.app"],
}

# Explicit preferred subdir order when multiple versions of the same .app exist locally.
APP_DIR_PREFERENCE = {
    "Telegram.app": [
        "ph.telegra.Telegraph-13.5/x/Payload/Telegram.app",
        "Telegram-10.0.3-build26855/x/Payload/Telegram.app",
    ],
}


def find_main_root():
    """Return the main git worktree root (so worktrees can locate vendor-local/ and build/)."""
    try:
        out = subprocess.check_output(
            ["git", "-C", ROOT, "rev-parse", "--git-common-dir"],
            stderr=subprocess.DEVNULL,
            timeout=5,
        ).decode("utf-8", "replace").strip()
        if out:
            common = out if os.path.isabs(out) else os.path.abspath(os.path.join(ROOT, out))
            parent = os.path.dirname(common)
            if os.path.isdir(parent):
                return parent
    except (OSError, subprocess.SubprocessError):
        pass
    return ROOT


MAIN_ROOT = find_main_root()


def find_vendor_root():
    for base in (ROOT, MAIN_ROOT):
        cand = os.path.join(base, "vendor-local")
        if os.path.isdir(cand):
            return cand
    return os.path.join(ROOT, "vendor-local")


def build_roots():
    out = [os.path.join(ROOT, "build")]
    mb = os.path.join(MAIN_ROOT, "build")
    if mb not in out:
        out.append(mb)
    return out


def default_dsc_path(vendor_root=None):
    vr = vendor_root or find_vendor_root()
    return os.path.join(vr, DSC_REL)


def default_cache_path():
    for br in build_roots():
        cand = os.path.join(br, "symcache.json")
        if os.path.exists(cand):
            return cand
    for br in build_roots():
        cand = os.path.join(br, "overnight", "symcache.json")
        if os.path.exists(cand):
            return cand
    return os.path.join(ROOT, "build", "symcache.json")


def tool(name):
    if NDK_HOME:
        p = os.path.join(NDK_HOME, "toolchains/llvm/prebuilt/linux-x86_64/bin", name)
        if os.access(p, os.X_OK):
            return p
    return shutil.which(name)


def strip_pac(a):
    if a >= (1 << 48):
        return a & ((1 << 39) - 1)
    if a >= (1 << 39):
        low = a & ((1 << 39) - 1)
        if 0x100000000 <= low < 0x800000000:
            return low
    return a


def sig_name(sig_val):
    if isinstance(sig_val, str):
        try:
            sig_num = int(sig_val, 16) if sig_val.startswith("0x") else int(sig_val)
        except ValueError:
            return sig_val
    else:
        sig_num = int(sig_val)
    return SIG_NAMES.get(sig_num, "SIG%d" % sig_num)


def devkey(dpath):
    m = re.search(r"[^/]+\.app/.+$", dpath)
    return m.group(0) if m else dpath


def normalize_app_name(raw):
    if not raw:
        return "unknown"
    s = raw.strip()
    if s.startswith("bundle-"):
        s = s[7:]
    return s.lower()


def discover_local_apps(vendor_root=None):
    """Map '<Name>.app' -> [absolute local .app dirs], honoring preferred versions."""
    vr = vendor_root or find_vendor_root()
    apps_dir = os.path.join(vr, "apps")
    found = {}
    if not os.path.isdir(apps_dir):
        return found
    for pat in (
        os.path.join(apps_dir, "*", "x", "Payload", "*.app"),
        os.path.join(apps_dir, "*", "Payload", "*.app"),
        os.path.join(apps_dir, "*", "*.app"),
    ):
        for p in sorted(glob.glob(pat)):
            if os.path.isdir(p):
                key = os.path.basename(p)
                found.setdefault(key, [])
                if p not in found[key]:
                    found[key].append(p)
    for app_bundle, rel_order in APP_DIR_PREFERENCE.items():
        if app_bundle in found:
            ordered = []
            for rel in rel_order:
                full = os.path.join(apps_dir, rel)
                if full in found[app_bundle]:
                    ordered.append(full)
            for p in found[app_bundle]:
                if p not in ordered:
                    ordered.append(p)
            found[app_bundle] = ordered
    return found


def discover_builds():
    """Return (digest->label, digest->lsk_path, fallback_lsk_path)."""
    digests = {}
    lsks = {}
    fallback_lsk = None
    for br in build_roots():
        for dp in sorted(glob.glob(os.path.join(br, "*", "digest.txt"))):
            try:
                with open(dp, "r", encoding="utf-8") as fh:
                    dig = fh.read().strip()
            except OSError:
                continue
            if not dig:
                continue
            bdir = os.path.dirname(dp)
            digests.setdefault(dig, os.path.basename(bdir))
            lsk = os.path.join(bdir, "payload", "libsystem_kernel.dylib")
            if os.path.exists(lsk):
                lsks.setdefault(dig, lsk)
        sb = os.path.join(br, "swarm", "base-digest")
        if os.path.exists(sb):
            try:
                with open(sb, "r", encoding="utf-8") as fh:
                    dig = fh.read().strip()
            except OSError:
                dig = ""
            if dig:
                digests.setdefault(dig, "swarm/base")
                lsk = os.path.join(br, "swarm", "base-payload", "libsystem_kernel.dylib")
                if os.path.exists(lsk):
                    lsks.setdefault(dig, lsk)
    for rel in (
        os.path.join("swarm", "base-payload", "libsystem_kernel.dylib"),
        os.path.join("092-release", "payload", "libsystem_kernel.dylib"),
        "libsystem_kernel.dylib",
    ):
        for br in build_roots():
            cand = os.path.join(br, rel)
            if fallback_lsk is None and os.path.exists(cand):
                fallback_lsk = cand
    return digests, lsks, fallback_lsk


# --------------------------------------------------------------------------------------------
# Demangling (Itanium C++ + Swift)
# --------------------------------------------------------------------------------------------
RE_CXX_MANGLED = re.compile(r"(?<=!)__Z[\w.$]+|(?<=!)_Z[\w.$]+")
RE_SWIFT_MANGLED = re.compile(r"(?<=!)_?\$[sS][\w.$]+|(?<=!)__T[\w.$]+")


def demangle(names):
    """Demangle C++ and Swift symbols inside 'module!sym+off' strings; leave other text intact."""
    out_names = list(names)

    # 1. Itanium C++ via llvm-cxxfilt
    cf = tool("llvm-cxxfilt")
    cxx_toks = sorted({t for n in out_names for t in RE_CXX_MANGLED.findall(n)})
    if cf and cxx_toks:
        try:
            p = subprocess.run([cf, "-_"], input="\n".join(cxx_toks).encode(),
                               stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, timeout=30)
            lines = p.stdout.decode("utf-8", "replace").splitlines()
            if len(lines) == len(cxx_toks):
                table = dict(zip(cxx_toks, lines))
                out_names = [RE_CXX_MANGLED.sub(lambda m: table.get(m.group(0), m.group(0)), n) for n in out_names]
        except (OSError, subprocess.SubprocessError):
            pass

    # 2. Swift via swift-demangle
    sd = tool("swift-demangle")
    sw_toks = sorted({t for n in out_names for t in RE_SWIFT_MANGLED.findall(n)})
    if sd and sw_toks:
        try:
            p = subprocess.run([sd, "-compact"], input="\n".join(sw_toks).encode(),
                               stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, timeout=30)
            lines = p.stdout.decode("utf-8", "replace").splitlines()
            if len(lines) == len(sw_toks):
                table = dict(zip(sw_toks, lines))
                out_names = [RE_SWIFT_MANGLED.sub(lambda m: table.get(m.group(0), m.group(0)), n) for n in out_names]
        except (OSError, subprocess.SubprocessError):
            pass

    return out_names


# --------------------------------------------------------------------------------------------
# Symbolizer engine
# --------------------------------------------------------------------------------------------
class Symbolizer:
    def __init__(self, cache_path=None, lsk_path=None, dsc_path=None, vendor_root=None, jobs=3):
        self.vendor_root = vendor_root or find_vendor_root()
        self.dsc_path = dsc_path or default_dsc_path(self.vendor_root)
        self.cache_path = cache_path or default_cache_path()
        self.jobs = max(1, int(jobs))
        self.builds, self.build_lsks, self.fallback_lsk = discover_builds()
        self.lsk_path = lsk_path or self.fallback_lsk
        self.local_apps = discover_local_apps(self.vendor_root)
        self.cache = {"dsc": {}, "macho": {}}
        if self.cache_path and os.path.exists(self.cache_path):
            try:
                with open(self.cache_path, "r", encoding="utf-8") as f:
                    loaded = json.load(f)
                if isinstance(loaded, dict):
                    if isinstance(loaded.get("dsc"), dict):
                        self.cache["dsc"].update(loaded["dsc"])
                    if isinstance(loaded.get("macho"), dict):
                        self.cache["macho"].update(loaded["macho"])
            except (OSError, ValueError):
                pass
        self.nm_mem = {}
        self.sym_mem = {}  # (path, addr) -> (sym, off, file_line) or None
        self.dirty = False
        self.lsk_end = self._compute_lsk_end(self.lsk_path)

    def _compute_lsk_end(self, path):
        if path and os.path.exists(path):
            info = self.macho_info(path)
            return LSK_BASE + (info["end"] if info else 0x400000)
        return LSK_BASE + 0x400000

    def lsk_for_candidate(self, candidate):
        if candidate and candidate in self.build_lsks:
            return self.build_lsks[candidate]
        return self.lsk_path

    def build_label(self, candidate):
        if not candidate:
            return "pre-cand"
        if candidate in self.builds:
            return self.builds[candidate]
        return "cand:" + candidate[:8]

    def save(self):
        if self.dirty and self.cache_path:
            parent = os.path.dirname(os.path.abspath(self.cache_path))
            os.makedirs(parent, exist_ok=True)
            tmp = self.cache_path + ".tmp"
            with open(tmp, "w", encoding="utf-8") as f:
                json.dump(self.cache, f, indent=0, sort_keys=True)
            os.replace(tmp, self.cache_path)
            self.dirty = False

    @staticmethod
    def _file_key(path):
        st = os.stat(path)
        return "%s|%d|%d" % (os.path.abspath(path), st.st_size, int(st.st_mtime))

    def macho_info(self, path):
        if not path or not os.path.exists(path):
            return None
        key = self._file_key(path)
        if key in self.cache["macho"]:
            return self.cache["macho"][key]
        od = tool("llvm-objdump")
        if not od:
            return None
        info = {"segs": [], "sects": {}}
        try:
            out = subprocess.run([od, "--macho", "--private-headers", path],
                                 stdout=subprocess.PIPE, stderr=subprocess.DEVNULL,
                                 timeout=120).stdout.decode("utf-8", "replace")
            seg = None
            for line in out.splitlines():
                s = line.split()
                if len(s) == 2 and line.startswith("  segname"):
                    seg = {"name": s[1]}
                    info["segs"].append(seg)
                elif seg is not None and len(s) == 2 and s[0] in ("vmaddr", "vmsize") and s[0] not in seg:
                    seg[s[0]] = int(s[1], 16)
                elif line.startswith("Section") or line.startswith("Load command"):
                    seg = None
            out = subprocess.run([od, "--macho", "--section-headers", path],
                                 stdout=subprocess.PIPE, stderr=subprocess.DEVNULL,
                                 timeout=120).stdout.decode("utf-8", "replace")
            for line in out.splitlines():
                s = line.split()
                if len(s) >= 4 and s[0].isdigit():
                    info["sects"].setdefault(s[1], int(s[3], 16))
        except (OSError, subprocess.SubprocessError, ValueError):
            return None
        segs = [g for g in info["segs"] if g.get("name") != "__PAGEZERO" and "vmaddr" in g and "vmsize" in g]
        if not segs:
            return None
        info["text_size"] = next((g["vmsize"] for g in segs if g.get("name") == "__TEXT"), None)
        info["start"] = min(g["vmaddr"] for g in segs)
        info["end"] = max(g["vmaddr"] + g["vmsize"] for g in segs)
        info.pop("segs")
        self.cache["macho"][key] = info
        self.dirty = True
        return info

    def nm(self, path):
        if path in self.nm_mem:
            return self.nm_mem[path]
        syms = []
        nm_bin = tool("llvm-nm")
        if nm_bin and path and os.path.exists(path):
            try:
                out = subprocess.run([nm_bin, "-n", "--defined-only", "--no-dyldinfo", path],
                                     stdout=subprocess.PIPE, stderr=subprocess.DEVNULL,
                                     timeout=300).stdout.decode("utf-8", "replace")
                for line in out.splitlines():
                    s = line.split(None, 2)
                    if len(s) == 3 and s[1] in ("t", "T", "s", "S"):
                        syms.append((int(s[0], 16), s[2]))
            except (OSError, subprocess.SubprocessError, ValueError):
                pass
        syms.sort()
        self.nm_mem[path] = ([a for a, _ in syms], [n for _, n in syms])
        return self.nm_mem[path]

    def nearest_nm(self, path, addr, maxdelta):
        addrs, names = self.nm(path)
        i = bisect.bisect_right(addrs, addr) - 1
        if i >= 0 and addr - addrs[i] < maxdelta:
            nm = names[i]
            if nm in ("__mh_execute_header", "_mh_execute_header", "__mh_dylib_header", "_mh_dylib_header"):
                return None, None
            return nm, addr - addrs[i]
        return None, None

    def symbolize_macho(self, path, static_addr, maxdelta=0x10000):
        """Return (sym_name, offset, file_line_or_None) using llvm-symbolizer then llvm-nm."""
        if not path or not os.path.exists(path):
            return None, None, None
        ckey = (path, static_addr)
        if ckey in self.sym_mem:
            return self.sym_mem[ckey]

        res = (None, None, None)
        lsym = tool("llvm-symbolizer")
        if lsym:
            try:
                p = subprocess.run(
                    [lsym, "--obj=" + path, "--output-style=JSON", "--no-demangle", "0x%x" % static_addr],
                    stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, timeout=30,
                )
                if p.returncode == 0 and p.stdout:
                    arr = json.loads(p.stdout.decode("utf-8", "replace"))
                    if arr and isinstance(arr, list):
                        syms = arr[0].get("Symbol") or []
                        if syms:
                            s0 = syms[0]
                            fn = s0.get("FunctionName") or ""
                            sa = s0.get("StartAddress") or ""
                            fname = s0.get("FileName") or ""
                            line = int(s0.get("Line") or 0)
                            if fn and fn not in ("??", "_mh_execute_header", "__mh_execute_header",
                                                 "_mh_dylib_header", "__mh_dylib_header"):
                                off = 0
                                if sa:
                                    try:
                                        off = static_addr - int(sa, 16)
                                    except ValueError:
                                        off = 0
                                if 0 <= off < maxdelta:
                                    fl = ("%s:%d" % (os.path.basename(fname), line)) if (fname and line > 0) else None
                                    # Prefix '_' to keep Mach-O symbol convention consistent with nm/ipsw
                                    if not fn.startswith("_") and not fn.startswith("$"):
                                        fn_norm = "_" + fn
                                    else:
                                        fn_norm = fn
                                    res = (fn_norm, off, fl)
            except (OSError, subprocess.SubprocessError, ValueError, KeyError):
                pass

        if res[0] is None:
            nm, off = self.nearest_nm(path, static_addr, maxdelta)
            if nm:
                res = (nm, off, None)

        self.sym_mem[ckey] = res
        return res

    # Keep Hunt compatibility helper
    def nearest(self, path, addr, maxdelta):
        nm, off, _fl = self.symbolize_macho(path, addr, maxdelta)
        return nm, off

    def _query_one_dsc(self, addr):
        """Invoke `ipsw dyld a2s` WITHOUT --cache (hard project rule)."""
        k = "0x%x" % addr
        ipsw = tool("ipsw")
        if ipsw and self.dsc_path and os.path.exists(self.dsc_path):
            try:
                p = subprocess.run(
                    [ipsw, "dyld", "a2s", "--no-color", self.dsc_path, k],
                    stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                    timeout=180, env=dict(os.environ, NO_COLOR="1"),
                )
                out = re.sub(r"\x1b\[[0-9;]*m", "", p.stdout.decode("utf-8", "replace"))
                dm = re.search(r"dylib=(\S+)", out)
                if not dm:
                    dm = re.search(r">\s+(/\S+)", out)
                sm = re.search(r"^0x[0-9a-fA-F]+:\s+(.+?)\s*$", out, re.M)
                if dm or sm:
                    dylib = os.path.basename(dm.group(1)) if dm else "dsc"
                    sym, off = (sm.group(1), 0) if sm else ("?", 0)
                    om = re.match(r"(.+?)\s*\+\s*(\d+)$", sym)
                    if om:
                        sym, off = om.group(1), int(om.group(2))
                    if sym.startswith("0x") or sym == "?":
                        sym = None
                    return k, {"module": dylib, "sym": sym, "off": off}
            except (OSError, subprocess.SubprocessError):
                pass
        return k, {"module": "dsc", "sym": None, "off": addr - DSC_LO}

    def dsc_batch(self, addrs):
        """Batch-resolve any uncached DSC addresses with bounded parallelism."""
        missing = sorted({strip_pac(a) for a in addrs
                          if DSC_LO <= strip_pac(a) < DSC_HI and ("0x%x" % strip_pac(a)) not in self.cache["dsc"]})
        if not missing:
            return
        if self.jobs <= 1 or len(missing) == 1:
            for a in missing:
                k, res = self._query_one_dsc(a)
                self.cache["dsc"][k] = res
                self.dirty = True
        else:
            with concurrent.futures.ThreadPoolExecutor(max_workers=self.jobs) as ex:
                for k, res in ex.map(self._query_one_dsc, missing):
                    self.cache["dsc"][k] = res
                    self.dirty = True
        self.save()

    def dsc(self, addr):
        a = strip_pac(addr)
        k = "0x%x" % a
        if k not in self.cache["dsc"]:
            self.dsc_batch([a])
        return self.cache["dsc"][k]

    def local_candidates(self, dpath):
        """Map a device path (.../<X>.app/<rel>) -> [(rel, local_file)]."""
        m = re.search(r"([^/]+\.app)/(.+)$", dpath)
        if not m:
            return []
        appdir, rel = m.group(1), m.group(2)
        out = []
        for ldir in self.local_apps.get(appdir, []):
            lp = os.path.join(ldir, rel)
            if os.path.exists(lp):
                out.append((rel, lp))
        return out

    def main_exe_candidates(self, app_hint):
        """Find local main Mach-O executable for an app name like 'aidoku' or 'bundle-speedtest'."""
        norm = normalize_app_name(app_hint)
        bundles = list(APP_ALIASES.get(norm, []))
        # Also match case-insensitively against discovered .app names
        for bname in self.local_apps:
            if bname[:-4].lower() == norm and bname not in bundles:
                bundles.append(bname)
        out = []
        for bname in bundles:
            for ldir in self.local_apps.get(bname, []):
                # Executable usually has the same basename as the .app (or CFBundleExecutable)
                exe_name = bname[:-4]
                cand = os.path.join(ldir, exe_name)
                if os.path.isfile(cand):
                    out.append((bname + "/" + exe_name, cand))
                    continue
                plist = os.path.join(ldir, "Info.plist")
                if os.path.isfile(plist):
                    try:
                        with open(plist, "rb") as fh:
                            raw = fh.read()
                        m = re.search(rb"<key>CFBundleExecutable</key>\s*<string>([^<]+)</string>", raw)
                        if m:
                            en = m.group(1).decode("utf-8", "replace")
                            cand2 = os.path.join(ldir, en)
                            if os.path.isfile(cand2):
                                out.append((bname + "/" + en, cand2))
                    except OSError:
                        pass
        return out

    def image_map_dyld(self, dyld_entries):
        """[dyld] image base=... end=... slide=... path=... entries -> image list."""
        imgs = []
        have = set()
        for ent in dyld_entries:
            path = ent["path"]
            base = ent["base"]
            end = ent.get("end")
            slide = ent.get("slide")
            # libsystem_kernel.dylib handled separately (or added with explicit lsk path)
            if os.path.basename(path) == "libsystem_kernel.dylib" or base == LSK_BASE:
                continue
            dk = devkey(path)
            if dk in have:
                continue
            best = None
            for rel, lp in self.local_candidates(path):
                info = self.macho_info(lp)
                if not info:
                    continue
                best = (rel, lp, info)
                break
            if best:
                rel, lp, info = best
                sl = slide if slide is not None else (base - info["start"])
                lo = base
                hi = end if (end and end > base) else (info["end"] + sl)
                imgs.append({
                    "name": os.path.basename(rel), "local": lp, "slide": sl,
                    "lo": lo, "hi": hi, "text": info["start"], "via": "dyld", "dev": dk,
                })
                have.add(dk)
            elif end and end > base:
                imgs.append({
                    "name": os.path.basename(path), "local": None, "slide": 0,
                    "lo": base, "hi": end, "text": base, "via": "dyld", "dev": dk,
                })
                have.add(dk)
        return imgs

    def image_map_maps(self, maps_text):
        """/proc/<pid>/maps lines of app images -> list of image records."""
        text = {}
        for ln in maps_text.splitlines():
            s = ln.split(None, 5)
            if len(s) < 6 or ".app/" not in s[5] or "x" not in s[1]:
                continue
            try:
                lo, hi = (int(x, 16) for x in s[0].split("-"))
                off = int(s[2], 16)
            except ValueError:
                continue
            path = s[5].strip()
            if path not in text or off < text[path][2]:
                text[path] = (lo, hi, off)
        imgs = []
        for path, (lo, hi, _off) in sorted(text.items()):
            best = None
            for rel, lp in self.local_candidates(path):
                info = self.macho_info(lp)
                if not info:
                    continue
                ts = info.get("text_size")
                err = abs((hi - lo) - ts) if ts else 1 << 40
                if best is None or err < best[0]:
                    best = (err, rel, lp, info)
            if best is None:
                continue
            _err, rel, lp, info = best
            slide = lo - info["start"]
            imgs.append({
                "name": os.path.basename(rel), "local": lp, "slide": slide,
                "lo": info["start"] + slide, "hi": info["end"] + slide,
                "text": info["start"], "via": "maps", "dev": devkey(path),
            })
        return imgs

    def trustd_image(self):
        cand = os.path.join(self.vendor_root, "trust-launch-23G90", "usr", "libexec", "trustd")
        if os.path.isfile(cand):
            info = self.macho_info(cand)
            if info:
                return [{
                    "name": "trustd", "local": cand, "slide": 0,
                    "lo": info["start"], "hi": info["end"],
                    "text": info["start"], "via": "trustd-slide0", "dev": "usr/libexec/trustd",
                }]
        return [{
            "name": "trustd", "local": None, "slide": 0,
            "lo": 0x100000000, "hi": 0x101000000,
            "text": 0x100000000, "via": "trustd-slide0", "dev": "usr/libexec/trustd",
        }]

    def image_map(self, tlv_entries=(), maps_text="", dyld_entries=(), app_hint=None):
        """Combine [dyld] image lines, /proc/<pid>/maps, [tlv] anchors, and slide-0 main exe fallback."""
        imgs = self.image_map_dyld(dyld_entries) if dyld_entries else []
        have = {im["dev"] for im in imgs}

        if maps_text:
            for im in self.image_map_maps(maps_text):
                if im["dev"] not in have:
                    imgs.append(im)
                    have.add(im["dev"])

        for dpath, tpl in tlv_entries:
            dk = devkey(dpath)
            if dk in have:
                continue
            for rel, lp in self.local_candidates(dpath):
                info = self.macho_info(lp)
                if not info:
                    continue
                st = info["sects"].get("__thread_data", info["sects"].get("__thread_bss"))
                if st is None:
                    continue
                slide = tpl - st
                if slide % 0x4000:
                    continue
                imgs.append({
                    "name": os.path.basename(rel), "local": lp, "slide": slide,
                    "lo": info["start"] + slide, "hi": info["end"] + slide,
                    "text": info["start"], "via": "tlv", "dev": dk,
                })
                have.add(dk)
                break

        # Fallback: ioswine-loader maps the main executable at slide=0 (0x100000000).
        if app_hint:
            for rel, lp in self.main_exe_candidates(app_hint):
                dk = devkey(rel)
                if dk in have:
                    break
                info = self.macho_info(lp)
                if not info:
                    continue
                imgs.append({
                    "name": os.path.basename(rel), "local": lp, "slide": 0,
                    "lo": info["start"], "hi": info["end"],
                    "text": info["start"], "via": "main-slide0", "dev": dk,
                })
                have.add(dk)
                break

        return imgs

    def symbolize(self, addr, images, lsk_path=None, inline_hint=None):
        """Return (display_string, signature_token)."""
        a = strip_pac(addr)
        if DSC_LO <= a < DSC_HI:
            r = self.dsc(a)
            if r["sym"]:
                return "%s!%s+%d" % (r["module"], r["sym"], r["off"]), "%s!%s" % (r["module"], r["sym"])
            return "%s+0x%x" % (r["module"], r["off"]), "%s+0x%x" % (r["module"], r["off"])

        lp_lsk = lsk_path or self.lsk_path
        lsk_end = self._compute_lsk_end(lp_lsk) if lp_lsk != self.lsk_path else self.lsk_end
        if LSK_BASE <= a < lsk_end:
            if lp_lsk and os.path.exists(lp_lsk):
                name, d, fl = self.symbolize_macho(lp_lsk, a - LSK_BASE, 0x10000)
                if name:
                    disp = "lsk!%s+0x%x" % (name, d)
                    if fl:
                        disp += " (%s)" % fl
                    return disp, "lsk!%s" % name
            return "lsk+0x%x" % (a - LSK_BASE), "lsk+0x%x" % (a - LSK_BASE)

        for im in images:
            if im["lo"] <= a < im["hi"]:
                static = a - im["slide"]
                off = static - im["text"]
                if im.get("local"):
                    name, d, fl = self.symbolize_macho(im["local"], static, 0x4000)
                    if name:
                        disp = "%s!%s+0x%x" % (im["name"], name, d)
                        if fl:
                            disp += " (%s)" % fl
                        return disp, "%s!%s" % (im["name"], name)
                return "%s+0x%x" % (im["name"], off), "%s+0x%x" % (im["name"], off)

        if inline_hint:
            iname, ibase, ioff = inline_hint
            return "%s+0x%x" % (iname, ioff), "%s+0x%x" % (iname, ioff)

        if 0x310000000 <= a < 0x400000000:
            return "framework?0x%x" % a, "framework?0x%x" % a

        if 0x7000000000 <= a < 0x7002000000:
            return "ioswine-loader+0x%x" % (a - 0x7000000000), "ioswine-loader+0x%x" % (a - 0x7000000000)

        return "?0x%x" % a, "?0x%x" % a


# --------------------------------------------------------------------------------------------
# Log parsing ([lsk CRASH], [lsk frame], SIGQUIT [lsk DUMP], [dyld] image, [tlv])
# --------------------------------------------------------------------------------------------
RE_START = re.compile(r"=== ioswine launch start=(\d+)(?:\s+app=(\S+))?")
RE_EXIT = re.compile(r"=== ioswine launch exit=(\d+)(?:\s+duration=(\S+))?")
RE_CAND = re.compile(r"\bcandidate=([0-9a-f]{8,64})\b")
RE_LSK_BANNER = re.compile(r"\[lsk\] (ioswine-\S+(?:\s+\S+)?)")
RE_DYLD_IMG = re.compile(
    r"\[dyld\] image base=(0x[0-9a-fA-F]+)(?:\s+end=(0x[0-9a-fA-F]+))?(?:\s+slide=(0x[0-9a-fA-F]+))?\s+path=(\S+)"
)
RE_TLV = re.compile(r"\[tlv\] (\S+): \d+ descriptors, template (0x[0-9a-fA-F]+)")
RE_CRASH = re.compile(
    r"\[lsk CRASH\] sig=(0x[0-9a-fA-F]+) pc=(0x[0-9a-fA-F]+) lr=(0x[0-9a-fA-F]+)"
    r"(?:.*?tid=(0x[0-9a-fA-F]+))?.*?fault=(0x[0-9a-fA-F]+)"
)
RE_INLINE_IMG = re.compile(r"\(([^()\s]+)\s+base=(0x[0-9a-fA-F]+)\s+\+(0x[0-9a-fA-F]+)\)")
RE_FRAME = re.compile(r"^\s*\[lsk frame\] lr=(0x[0-9a-fA-F]+)(?:\s+fp=(0x[0-9a-fA-F]+))?(.*)$")
RE_PC_LINE = re.compile(r"^\s*\[lsk PC\]\s+(0x[0-9a-fA-F]+)(.*)$")
RE_LR_LINE = re.compile(r"^\s*\[lsk LR\]\s+(0x[0-9a-fA-F]+)(.*)$")
RE_TRAP = re.compile(r"\[lsk TRAP msg\] (.*)")
RE_DISPATCH = re.compile(r"\[libdispatch crash\] (.*)")
RE_QLABEL = re.compile(r"\[queue label\] (.*)")
RE_EXC = re.compile(r"\*\*\* Terminating app due to uncaught exception '([^']*)', reason: '(.*?)'?\s*$")
RE_DUMP = re.compile(
    r"\[lsk DUMP\] tid=(0x[0-9a-fA-F]+) tsd3=(0x[0-9a-fA-F]+)\s+pc=(0x[0-9a-fA-F]+)\s+lr=(0x[0-9a-fA-F]+)(.*)$"
)
RE_DUMP_LR = re.compile(r"^\s+lr=(0x[0-9a-fA-F]+)(.*)$")
RE_HEX16 = re.compile(r"0x[0-9a-fA-F]{16}")


def _parse_inline_img(tail):
    if not tail:
        return None
    m = RE_INLINE_IMG.search(tail)
    if not m:
        return None
    return (m.group(1), int(m.group(2), 16), int(m.group(3), 16))


def _parse_interleaved_crash(lines, start_idx):
    """Best-effort recovery for legacy multi-thread interleaved [lsk CRASH] blocks."""
    # Gather the interleaved block up to [lsk HOOKS] or next non-[lsk] run footer.
    end_idx = min(len(lines), start_idx + 120)
    block_lines = []
    for k in range(start_idx, end_idx):
        ln = lines[k]
        if k > start_idx and (ln.startswith("=== ioswine") or ln.startswith("[iwm-prof]")):
            end_idx = k
            break
        block_lines.append(ln)
    blob = "\n".join(block_lines)

    # Extract first signal, pc, lr, fault appearing after their labels (even when concatenated).
    def find_after(label, default=0, min_val=0):
        idx = blob.find(label)
        if idx < 0:
            return default
        for m in RE_HEX16.finditer(blob, idx + len(label), idx + len(label) + 180):
            v = int(m.group(0), 16)
            if v >= min_val:
                return v
        return default

    sig_v = find_after("sig=", 0, min_val=1)
    pc_v = find_after("pc=", 0, min_val=0x10000)
    lr_v = find_after("lr=", 0, min_val=0x10000)
    fault_v = find_after("fault=", 0)
    tid_v = find_after("tid=", 0)

    # Recover plausible code LRs from interleaved [lsk frame] lines.
    frames = []
    frame_start = blob.find("[lsk frame]")
    if frame_start >= 0:
        for hx in RE_HEX16.findall(blob[frame_start:]):
            v = int(hx, 16)
            sv = strip_pac(v)
            if (0x100000000 <= sv < 0x400000000) and sv not in frames:
                frames.append(sv)
            if len(frames) >= 16:
                break

    if pc_v == 0 and not frames:
        return None, start_idx + 1

    c = {
        "sig": "0x%016x" % sig_v,
        "pc": pc_v,
        "lr": lr_v,
        "tid": tid_v,
        "fault": fault_v,
        "frames": frames,
        "frame_hints": [None] * len(frames),
        "pc_hint": None,
        "lr_hint": None,
        "trap": None,
        "dispatch_msg": None,
        "queue_label": None,
        "exception": None,
        "interleaved": True,
        "line": start_idx,
        "excerpt": "\n".join(lines[max(0, start_idx - 2):min(len(lines), start_idx + 10)]),
    }
    return c, end_idx


def parse_log(text, path=None):
    """Parse load metadata, crashes, SIGQUIT dumps, and exceptions from a guest log."""
    lines = text.splitlines()
    meta = {
        "path": path,
        "start_ts": None,
        "app": None,
        "candidate": None,
        "lsk_banner": None,
        "exit_code": None,
        "duration": None,
    }
    dyld_images = []
    tlv_entries = []
    crashes = []
    dumps = []
    exceptions = []  # (line_idx, name, reason)
    trustd_start_line = None

    for idx, ln in enumerate(lines):
        if trustd_start_line is None and ("trust-broker: app pid=" in ln or "[trust-launch] declare:" in ln):
            trustd_start_line = idx
        if meta["start_ts"] is None:
            ms = RE_START.search(ln)
            if ms:
                meta["start_ts"] = int(ms.group(1))
                if ms.group(2):
                    meta["app"] = ms.group(2)
        if meta["candidate"] is None:
            mc = RE_CAND.search(ln)
            if mc:
                meta["candidate"] = mc.group(1)
        if meta["lsk_banner"] is None:
            mb = RE_LSK_BANNER.search(ln)
            if mb:
                meta["lsk_banner"] = mb.group(1)
        me = RE_EXIT.search(ln)
        if me:
            meta["exit_code"] = int(me.group(1))
            meta["duration"] = me.group(2)

        di = RE_DYLD_IMG.search(ln)
        if di:
            dyld_images.append({
                "base": int(di.group(1), 16),
                "end": int(di.group(2), 16) if di.group(2) else None,
                "slide": int(di.group(3), 16) if di.group(3) else None,
                "path": di.group(4),
            })
            if not meta["app"]:
                am = re.search(r"([^/]+)\.app/", di.group(4))
                if am:
                    meta["app"] = am.group(1).lower()

        tl = RE_TLV.search(ln)
        if tl:
            tlv_entries.append((tl.group(1), int(tl.group(2), 16)))
            if not meta["app"]:
                am = re.search(r"([^/]+)\.app/", tl.group(1))
                if am:
                    meta["app"] = am.group(1).lower()

        ex = RE_EXC.search(ln)
        if ex:
            exceptions.append((idx, ex.group(1), ex.group(2)))

    if not meta["app"] and path:
        base = os.path.basename(path).lower()
        for alias in APP_ALIASES:
            if alias in base:
                meta["app"] = alias
                break

    i = 0
    n = len(lines)
    while i < n:
        ln = lines[i]
        if "[lsk CRASH]" in ln:
            m = RE_CRASH.search(ln)
            if not m:
                c, next_i = _parse_interleaved_crash(lines, i)
                if c:
                    c["process"] = "trustd" if (trustd_start_line is not None and i >= trustd_start_line) else "app"
                    crashes.append(c)
                i = next_i
                continue

            c = {
                "sig": m.group(1),
                "pc": int(m.group(2), 16),
                "lr": int(m.group(3), 16),
                "tid": int(m.group(4), 16) if m.group(4) else 0,
                "fault": int(m.group(5), 16),
                "frames": [],
                "frame_hints": [],
                "pc_hint": None,
                "lr_hint": None,
                "trap": None,
                "dispatch_msg": None,
                "queue_label": None,
                "exception": None,
                "interleaved": False,
                "process": "trustd" if (trustd_start_line is not None and i >= trustd_start_line) else "app",
                "line": i,
            }
            j = i + 1
            while j < n and j < i + 100:
                lj = lines[j]
                if "[lsk CRASH]" in lj or "[lsk DUMP]" in lj or lj.startswith("=== ioswine"):
                    break
                pm = RE_PC_LINE.match(lj)
                if pm:
                    c["pc_hint"] = _parse_inline_img(pm.group(2))
                    j += 1
                    continue
                lm = RE_LR_LINE.match(lj)
                if lm:
                    c["lr_hint"] = _parse_inline_img(lm.group(2))
                    j += 1
                    continue
                fm = RE_FRAME.match(lj)
                if fm:
                    if len(c["frames"]) < 32:
                        c["frames"].append(int(fm.group(1), 16))
                        c["frame_hints"].append(_parse_inline_img(fm.group(3)))
                    j += 1
                    continue
                tm = RE_TRAP.search(lj)
                if tm and not c["trap"]:
                    c["trap"] = tm.group(1).strip()
                dm = RE_DISPATCH.search(lj)
                if dm and not c["dispatch_msg"]:
                    c["dispatch_msg"] = dm.group(1).strip()
                qm = RE_QLABEL.search(lj)
                if qm and not c["queue_label"]:
                    c["queue_label"] = qm.group(1).strip()
                if c["frames"] and not lj.lstrip().startswith("[lsk") and "[libdispatch" not in lj and "[queue label]" not in lj:
                    break
                j += 1

            # Check up to 20 lines past frames for TRAP/dispatch messages.
            for k in range(j, min(n, j + 20)):
                lk = lines[k]
                if "[lsk CRASH]" in lk or lk.startswith("=== ioswine"):
                    break
                tm = RE_TRAP.search(lk)
                if tm and not c["trap"]:
                    c["trap"] = tm.group(1).strip()
                dm = RE_DISPATCH.search(lk)
                if dm and not c["dispatch_msg"]:
                    c["dispatch_msg"] = dm.group(1).strip()

            # Attach preceding uncaught exception within 80 lines if any.
            for ex_idx, ex_name, ex_reason in reversed(exceptions):
                if 0 <= i - ex_idx <= 80:
                    c["exception"] = "%s: %s" % (ex_name, ex_reason)
                    break

            c["excerpt"] = "\n".join(lines[max(0, i - 3):min(n, i + 12)])
            crashes.append(c)
            i = max(i + 1, j)
            continue

        dm = RE_DUMP.search(ln)
        if dm:
            d = {
                "tid": int(dm.group(1), 16),
                "tsd3": int(dm.group(2), 16),
                "pc": int(dm.group(3), 16),
                "lr": int(dm.group(4), 16),
                "pc_hint": _parse_inline_img(dm.group(5)),
                "frames": [],
                "frame_hints": [],
                "line": i,
            }
            j = i + 1
            while j < n and j < i + 40:
                lm = RE_DUMP_LR.match(lines[j])
                if not lm:
                    break
                d["frames"].append(int(lm.group(1), 16))
                d["frame_hints"].append(_parse_inline_img(lm.group(2)))
                j += 1
            dumps.append(d)
            i = j
            continue

        i += 1

    return {
        "meta": meta,
        "dyld_images": dyld_images,
        "tlv_entries": tlv_entries,
        "crashes": crashes,
        "dumps": dumps,
        "exceptions": [{"line": idx, "name": nm, "reason": rs} for idx, nm, rs in exceptions],
    }


# --------------------------------------------------------------------------------------------
# High-level symbolication + signature extraction
# --------------------------------------------------------------------------------------------
WRAPPER_SYMS = {
    "libsystem_c.dylib!___abort",
    "libsystem_c.dylib!_abort",
    "libsystem_kernel.dylib!___pthread_kill",
    "libsystem_pthread.dylib!_pthread_kill",
    "libsystem_c.dylib!_raise",
    "libc++abi.dylib!_abort_message",
    "libc++abi.dylib!__ZSt9terminatev",
    "libobjc.A.dylib!_objc_terminate()",
    "libobjc.A.dylib!__ZL15_objc_terminatev",
}


def _crash_frame_list(c):
    """Ordered [(label, addr, hint)] for a crash record."""
    out = [("pc", c["pc"], c.get("pc_hint"))]
    if c["lr"] and strip_pac(c["lr"]) != strip_pac(c["pc"]):
        out.append(("lr", c["lr"], c.get("lr_hint")))
    for k, f in enumerate(c["frames"]):
        if f == 0:
            continue
        hint = c["frame_hints"][k] if k < len(c.get("frame_hints", [])) else None
        out.append(("f%d" % k, f, hint))
    return out


def compute_signature(sym_crash):
    """Build a stable deduplication key (top frames) for a symbolicated crash."""
    sn = sig_name(sym_crash["sig"])
    toks = [fr["token"] for fr in sym_crash["sym_frames"]]
    # Collapse adjacent duplicates and pick top 3 meaningful frames.
    dedup = []
    for t in toks:
        if not dedup or dedup[-1] != t:
            dedup.append(t)
    # If the top frame is an abort wrapper, include up to 4 frames so distinct callers split cleanly.
    limit = 4 if (dedup and dedup[0] in WRAPPER_SYMS) else 3
    key_frames = dedup[:limit]
    return "%s | %s" % (sn, " <- ".join(key_frames) if key_frames else "?")


def collect_dsc_addrs(parsed, include_dumps=True):
    addrs = []
    for c in parsed["crashes"]:
        addrs.append(c["pc"])
        addrs.append(c["lr"])
        addrs.extend(c["frames"])
    if include_dumps:
        for d in parsed["dumps"]:
            addrs.append(d["pc"])
            addrs.append(d["lr"])
            addrs.extend(d["frames"])
    return [a for a in addrs if DSC_LO <= strip_pac(a) < DSC_HI]


def symbolize_parsed(parsed, sym, maps_text="", include_dumps=True, prebatched=False):
    """Symbolicate all crashes and (optionally) dumps in an already-parsed log."""
    meta = parsed["meta"]
    images = sym.image_map(
        parsed["tlv_entries"],
        maps_text=maps_text,
        dyld_entries=parsed["dyld_images"],
        app_hint=meta.get("app"),
    )
    lsk_path = sym.lsk_for_candidate(meta.get("candidate"))

    if not prebatched:
        sym.dsc_batch(collect_dsc_addrs(parsed, include_dumps=include_dumps))

    sym_crashes = []
    trustd_imgs = None
    for c in parsed["crashes"]:
        if c.get("process") == "trustd":
            if trustd_imgs is None:
                trustd_imgs = sym.trustd_image()
            c_images = trustd_imgs
        else:
            c_images = images
        flist = _crash_frame_list(c)
        raw_disp, toks, addrs = [], [], []
        for lbl, addr, hint in flist:
            disp, tok = sym.symbolize(addr, c_images, lsk_path=lsk_path, inline_hint=hint)
            raw_disp.append(disp)
            toks.append(tok)
            addrs.append((lbl, addr))
        dem = demangle(raw_disp)
        dem_toks = demangle(toks)
        sym_frames = []
        for (lbl, addr), d, t in zip(addrs, dem, dem_toks):
            sym_frames.append({"slot": lbl, "addr": "0x%x" % addr, "display": d, "token": t})
        sc = dict(c)
        sc["sig_name"] = sig_name(c["sig"])
        sc["sym_frames"] = sym_frames
        sc["signature"] = compute_signature(sc)
        sym_crashes.append(sc)

    sym_dumps = []
    if include_dumps:
        for d in parsed["dumps"]:
            flist = [("pc", d["pc"], d.get("pc_hint"))]
            if d["lr"] and strip_pac(d["lr"]) != strip_pac(d["pc"]):
                flist.append(("lr", d["lr"], None))
            for k, f in enumerate(d["frames"]):
                if f == 0:
                    continue
                hint = d["frame_hints"][k] if k < len(d.get("frame_hints", [])) else None
                flist.append(("f%d" % k, f, hint))
            raw_disp, toks, addrs = [], [], []
            for lbl, addr, hint in flist:
                disp, tok = sym.symbolize(addr, images, lsk_path=lsk_path, inline_hint=hint)
                raw_disp.append(disp)
                toks.append(tok)
                addrs.append((lbl, addr))
            dem = demangle(raw_disp)
            sym_frames = [
                {"slot": lbl, "addr": "0x%x" % addr, "display": disp}
                for (lbl, addr), disp in zip(addrs, dem)
            ]
            sd = dict(d)
            sd["sym_frames"] = sym_frames
            sym_dumps.append(sd)

    return {
        "meta": dict(meta, build_label=sym.build_label(meta.get("candidate"))),
        "images": [{"name": im["name"], "lo": "0x%x" % im["lo"], "hi": "0x%x" % im["hi"], "via": im["via"]}
                   for im in images],
        "crashes": sym_crashes,
        "dumps": sym_dumps,
        "exceptions": parsed["exceptions"],
    }


def symbolize_log(text, sym=None, maps_text="", include_dumps=True, path=None):
    own = sym is None
    if sym is None:
        sym = Symbolizer()
    parsed = parse_log(text, path=path)
    res = symbolize_parsed(parsed, sym, maps_text=maps_text, include_dumps=include_dumps)
    if own:
        sym.save()
    return res


def format_log_report(res, include_dumps=True):
    """Render a readable text backtrace report for one run log."""
    L = []
    m = res["meta"]
    ts_str = ""
    if m.get("start_ts"):
        ts_str = datetime.datetime.fromtimestamp(m["start_ts"]).strftime("%Y-%m-%d %H:%M:%S")
    header = "=== %s | app=%s | build=%s" % (
        os.path.basename(m["path"]) if m.get("path") else "<stdin>",
        m.get("app") or "unknown",
        m.get("build_label") or "?",
    )
    if ts_str:
        header += " | " + ts_str
    if m.get("exit_code") is not None:
        header += " | exit=%d" % m["exit_code"]
    header += " ==="
    L.append(header)

    if res["images"]:
        L.append("images (%d): %s" % (
            len(res["images"]),
            ", ".join("%s[%s..%s](%s)" % (im["name"], im["lo"], im["hi"], im["via"]) for im in res["images"][:8]),
        ))

    if not res["crashes"] and (not include_dumps or not res["dumps"]):
        L.append("(no [lsk CRASH] or [lsk DUMP] entries found)")
        return "\n".join(L) + "\n"

    for idx, c in enumerate(res["crashes"], 1):
        tag = ""
        if c.get("process") == "trustd":
            tag += " [trustd]"
        if c.get("interleaved"):
            tag += " [INTERLEAVED]"
        L.append("")
        L.append("--- CRASH #%d: %s (tid=0x%x fault=0x%x line=%d)%s ---" % (
            idx, c["sig_name"], c["tid"], c["fault"], c["line"] + 1, tag,
        ))
        L.append("signature: %s" % c["signature"])
        if c.get("exception"):
            L.append("exception: %s" % c["exception"])
        if c.get("trap"):
            L.append("trap: %s" % c["trap"])
        if c.get("dispatch_msg"):
            L.append("libdispatch: %s" % c["dispatch_msg"])
        if c.get("queue_label"):
            L.append("queue: %s" % c["queue_label"])
        for n, fr in enumerate(c["sym_frames"]):
            L.append("  #%-2d %-4s %-14s %s" % (n, fr["slot"], fr["addr"], fr["display"]))

    if include_dumps and res["dumps"]:
        L.append("")
        L.append("=== SIGQUIT thread dumps (%d threads) ===" % len(res["dumps"]))
        for d in res["dumps"]:
            L.append("  thread tid=0x%x tsd3=0x%x (line=%d):" % (d["tid"], d["tsd3"], d["line"] + 1))
            for n, fr in enumerate(d["sym_frames"]):
                L.append("    #%-2d %-4s %-14s %s" % (n, fr["slot"], fr["addr"], fr["display"]))

    return "\n".join(L) + "\n"


# --------------------------------------------------------------------------------------------
# Crash index generator (build/crash-index.md)
# --------------------------------------------------------------------------------------------
def build_crash_index(log_paths, sym, out_md=None):
    """Scan all logs, batch-symbolicate DSC addrs once, deduplicate signatures, write markdown."""
    parsed_logs = []
    all_dsc = []
    for p in sorted(log_paths):
        try:
            with open(p, "rb") as fh:
                text = fh.read().decode("utf-8", "replace")
        except OSError:
            continue
        if "[lsk CRASH]" not in text:
            continue
        parsed = parse_log(text, path=p)
        if not parsed["crashes"]:
            continue
        parsed_logs.append(parsed)
        all_dsc.extend(collect_dsc_addrs(parsed, include_dumps=False))

    # Single batch across ALL logs!
    sym.dsc_batch(all_dsc)

    groups = {}
    total_crashes = 0
    for parsed in parsed_logs:
        res = symbolize_parsed(parsed, sym, include_dumps=False, prebatched=True)
        m = res["meta"]
        app = m.get("app") or "unknown"
        ts = m.get("start_ts") or 0
        if not ts and m.get("path"):
            try:
                ts = int(os.path.getmtime(m["path"]))
            except OSError:
                ts = 0
        build_lbl = m.get("build_label") or "?"
        ts_day = datetime.datetime.fromtimestamp(ts).strftime("%Y-%m-%d") if ts else "?"
        build_seen = "%s (%s)" % (build_lbl, ts_day)
        log_name = os.path.basename(m["path"]) if m.get("path") else "?"

        for c in res["crashes"]:
            total_crashes += 1
            sig = c["signature"]
            g = groups.get(sig)
            if g is None:
                g = groups[sig] = {
                    "signature": sig,
                    "sig_name": c["sig_name"],
                    "count": 0,
                    "runs": [],
                    "apps": {},
                    "last_ts": -1,
                    "last_build": build_seen,
                    "last_log": log_name,
                    "sample": c,
                    "traps": [],
                    "exceptions": [],
                    "dispatch_msgs": [],
                }
            g["count"] += 1
            g["apps"][app] = g["apps"].get(app, 0) + 1
            if log_name not in g["runs"]:
                g["runs"].append(log_name)
            if ts >= g["last_ts"]:
                g["last_ts"] = ts
                g["last_build"] = build_seen
                g["last_log"] = log_name
                # Prefer a non-interleaved sample with deeper frames when available.
                if (g["sample"].get("interleaved") and not c.get("interleaved")) or \
                        len(c["sym_frames"]) > len(g["sample"]["sym_frames"]):
                    g["sample"] = c
            if c.get("trap") and c["trap"] not in g["traps"] and len(g["traps"]) < 3:
                g["traps"].append(c["trap"])
            if c.get("exception") and c["exception"] not in g["exceptions"] and len(g["exceptions"]) < 3:
                g["exceptions"].append(c["exception"])
            if c.get("dispatch_msg") and c["dispatch_msg"] not in g["dispatch_msgs"] and len(g["dispatch_msgs"]) < 3:
                g["dispatch_msgs"].append(c["dispatch_msg"])

    ranked = sorted(groups.values(), key=lambda g: (-g["count"], -len(g["apps"]), -g["last_ts"], g["signature"]))

    L = [
        "# ioswine Crash Index",
        "",
        "- logs scanned: %d" % len(log_paths),
        "- crash logs: %d" % len(parsed_logs),
        "- crash records: %d" % total_crashes,
        "- distinct crash signatures: %d" % len(ranked),
        "- generated: %s" % datetime.datetime.now().strftime("%Y-%m-%d %H:%M:%S"),
        "",
        "## Summary (distinct signatures x apps x last seen build)",
        "",
        "| # | runs | sig | apps | last seen build | top frames |",
        "|---:|---:|---|---|---|---|",
    ]
    for idx, g in enumerate(ranked, 1):
        apps_s = ", ".join("%s(%d)" % (a, n) for a, n in sorted(g["apps"].items(), key=lambda x: (-x[1], x[0])))
        top_s = g["signature"].split(" | ", 1)[-1].replace("|", "\\|")
        if len(top_s) > 130:
            top_s = top_s[:127] + "..."
        L.append("| %d | %d | %s | %s | %s | `%s` |" % (
            idx, g["count"], g["sig_name"], apps_s, g["last_build"], top_s,
        ))

    L += ["", "## Detailed symbolicated stacks", ""]
    for idx, g in enumerate(ranked, 1):
        apps_s = ", ".join("%s (%d)" % (a, n) for a, n in sorted(g["apps"].items(), key=lambda x: (-x[1], x[0])))
        L.append("### %d. %s" % (idx, g["signature"]))
        L.append("")
        L.append("- **Occurrences:** %d across %d run(s)" % (g["count"], len(g["runs"])))
        L.append("- **Apps:** %s" % apps_s)
        L.append("- **Last seen:** %s (`%s`)" % (g["last_build"], g["last_log"]))
        if g["exceptions"]:
            L.append("- **Exception:** `%s`" % g["exceptions"][0])
        if g["traps"]:
            L.append("- **TRAP msg:** `%s`" % g["traps"][0])
        if g["dispatch_msgs"]:
            L.append("- **libdispatch:** `%s`" % g["dispatch_msgs"][0])
        if g["sample"].get("interleaved"):
            L.append("- **Note:** legacy multi-thread interleaved crash log (best-effort recovery)")
        L.append("- **Sample runs:** %s" % ", ".join("`%s`" % r for r in g["runs"][:8]))
        L.append("")
        L.append("```")
        c = g["sample"]
        L.append("sig=%s (%s) tid=0x%x fault=0x%x" % (c["sig_name"], c["sig"], c["tid"], c["fault"]))
        for n, fr in enumerate(c["sym_frames"][:18]):
            L.append("  #%-2d %-4s %-14s %s" % (n, fr["slot"], fr["addr"], fr["display"]))
        L.append("```")
        L.append("")

    md = "\n".join(L) + "\n"
    if out_md:
        parent = os.path.dirname(os.path.abspath(out_md))
        if parent:
            os.makedirs(parent, exist_ok=True)
        with open(out_md, "w", encoding="utf-8") as f:
            f.write(md)
    sym.save()
    return ranked, md


def _expand_inputs(paths):
    out = []
    for p in paths:
        if os.path.isdir(p):
            out.extend(sorted(glob.glob(os.path.join(p, "*.log"))))
        elif os.path.isfile(p):
            out.append(p)
        else:
            out.extend(sorted(glob.glob(p)))
    return out


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("inputs", nargs="+", help="Run log file(s) or directory(ies) (with --index)")
    ap.add_argument("--maps", help="Optional /proc/<pid>/maps file for single-log symbolication")
    ap.add_argument("--lsk", help="Override path to libsystem_kernel.dylib with symbols")
    ap.add_argument("--dsc", help="Override path to dyld_shared_cache_arm64e")
    ap.add_argument("--cache", help="Path to local JSON symbol cache (default: build/symcache.json)")
    ap.add_argument("--jobs", type=int, default=3, help="Concurrent ipsw a2s workers for uncached DSC addrs (default: 3)")
    ap.add_argument("--no-dumps", action="store_true", help="Skip SIGQUIT [lsk DUMP] sections")
    ap.add_argument("--json", action="store_true", help="Output JSON instead of readable text")
    ap.add_argument("--index", action="store_true", help="Build deduplicated crash index over all input logs")
    ap.add_argument("--out", help="Write index markdown to this file (used with --index)")
    args = ap.parse_args(argv)

    sym = Symbolizer(cache_path=args.cache, lsk_path=args.lsk, dsc_path=args.dsc, jobs=args.jobs)

    if args.index:
        log_paths = _expand_inputs(args.inputs)
        if not log_paths:
            sys.stderr.write("no log files matched %r\n" % (args.inputs,))
            return 1
        ranked, md = build_crash_index(log_paths, sym, out_md=args.out)
        if args.json:
            json.dump(ranked, sys.stdout, indent=1, default=str)
            sys.stdout.write("\n")
        elif args.out:
            sys.stdout.write("wrote %s (%d distinct crash signatures across %d logs)\n" % (
                args.out, len(ranked), len(log_paths),
            ))
        else:
            sys.stdout.write(md)
        return 0

    maps_text = ""
    if args.maps and os.path.exists(args.maps):
        with open(args.maps, "rb") as fh:
            maps_text = fh.read().decode("utf-8", "replace")

    results = []
    for p in _expand_inputs(args.inputs):
        with open(p, "rb") as fh:
            text = fh.read().decode("utf-8", "replace")
        res = symbolize_log(text, sym=sym, maps_text=maps_text, include_dumps=not args.no_dumps, path=p)
        results.append(res)
    sym.save()

    if args.json:
        json.dump(results[0] if len(results) == 1 else results, sys.stdout, indent=1, default=str)
        sys.stdout.write("\n")
    else:
        for res in results:
            sys.stdout.write(format_log_report(res, include_dumps=not args.no_dumps))
    return 0


if __name__ == "__main__":
    sys.exit(main())
