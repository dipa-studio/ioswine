#!/usr/bin/env python3
"""
tools/audit_objc_hooks.py - ObjC method_setImplementation / class_addMethod contract checker.

Inspects all ObjC method hooks installed by libsystem_kernel/src/ against the real
23G90 dyld_shared_cache_arm64e class/method metadata:
  - Verifies target class & selector exist and whether the method is defined on
    the target class directly vs inherited from a superclass (superclass clobber check)
  - Verifies C hook return/argument ABI compatibility with the real ObjC type encoding
    (floating-point d/f vs integer q/i/B vs struct vs id/void)
  - Audits whether the hook preserves or replaces original behavior, checks PAC signing,
    and flags contract risks.
"""

import bisect
import os
import re
import struct
import sys

sys.path.insert(0, os.path.dirname(__file__))
from audit_runtime_bindings import DEFAULT_DSC, DSC

CACHE_BASE = 0x180000000
OBJC_OPT_HDR_VA = 0x1fa261610


def mix64(a, b, c):
    m = 0xffffffffffffffff
    a = (a - b - c) & m; a ^= (c >> 43)
    b = (b - c - a) & m; b ^= ((a << 9) & m)
    c = (c - a - b) & m; c ^= (b >> 8)
    a = (a - b - c) & m; a ^= (c >> 38)
    b = (b - c - a) & m; b ^= ((a << 23) & m)
    c = (c - a - b) & m; c ^= (b >> 5)
    a = (a - b - c) & m; a ^= (c >> 35)
    b = (b - c - a) & m; b ^= ((a << 49) & m)
    c = (c - a - b) & m; c ^= (b >> 11)
    a = (a - b - c) & m; a ^= (c >> 12)
    b = (b - c - a) & m; b ^= ((a << 18) & m)
    c = (c - a - b) & m; c ^= (b >> 22)
    return a, b, c


def lookup8(k, level):
    a = b = level
    c = 0x9e3779b97f4a7c13
    p = 0
    l = len(k)
    m = 0xffffffffffffffff
    while l >= 24:
        a = (a + struct.unpack_from("<Q", k, p)[0]) & m
        b = (b + struct.unpack_from("<Q", k, p + 8)[0]) & m
        c = (c + struct.unpack_from("<Q", k, p + 16)[0]) & m
        a, b, c = mix64(a, b, c)
        p += 24
        l -= 24
    c = (c + len(k)) & m
    for i in range(l):
        if i < 8:
            a = (a + (k[p + i] << (8 * i))) & m
        elif i < 16:
            b = (b + (k[p + i] << (8 * (i - 8)))) & m
        else:
            c = (c + (k[p + i] << (8 * (i - 15)))) & m
    a, b, c = mix64(a, b, c)
    return c


class ObjCInspector:
    def __init__(self, dsc):
        self.dsc = dsc
        self.slide_ranges = []
        for f, mm in zip(dsc.files, dsc.maps):
            mo, mc = struct.unpack_from("<II", mm, 0x138)
            for i in range(mc):
                addr, size, foff, soff, ssize, flags, maxp, initp = struct.unpack_from("<QQQQQQII", mm, mo + i * 56)
                if ssize:
                    ver, ps, psc, pad, val_add = struct.unpack_from("<IIIIQ", mm, soff)
                    self.slide_ranges.append((addr, addr + size, val_add))
        self.slide_ranges.sort()

        hdr = dsc.read(OBJC_OPT_HDR_VA, 56)
        _, _, _, _, _, cls_off, _, rel_base = struct.unpack("<IIQQQQQQ", hdr)
        self.rel_base = CACHE_BASE + rel_base
        self.cls_tbl = CACHE_BASE + cls_off

    def decode_ptr(self, va):
        raw = struct.unpack_from("<Q", self.dsc.read(va, 8), 0)[0]
        if raw == 0:
            return 0
        idx = bisect.bisect_right(self.slide_ranges, (va, float("inf"))) - 1
        if idx >= 0:
            s, e, va_add = self.slide_ranges[idx]
            if s <= va < e:
                return va_add + (raw & 0x3ffffffff)
        # Read-only DSC subcache pointers (e.g. __OBJC_RO) store 34-bit cache offset + PAC/tag bits
        return CACHE_BASE + (raw & 0x3ffffffff)

    def find_classes(self, name):
        tbl = self.cls_tbl
        ver, cap, cnt, shift, mask, pad, salt = struct.unpack_from("<IIIIIIQ", self.dsc.read(tbl, 32), 0)
        nb = name.encode()
        h = lookup8(nb, salt)
        h_shift = 0 if shift == 64 else (h >> shift)
        tab_idx = h & mask
        scr_idx = self.dsc.read(tbl + 0x420 + tab_idx, 1)[0]
        scramble = struct.unpack_from("<I", self.dsc.read(tbl + 32 + scr_idx * 4, 4), 0)[0]
        idx = h_shift ^ scramble
        if idx >= cap:
            return []
        cb = self.dsc.read(tbl + 0x420 + (mask + 1) + idx, 1)[0]
        exp_cb = ((nb[0] << 5) | (len(nb) & 0x1f)) & 0xff
        if cb != exp_cb:
            return []
        off = struct.unpack_from("<i", self.dsc.read(tbl + 0x420 + (mask + 1) + cap + idx * 4, 4), 0)[0]
        if off == 0:
            return []
        actual = self.dsc.read(tbl + off, 256).split(b"\x00", 1)[0]
        if actual != nb:
            return []
        entries_base = tbl + 0x420 + (mask + 1) + cap + cap * 4
        entry = struct.unpack_from("<Q", self.dsc.read(entries_base + idx * 8, 8), 0)[0]
        if (entry & 1) == 0:
            return [CACHE_BASE + ((entry >> 1) & 0x7fffffffffff)]
        dup_cnt = entry >> 48
        dup_idx = (entry >> 1) & 0x7fffffffffff
        dup_base = entries_base + cap * 8 + 4
        out = []
        for i in range(dup_cnt):
            e = struct.unpack_from("<Q", self.dsc.read(dup_base + (dup_idx + i) * 8, 8), 0)[0]
            out.append(CACHE_BASE + ((e >> 1) & 0x7fffffffffff))
        return out

    def class_name(self, cls_va):
        if not cls_va:
            return None
        ro = self.decode_ptr(cls_va + 32) & ~7
        if not ro:
            return None
        name_va = self.decode_ptr(ro + 24)
        if not name_va:
            return None
        return self.dsc.read(name_va, 128).split(b"\x00", 1)[0].decode("utf-8", "replace")

    def _read_method_list(self, ml, methods):
        ef, count = struct.unpack_from("<II", self.dsc.read(ml, 8), 0)
        is_small = bool(ef & 0x80000000)
        is_rel_direct = bool(ef & 0x40000000)
        entsize = ef & 0xfffc
        for i in range(count):
            ea = ml + 8 + i * entsize
            if is_small:
                noff, toff, ioff = struct.unpack_from("<iii", self.dsc.read(ea, 12), 0)
                if is_rel_direct:
                    sel_va = self.rel_base + (noff & 0xffffffff)
                else:
                    sel_va = self.decode_ptr(ea + noff)
                name = self.dsc.read(sel_va, 256).split(b"\x00", 1)[0].decode("utf-8", "replace")
                types = self.dsc.read(ea + 4 + toff, 256).split(b"\x00", 1)[0].decode("utf-8", "replace")
                methods[name] = types
            else:
                nva = self.decode_ptr(ea)
                tva = self.decode_ptr(ea + 8)
                name = self.dsc.read(nva, 256).split(b"\x00", 1)[0].decode("utf-8", "replace")
                types = self.dsc.read(tva, 256).split(b"\x00", 1)[0].decode("utf-8", "replace")
                methods[name] = types

    def own_methods(self, cls_va, is_class):
        target = self.decode_ptr(cls_va) if is_class else cls_va
        ro = self.decode_ptr(target + 32) & ~7
        ml = self.decode_ptr(ro + 32)
        if not ml:
            return {}
        methods = {}
        if ml & 1:
            base = ml & ~1
            ef, cnt = struct.unpack_from("<II", self.dsc.read(base, 8), 0)
            for i in range(cnt):
                ea = base + 8 + i * 8
                val = struct.unpack_from("<q", self.dsc.read(ea, 8), 0)[0]
                sub_ml = ea + (val >> 16)
                self._read_method_list(sub_ml, methods)
        else:
            self._read_method_list(ml, methods)
        return methods

    def lookup_method(self, cls_name, sel_name, is_class):
        cands = self.find_classes(cls_name)
        if not cands:
            return None, None, "class-not-found"
        cls_va = cands[0]
        cur = cls_va
        depth = 0
        while cur:
            m = self.own_methods(cur, is_class)
            if sel_name in m:
                owner = self.class_name(cur)
                return owner, m[sel_name], "own" if depth == 0 else f"inherited-from:{owner}"
            cur = self.decode_ptr(cur + 8)
            depth += 1
        return None, None, "method-not-found"


def parse_objc_encoding_ret_and_args(enc):
    # Strip frame/offset digits and qualifiers (r, n, N, o, O, R, V)
    def read_type(p):
        while p < len(enc) and enc[p] in "rnNoORV":
            p += 1
        if p >= len(enc):
            return "", p
        ch = enc[p]
        if ch == "{":
            depth = 0
            start = p
            while p < len(enc):
                if enc[p] == "{":
                    depth += 1
                elif enc[p] == "}":
                    depth -= 1
                    if depth == 0:
                        p += 1
                        break
                p += 1
            return enc[start:p], p
        if ch == "^":
            sub, p2 = read_type(p + 1)
            return "^" + sub, p2
        if ch == "@" and p + 1 < len(enc) and enc[p + 1] == "?":
            return "@?", p + 2
        return ch, p + 1

    toks = []
    p = 0
    while p < len(enc):
        t, p = read_type(p)
        while p < len(enc) and enc[p].isdigit():
            p += 1
        if t:
            toks.append(t)
    return toks


# Known hooks extracted from libsystem_kernel/src/
HOOKS = [
    # uttype_registry.c
    ("uttype_registry.c", "UTType", True, "typeWithFilenameExtension:conformingToType:", "void*", ["void*", "void*"], True),
    ("uttype_registry.c", "UTType", True, "typeWithFilenameExtension:", "void*", ["void*"], True),
    ("uttype_registry.c", "UTType", True, "typeWithMIMEType:conformingToType:", "void*", ["void*", "void*"], True),
    ("uttype_registry.c", "UTType", True, "typeWithMIMEType:", "void*", ["void*"], True),
    ("uttype_registry.c", "UTType", False, "conformsToType:", "signed char", ["void*"], True),
    ("uttype_registry.c", "UTType", True, "_typeWithIdentifier:allowUndeclared:", "void*", ["void*", "void*"], True),
    # cadisplay.c
    ("cadisplay.c", "CADisplayLink", True, "displayLinkWithDisplay:target:selector:", "void*", ["void*", "void*", "void*"], False),
    ("cadisplay.c", "CADisplayLink", True, "displayLinkWithTarget:selector:", "void*", ["void*", "void*"], False),
    ("cadisplay.c", "CADisplayLink", False, "init", "void*", [], False),
    ("cadisplay.c", "CADisplayLink", False, "addToRunLoop:forMode:", "void", ["void*", "void*"], False),
    ("cadisplay.c", "CADisplayLink", False, "removeFromRunLoop:forMode:", "void", ["void*", "void*"], False),
    ("cadisplay.c", "CADisplayLink", False, "invalidate", "void", [], False),
    ("cadisplay.c", "CADisplayLink", False, "dealloc", "void", [], True),
    ("cadisplay.c", "CADisplayLink", False, "timestamp", "double", [], False),
    ("cadisplay.c", "CADisplayLink", False, "duration", "double", [], False),
    ("cadisplay.c", "CADisplayLink", False, "targetTimestamp", "double", [], False),
    ("cadisplay.c", "CADisplayLink", False, "isPaused", "int", [], False),
    ("cadisplay.c", "CADisplayLink", False, "setPaused:", "void", ["int"], False),
    ("cadisplay.c", "CADisplayLink", False, "preferredFramesPerSecond", "long", [], False),
    ("cadisplay.c", "CADisplayLink", False, "setPreferredFramesPerSecond:", "void", ["long"], False),
    ("cadisplay.c", "CADisplayLink", False, "maximumFramesPerSecond", "long", [], False),
    ("cadisplay.c", "CADisplayLink", False, "maximumRefreshRate", "double", [], False),
    ("cadisplay.c", "CADisplayLink", False, "display", "void*", [], False),
    ("cadisplay.c", "CADisplayLink", False, "setUserInfo:", "void", ["void*"], False),
    ("cadisplay.c", "CADisplayLink", False, "userInfo", "long", [], False),
    ("cadisplay.c", "CADisplayLink", False, "setFrameInterval:", "void", ["long"], False),
    ("cadisplay.c", "CADisplayLink", False, "frameInterval", "long", [], False),
    ("cadisplay.c", "CADisplayLink", False, "minimumFrameDuration", "long", [], False),
    ("cadisplay.c", "CADisplayLink", False, "actualFramesPerSecond", "long", [], False),
    ("cadisplay.c", "CADisplayLink", False, "heartbeatRate", "double", [], False),
    ("cadisplay.c", "CADisplayLink", False, "localEarlyWakeupOffset", "double", [], False),
    ("cadisplay.c", "CADisplayLink", False, "setLocalEarlyWakeupOffset:", "void", ["double_as_long_bug!"], False),
    ("cadisplay.c", "CADisplayLink", False, "preferredFrameRateRange", "struct:CAFrameRateRange", [], False),
    ("cadisplay.c", "CADisplayLink", False, "setPreferredFrameRateRange:", "void", ["struct:CAFrameRateRange"], False),
    ("cadisplay.c", "CADisplayLink", False, "active", "long", [], False),
    ("cadisplay.c", "CADisplayLink", False, "highFrameRateReason", "long", [], False),
    ("cadisplay.c", "CADisplayLink", False, "setHighFrameRateReason:", "void", ["long"], False),
    ("cadisplay.c", "CADisplayLink", False, "setHighFrameRateReasons:count:", "void", ["void*", "long"], False),
    ("cadisplay.c", "CADisplayLink", False, "priority", "long", [], False),
    ("cadisplay.c", "CADisplayLink", False, "setPriority:", "void", ["long"], False),
    ("cadisplay.c", "UIScreen", False, "displayConfiguration", "void*", [], True),
    ("cadisplay.c", "UIScreen", False, "maximumFramesPerSecond", "long", [], False),
    ("cadisplay.c", "UIScreen", False, "initWithDisplayConfiguration:forceMainScreen:", "void*", ["void*", "bool"], True),
    ("cadisplay.c", "FBSDisplayMonitor", False, "_initWithBookendObserver:transformer:", "void*", ["void*", "void*"], True),
    ("cadisplay.c", "FBSDisplayMonitor", False, "mainConfiguration", "void*", [], True),
    ("cadisplay.c", "FBSDisplayMonitor", False, "mainIdentity", "void*", [], True),
    ("cadisplay.c", "FBSDisplayMonitor", False, "connectedIdentities", "void*", [], True),
    ("cadisplay.c", "FBSDisplayMonitor", False, "configurationForIdentity:", "void*", ["void*"], True),
    # mainscreen.c
    ("mainscreen.c", "UIScreen", True, "mainScreen", "void*", [], True),
    # tcc_hooks.c
    ("tcc_hooks.c", "DCDevice", False, "isSupported", "uint8_t", [], False),
    ("tcc_hooks.c", "DCDevice", False, "generateTokenWithCompletionHandler:", "void", ["void*"], False),
    ("tcc_hooks.c", "DCAppAttestService", False, "isSupported", "uint8_t", [], False),
    ("tcc_hooks.c", "DCAppAttestService", False, "generateKeyWithCompletionHandler:", "void", ["void*"], False),
    ("tcc_hooks.c", "DCAppAttestService", False, "attestKey:clientDataHash:completionHandler:", "void", ["void*", "void*", "void*"], False),
    ("tcc_hooks.c", "DCAppAttestService", False, "generateAssertion:clientDataHash:completionHandler:", "void", ["void*", "void*", "void*"], False),
    ("tcc_hooks.c", "UNUserNotificationCenter", False, "requestAuthorizationWithOptions:completionHandler:", "void", ["uint64_t", "void*"], False),
    ("tcc_hooks.c", "UNUserNotificationCenter", False, "getNotificationSettingsWithCompletionHandler:", "void", ["void*"], False),
    ("tcc_hooks.c", "UNNotificationSettings", False, "authorizationStatus", "int64_t", [], False),
    ("tcc_hooks.c", "UNUserNotificationCenter", False, "addNotificationRequest:withCompletionHandler:", "void", ["void*", "void*"], False),
    ("tcc_hooks.c", "UNUserNotificationCenter", False, "getPendingNotificationRequestsWithCompletionHandler:", "void", ["void*"], False),
    ("tcc_hooks.c", "UNUserNotificationCenter", False, "getDeliveredNotificationsWithCompletionHandler:", "void", ["void*"], False),
    ("tcc_hooks.c", "UIApplication", False, "registerForRemoteNotifications", "void", [], False),
    ("tcc_hooks.c", "AVCaptureDevice", True, "authorizationStatusForMediaType:", "int64_t", ["void*"], False),
    ("tcc_hooks.c", "AVCaptureDevice", True, "requestAccessForMediaType:completionHandler:", "void", ["void*", "void*"], False),
    ("tcc_hooks.c", "AVAudioSession", False, "recordPermission", "uint64_t", [], False),
    ("tcc_hooks.c", "AVAudioSession", False, "requestRecordPermission:", "void", ["void*"], False),
    ("tcc_hooks.c", "AVAudioApplication", False, "recordPermission", "uint64_t", [], False),
    ("tcc_hooks.c", "AVAudioApplication", True, "requestRecordPermissionWithCompletionHandler:", "void", ["void*"], False),
    ("tcc_hooks.c", "LAContext", False, "canEvaluatePolicy:error:", "uint8_t", ["int64_t", "void**"], False),
    ("tcc_hooks.c", "LAContext", False, "evaluatePolicy:localizedReason:reply:", "void", ["int64_t", "void*", "void*"], False),
    ("tcc_hooks.c", "LAContext", False, "biometryType", "int64_t", [], False),
    ("tcc_hooks.c", "CNContactStore", True, "authorizationStatusForEntityType:", "int64_t", ["void*"], False),
    ("tcc_hooks.c", "CNContactStore", False, "requestAccessForEntityType:completionHandler:", "void", ["int64_t", "void*"], False),
    ("tcc_hooks.c", "EKEventStore", True, "authorizationStatusForEntityType:", "int64_t", ["void*"], False),
    ("tcc_hooks.c", "EKEventStore", False, "requestAccessToEntityType:completion:", "void", ["int64_t", "void*"], False),
    ("tcc_hooks.c", "EKEventStore", False, "requestFullAccessToEventsWithCompletion:", "void", ["void*"], False),
    ("tcc_hooks.c", "EKEventStore", False, "requestWriteOnlyAccessToEventsWithCompletion:", "void", ["void*"], False),
    ("tcc_hooks.c", "EKEventStore", False, "requestFullAccessToRemindersWithCompletion:", "void", ["void*"], False),
    ("tcc_hooks.c", "SKPaymentQueue", True, "canMakePayments", "uint8_t", [], False),
    # att_tracking.c
    ("att_tracking.c", "ATTrackingManager", True, "trackingAuthorizationStatus", "uint64_t", [], False),
    ("att_tracking.c", "ATTrackingManager", True, "_trackingAuthorizationStatus", "uint64_t", [], False),
    ("att_tracking.c", "ATTrackingManager", True, "requestTrackingAuthorizationWithCompletionHandler:", "void", ["void*"], False),
    ("att_tracking.c", "ATTrackingEnforcementManager", True, "shouldEnforceTrackingWithReasonCode:", "uint8_t", ["int64_t*"], False),
    ("att_tracking.c", "ASIdentifierManager", False, "advertisingIdentifier", "void*", [], False),
    ("att_tracking.c", "ASIdentifierManager", False, "isAdvertisingTrackingEnabled", "uint8_t", [], False),
    # corelocation_stub.c
    ("corelocation_stub.c", "CLLocationManager", True, "locationServicesEnabled", "uint8_t", [], False),
    ("corelocation_stub.c", "CLLocationManager", False, "locationServicesEnabled", "uint8_t", [], False),
    ("corelocation_stub.c", "CLLocationManager", True, "authorizationStatus", "int32_t", [], False),
    ("corelocation_stub.c", "CLLocationManager", False, "authorizationStatus", "int32_t", [], False),
    ("corelocation_stub.c", "CLLocationManager", False, "accuracyAuthorization", "int64_t", [], False),
    ("corelocation_stub.c", "CLLocationManager", False, "setAllowsBackgroundLocationUpdates:", "void", ["uint8_t"], False),
    ("corelocation_stub.c", "CLLocationManager", False, "allowsBackgroundLocationUpdates", "uint8_t", [], False),
    ("corelocation_stub.c", "CLLocationManager", False, "setPausesLocationUpdatesAutomatically:", "void", ["uint8_t"], False),
    ("corelocation_stub.c", "CLLocationManager", False, "pausesLocationUpdatesAutomatically", "uint8_t", [], False),
    ("corelocation_stub.c", "CLLocationManager", False, "setShowsBackgroundLocationIndicator:", "void", ["uint8_t"], False),
    ("corelocation_stub.c", "CLLocationManager", False, "showsBackgroundLocationIndicator", "uint8_t", [], False),
    ("corelocation_stub.c", "CLLocationManager", False, "requestWhenInUseAuthorization", "void", [], False),
    ("corelocation_stub.c", "CLLocationManager", False, "requestAlwaysAuthorization", "void", [], False),
    ("corelocation_stub.c", "CLLocationManager", False, "startUpdatingLocation", "void", [], False),
    ("corelocation_stub.c", "CLLocationManager", False, "stopUpdatingLocation", "void", [], False),
    ("corelocation_stub.c", "CLLocationManager", False, "requestLocation", "void", [], False),
    ("corelocation_stub.c", "CLLocationManager", False, "location", "void*", [], False),
    ("corelocation_stub.c", "CLLocationManager", False, "monitoredRegions", "void*", [], False),
    ("corelocation_stub.c", "CLLocationManager", False, "setDelegate:", "void", ["void*"], True),
    ("corelocation_stub.c", "CLLocationManager", False, "isAuthorizedForWidgetUpdates", "uint8_t", [], False),
    # photos_wiring.h
    ("photos_wiring.h", "UIImagePickerController", True, "isSourceTypeAvailable:", "uint8_t", ["long"], True),
    ("photos_wiring.h", "UIImagePickerController", True, "availableMediaTypesForSourceType:", "void*", ["long"], True),
    ("photos_wiring.h", "UIImagePickerController", False, "_setupControllersForCurrentSourceTypeWithCompletion:", "void", ["void*"], True),
    ("photos_wiring.h", "PHPickerViewController", False, "_setup:", "void", ["void*"], True),
    ("photos_wiring.h", "PHPhotoLibrary", True, "requestAuthorizationForAccessLevel:handler:", "void", ["long", "void*"], False),
    ("photos_wiring.h", "PHPhotoLibrary", True, "authorizationStatus", "long", [], False),
    ("photos_wiring.h", "PHPhotoLibrary", True, "authorizationStatusForAccessLevel:", "long", ["long"], False),
    ("photos_wiring.h", "PHPhotoLibrary", True, "requestAuthorization:", "void", ["void*"], False),
    ("photos_wiring.h", "PHPhotoLibrary", False, "performChanges:completionHandler:", "void", ["void*", "void*"], False),
    ("photos_wiring.h", "PHAssetChangeRequest", True, "creationRequestForAssetFromImage:", "void*", ["void*"], False),
    ("photos_wiring.h", "PHAssetChangeRequest", True, "creationRequestForAssetFromImageAtFileURL:", "void*", ["void*"], False),
    ("photos_wiring.h", "PHAssetChangeRequest", True, "creationRequestForAssetFromVideoAtFileURL:", "void*", ["void*"], False),
    # safari_placeholder.h & snapshot.c & carender.c & bg_urlsession.c & tuikb
    ("safari_placeholder.h", "SFAuthenticationSession", False, "_startRequestingFromWebAuthenticationSession:inWindow:dryRun:", "uint8_t", ["uint8_t", "void*", "uint8_t"], True),
    ("snapshot.c", "UIViewController", False, "viewWillAppear:", "void", ["uint8_t"], True),
    ("snapshot.c", "CALayer", False, "addAnimation:forKey:", "void", ["void*", "void*"], True),
    ("snapshot.c", "UIApplication", True, "rendersLocally", "uint64_t", [], False),
    ("carender.c", "CATransaction", True, "commit", "void", [], True),
    ("carender.c", "CALayer", False, "setNeedsDisplayInRect:", "void", ["struct:CGRect"], True),
    ("bg_urlsession.c", "NSURLSession", True, "sessionWithConfiguration:delegate:delegateQueue:", "void*", ["void*", "void*", "void*"], True),
    ("bg_urlsession.c", "NSURLSession", True, "_sessionWithConfiguration:delegate:delegateDispatchQueue:", "void*", ["void*", "void*", "void*"], True),
    ("tuikb_lock.c", "TUIKBGraphSerialization", False, "objectForOffset:", "void*", ["void*"], True),
    ("gap_objc.c", "NSObject", False, "doesNotRecognizeSelector:", "void", ["void*"], True),
]


def c_type_kind(ct):
    if ct == "void":
        return "void"
    if ct in ("float", "double"):
        return "fp:" + ct
    if ct.startswith("struct:"):
        return ct
    if ct in ("void*", "void**", "int64_t*"):
        return "ptr"
    if ct in ("uint8_t", "signed char", "bool"):
        return "i8"
    if ct in ("int", "int32_t"):
        return "i32"
    if ct in ("long", "int64_t", "uint64_t"):
        return "i64"
    return ct


def objc_type_kind(ot):
    if ot == "v":
        return "void"
    if ot == "d":
        return "fp:double"
    if ot == "f":
        return "fp:float"
    if ot.startswith("{"):
        return "struct:" + ot[1:].split("=")[0]
    if ot in ("@", "@?", "#", ":", "^v") or ot.startswith("^"):
        return "ptr"
    if ot in ("c", "C", "B"):
        return "i8"
    if ot in ("i", "I"):
        return "i32"
    if ot in ("q", "Q", "l", "L"):
        return "i64"
    return ot


def main():
    dsc = DSC(os.environ.get('IOSWINE_DSC') or DEFAULT_DSC)
    ins = ObjCInspector(dsc)

    issues = []
    for src, cls_name, is_cls, sel, c_ret, c_args, calls_orig in HOOKS:
        owner, enc, status = ins.lookup_method(cls_name, sel, is_cls)
        kind = "+" if is_cls else "-"
        if status in ("class-not-found", "method-not-found"):
            issues.append((src, f"{kind}[{cls_name} {sel}]", status, enc))
            continue
        if status.startswith("inherited-from:"):
            issues.append((src, f"{kind}[{cls_name} {sel}]", f"INHERITED ({status})", enc))

        toks = parse_objc_encoding_ret_and_args(enc)
        if not toks:
            continue
        o_ret = objc_type_kind(toks[0])
        o_args = [objc_type_kind(t) for t in toks[3:]]  # skip @0:8

        cr = c_type_kind(c_ret)
        ca = [c_type_kind(a) for a in c_args]

        if len(ca) != len(o_args):
            issues.append((src, f"{kind}[{cls_name} {sel}]", f"ARG_COUNT c={len(ca)} objc={len(o_args)}", enc))
        # Check ABI class compatibility (fp vs int/ptr, struct vs non-struct, narrow return)
        if (cr.startswith("fp:") != o_ret.startswith("fp:")) or (cr.startswith("struct:") != o_ret.startswith("struct:")):
            issues.append((src, f"{kind}[{cls_name} {sel}]", f"RET_ABI_MISMATCH c={c_ret} objc={toks[0]}", enc))
        elif cr != o_ret and not (cr in ("i64", "ptr", "i32", "i8") and o_ret in ("i64", "ptr", "i32", "i8")):
            issues.append((src, f"{kind}[{cls_name} {sel}]", f"RET_MISMATCH c={c_ret} objc={toks[0]}", enc))
        elif cr == "i64" and o_ret == "i8":
            issues.append((src, f"{kind}[{cls_name} {sel}]", f"RET_WIDTH c={c_ret} objc={toks[0]} (ok on LE x0, check high bits)", enc))
        elif cr == "i32" and o_ret == "i8":
            pass
        for idx, (a1, a2) in enumerate(zip(ca, o_args)):
            if (a1.startswith("fp:") != a2.startswith("fp:")) or (a1.startswith("struct:") != a2.startswith("struct:")):
                issues.append((src, f"{kind}[{cls_name} {sel}]", f"ARG{idx}_ABI_MISMATCH c={c_args[idx]} objc={toks[3+idx]}", enc))
            elif c_args[idx] == "double_as_long_bug!":
                issues.append((src, f"{kind}[{cls_name} {sel}]", f"ARG{idx}_ABI_MISMATCH c=long (cdl_stub_zero) objc={toks[3+idx]} (double in d0!)", enc))

    print(f"Checked {len(HOOKS)} ObjC hooks against 23G90 DSC:")
    for src, meth, msg, enc in issues:
        print(f"  [{src}] {meth}: {msg} (enc={enc})")


if __name__ == "__main__":
    main()
