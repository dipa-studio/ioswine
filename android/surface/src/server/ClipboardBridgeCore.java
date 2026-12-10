package org.ioswine.surface;

import java.io.EOFException;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.nio.charset.StandardCharsets;
import java.util.Arrays;
import java.util.concurrent.atomic.AtomicBoolean;
import java.util.concurrent.atomic.AtomicLong;
import java.util.concurrent.locks.ReentrantLock;

/**
 * Pure-Java protocol codec, peer UID policy, strict UTF-8 validator, and
 * Android 10+ focus-gated clipboard state machine for the IWPB v1 bridge.
 *
 * Kept free of android.* imports so host JDK tests exercise the exact code
 * shipped inside the presenter APK without Robolectric or stubs.
 *
 * Privacy invariant: clipboard text bytes are NEVER logged or embedded in
 * exception messages, and in-memory buffers are zeroed on replacement/close.
 */
final class ClipboardBridgeCore {
    static final int MAGIC = 0x42505749; // "IWPB" little-endian
    static final int VERSION = 1;
    static final int HDR_SIZE = 24;
    static final int MAX_TEXT_BYTES = 262144; // 256 KiB

    static final int UID_ROOT = 0;
    static final int UID_SHELL = 2000;
    /** launch.sh's non-root guest UID for WebKit-linked apps. */
    static final int UID_GUEST = 2990;

    static final int OP_GET_TEXT = 0x0001;
    static final int OP_SET_TEXT = 0x0002;
    static final int OP_GET_META = 0x0003;
    static final int OP_GET_TEXT_REPLY = 0x0081;
    static final int OP_SET_TEXT_REPLY = 0x0082;
    static final int OP_GET_META_REPLY = 0x0083;
    static final int OP_ERROR = 0x00FF;

    static final int STATUS_OK = 0;
    static final int STATUS_EMPTY = 1;
    static final int STATUS_UNAVAILABLE = 2;
    static final int STATUS_TOO_LARGE = 3;
    static final int STATUS_BAD_UTF8 = 4;
    static final int STATUS_BAD_REQUEST = 5;
    static final int STATUS_UNAUTHORIZED = 6;
    static final int STATUS_INTERNAL = 7;

    static final int FLAG_CACHED = 0x0001;
    static final int FLAG_NON_TEXT = 0x0002;
    static final int FLAG_IS_URL = 0x0004;
    static final int FLAG_UNCHANGED = 0x0008;
    static final int FLAG_SENSITIVE = 0x0010;
    static final int FLAG_VALID_MASK = 0x001F;

    /** Metadata-only logger; text payloads are excluded by signature. */
    interface Logger {
        void log(String event, int op, int status, int payloadLen,
                 long changeCount, boolean focused, int peerUid);
    }

    static final Logger NOOP_LOGGER = new Logger() {
        @Override
        public void log(String event, int op, int status, int payloadLen,
                        long changeCount, boolean focused, int peerUid) {
        }
    };

    static final class ClipSnapshot {
        enum Kind { TEXT, EMPTY, NON_TEXT, TOO_LARGE, SENSITIVE, UNAVAILABLE }

        final Kind kind;
        final byte[] utf8;
        final long timestamp;

        private ClipSnapshot(Kind kind, byte[] utf8, long timestamp) {
            this.kind = kind;
            this.utf8 = utf8;
            this.timestamp = timestamp;
        }

        /** A sensitive clip never carries bytes: they are zeroed here and never cached. */
        static ClipSnapshot text(byte[] utf8, boolean sensitive, long timestamp) {
            if (sensitive) {
                if (utf8 != null) Arrays.fill(utf8, (byte) 0);
                return sensitive(timestamp);
            }
            if (utf8 == null || utf8.length == 0) {
                return empty(timestamp);
            }
            if (utf8.length > MAX_TEXT_BYTES) {
                Arrays.fill(utf8, (byte) 0);
                return tooLarge(timestamp);
            }
            return new ClipSnapshot(Kind.TEXT, utf8, timestamp);
        }

        static ClipSnapshot empty(long timestamp) {
            return new ClipSnapshot(Kind.EMPTY, null, timestamp);
        }

        static ClipSnapshot nonText(long timestamp) {
            return new ClipSnapshot(Kind.NON_TEXT, null, timestamp);
        }

        static ClipSnapshot tooLarge(long timestamp) {
            return new ClipSnapshot(Kind.TOO_LARGE, null, timestamp);
        }

        /** Android 13+ ClipDescription.EXTRA_IS_SENSITIVE: the guest is told one exists, nothing more. */
        static ClipSnapshot sensitive(long timestamp) {
            return new ClipSnapshot(Kind.SENSITIVE, null, timestamp);
        }

        static ClipSnapshot unavailable() {
            return new ClipSnapshot(Kind.UNAVAILABLE, null, -1L);
        }
    }

    /** Thrown by a backend that could not reach ClipboardManager in time; maps to UNAVAILABLE. */
    static final class BackendUnavailable extends RuntimeException {
        private static final long serialVersionUID = 1L;

        BackendUnavailable() {
            super("clipboard backend unavailable", null, false, false);
        }
    }

    interface ClipboardBackend {
        /** Returns false if Android ClipboardManager service is unavailable. */
        boolean isAvailable();

        /** Reads Android ClipboardManager.getPrimaryClip(); invoked ONLY when focused and in the foreground. */
        ClipSnapshot readPrimaryClip();

        /** Metadata-only timestamp check (does not trigger Android 12+ paste toast). */
        long peekClipTimestamp();

        /** Lightweight check (does not trigger Android 12+ paste toast). */
        boolean hasPrimaryClip();

        /** Writes plain text to Android ClipboardManager; returns false if unavailable. */
        boolean writePrimaryClip(String text);

        /** Clears Android ClipboardManager; returns false if unavailable. */
        boolean clearPrimaryClip();
    }

    static final class Header {
        final int version;
        final int op;
        final int status;
        final int flags;
        final long changeCount;
        final int payloadLen;

        Header(int version, int op, int status, int flags, long changeCount, int payloadLen) {
            this.version = version;
            this.op = op;
            this.status = status;
            this.flags = flags;
            this.changeCount = changeCount;
            this.payloadLen = payloadLen;
        }
    }

    static final class Reply {
        final int op;
        final int status;
        final int flags;
        final long changeCount;
        final byte[] payload;

        Reply(int op, int status, int flags, long changeCount, byte[] payload) {
            this.op = op;
            this.status = status;
            this.flags = flags & FLAG_VALID_MASK;
            this.changeCount = changeCount;
            this.payload = payload;
        }

        byte[] encodeFrame() {
            int plen = (payload == null) ? 0 : payload.length;
            byte[] out = new byte[HDR_SIZE + plen];
            encodeHeader(out, op, status, flags, changeCount, plen);
            if (plen > 0) {
                System.arraycopy(payload, 0, out, HDR_SIZE, plen);
            }
            return out;
        }
    }

    private final ClipboardBackend backend;
    private final int presenterUid;
    private final Logger logger;

    /*
     * Activity callbacks (focus, foreground, clip-changed, close) run on the UI
     * thread and never take the cache lock: a socket worker that holds it may be
     * waiting for the UI thread to read ClipboardManager.
     */
    private volatile boolean windowFocused;
    private volatile boolean foreground;
    private volatile boolean closed;
    private final AtomicBoolean dirty = new AtomicBoolean(true);
    private final AtomicBoolean dropRequested = new AtomicBoolean();
    private final ReentrantLock lock = new ReentrantLock();

    // Guarded by lock.
    private boolean cacheValid;
    private boolean cacheEmpty;
    private boolean cacheNonText;
    private boolean cacheSensitive;
    private byte[] cachedUtf8;
    private long cachedTimestamp = -1L;
    private volatile long changeCount; // written under lock

    private final AtomicLong rejectedPeers = new AtomicLong();
    private final AtomicLong acceptedPeers = new AtomicLong();
    private final AtomicLong protoErrors = new AtomicLong();

    ClipboardBridgeCore(ClipboardBackend backend, int presenterUid, Logger logger) {
        if (backend == null) {
            throw new NullPointerException("backend");
        }
        this.backend = backend;
        this.presenterUid = presenterUid;
        this.logger = (logger != null) ? logger : NOOP_LOGGER;
    }

    static boolean isAllowedPeerUid(int peerUid, int presenterUid) {
        return peerUid == presenterUid || peerUid == UID_SHELL || peerUid == UID_GUEST || peerUid == UID_ROOT;
    }

    static boolean isValidUtf8(byte[] data, int off, int len) {
        if (len == 0) return true;
        if (data == null || off < 0 || len < 0 || off + len > data.length) return false;
        int i = off;
        int end = off + len;
        while (i < end) {
            int b0 = data[i] & 0xFF;
            if (b0 <= 0x7F) {
                i += 1;
            } else if (b0 >= 0xC2 && b0 <= 0xDF) {
                if (i + 1 >= end) return false;
                if ((data[i + 1] & 0xC0) != 0x80) return false;
                i += 2;
            } else if (b0 == 0xE0) {
                if (i + 2 >= end) return false;
                int b1 = data[i + 1] & 0xFF;
                if (b1 < 0xA0 || b1 > 0xBF) return false;
                if ((data[i + 2] & 0xC0) != 0x80) return false;
                i += 3;
            } else if ((b0 >= 0xE1 && b0 <= 0xEC) || (b0 >= 0xEE && b0 <= 0xEF)) {
                if (i + 2 >= end) return false;
                if ((data[i + 1] & 0xC0) != 0x80 || (data[i + 2] & 0xC0) != 0x80) return false;
                i += 3;
            } else if (b0 == 0xED) {
                if (i + 2 >= end) return false;
                int b1 = data[i + 1] & 0xFF;
                if (b1 < 0x80 || b1 > 0x9F) return false;
                if ((data[i + 2] & 0xC0) != 0x80) return false;
                i += 3;
            } else if (b0 == 0xF0) {
                if (i + 3 >= end) return false;
                int b1 = data[i + 1] & 0xFF;
                if (b1 < 0x90 || b1 > 0xBF) return false;
                if ((data[i + 2] & 0xC0) != 0x80 || (data[i + 3] & 0xC0) != 0x80) return false;
                i += 4;
            } else if (b0 >= 0xF1 && b0 <= 0xF3) {
                if (i + 3 >= end) return false;
                if ((data[i + 1] & 0xC0) != 0x80 ||
                    (data[i + 2] & 0xC0) != 0x80 ||
                    (data[i + 3] & 0xC0) != 0x80) return false;
                i += 4;
            } else if (b0 == 0xF4) {
                if (i + 3 >= end) return false;
                int b1 = data[i + 1] & 0xFF;
                if (b1 < 0x80 || b1 > 0x8F) return false;
                if ((data[i + 2] & 0xC0) != 0x80 || (data[i + 3] & 0xC0) != 0x80) return false;
                i += 4;
            } else {
                return false;
            }
        }
        return true;
    }

    private static int asciiLower(int b) {
        return (b >= 'A' && b <= 'Z') ? (b + ('a' - 'A')) : b;
    }

    static boolean isHttpUrl(byte[] data, int off, int len) {
        if (data == null || len < 8 || len > 8192 || off < 0 || off + len > data.length) {
            return false;
        }
        if (asciiLower(data[off] & 0xFF) != 'h' ||
            asciiLower(data[off + 1] & 0xFF) != 't' ||
            asciiLower(data[off + 2] & 0xFF) != 't' ||
            asciiLower(data[off + 3] & 0xFF) != 'p') {
            return false;
        }
        int hostStart;
        if ((data[off + 4] & 0xFF) == ':' &&
            (data[off + 5] & 0xFF) == '/' &&
            (data[off + 6] & 0xFF) == '/') {
            hostStart = off + 7;
        } else if (asciiLower(data[off + 4] & 0xFF) == 's' && len >= 9 &&
                   (data[off + 5] & 0xFF) == ':' &&
                   (data[off + 6] & 0xFF) == '/' &&
                   (data[off + 7] & 0xFF) == '/') {
            hostStart = off + 8;
        } else {
            return false;
        }
        int end = off + len;
        if (hostStart >= end) return false;
        int h0 = data[hostStart] & 0xFF;
        if (h0 <= 0x20 || h0 == '/' || h0 == '?' || h0 == '#' || h0 == ':' || h0 == 0x7F) {
            return false;
        }
        for (int i = hostStart; i < end; i++) {
            int c = data[i] & 0xFF;
            if (c <= 0x20 || c == 0x7F ||
                c == '<' || c == '>' || c == '"' || c == '\\' ||
                c == '^' || c == '`' || c == '{' || c == '|' || c == '}') {
                return false;
            }
        }
        return isValidUtf8(data, off, len);
    }

    static void encodeHeader(byte[] out, int op, int status, int flags,
                             long changeCount, int payloadLen) {
        putU32Le(out, 0, MAGIC);
        putU16Le(out, 4, VERSION);
        putU16Le(out, 6, op);
        putU16Le(out, 8, status);
        putU16Le(out, 10, flags);
        putU64Le(out, 12, changeCount);
        putU32Le(out, 20, payloadLen);
    }

    static Header decodeHeader(byte[] buf) {
        if (buf == null || buf.length < HDR_SIZE) return null;
        int magic = getU32Le(buf, 0);
        if (magic != MAGIC) return null;
        int version = getU16Le(buf, 4);
        int op = getU16Le(buf, 6);
        int status = getU16Le(buf, 8);
        int flags = getU16Le(buf, 10);
        long count = getU64Le(buf, 12);
        int plen = getU32Le(buf, 20);
        return new Header(version, op, status, flags, count, plen);
    }

    private static void putU16Le(byte[] b, int off, int v) {
        b[off] = (byte) (v & 0xFF);
        b[off + 1] = (byte) ((v >>> 8) & 0xFF);
    }

    private static void putU32Le(byte[] b, int off, int v) {
        b[off] = (byte) (v & 0xFF);
        b[off + 1] = (byte) ((v >>> 8) & 0xFF);
        b[off + 2] = (byte) ((v >>> 16) & 0xFF);
        b[off + 3] = (byte) ((v >>> 24) & 0xFF);
    }

    private static void putU64Le(byte[] b, int off, long v) {
        putU32Le(b, off, (int) v);
        putU32Le(b, off + 4, (int) (v >>> 32));
    }

    private static int getU16Le(byte[] b, int off) {
        return (b[off] & 0xFF) | ((b[off + 1] & 0xFF) << 8);
    }

    private static int getU32Le(byte[] b, int off) {
        return (b[off] & 0xFF) |
               ((b[off + 1] & 0xFF) << 8) |
               ((b[off + 2] & 0xFF) << 16) |
               ((b[off + 3] & 0xFF) << 24);
    }

    private static long getU64Le(byte[] b, int off) {
        long lo = getU32Le(b, off) & 0xFFFFFFFFL;
        long hi = getU32Le(b, off + 4) & 0xFFFFFFFFL;
        return lo | (hi << 32);
    }

    /** A focused window implies a started Activity. Losing focus keeps the cache (Android 10+ rule). */
    void onWindowFocusChanged(boolean focused) {
        if (closed) return;
        if (focused) {
            foreground = true;
            if (!windowFocused) dirty.set(true);
        }
        windowFocused = focused;
        logger.log("focus_changed", 0, STATUS_OK, 0, changeCount, focused, presenterUid);
    }

    /**
     * Activity started (true) or stopped (false). In the background every
     * request is UNAVAILABLE, the guest cannot write the Android clipboard and
     * the cached text is wiped.
     */
    void onForegroundChanged(boolean started) {
        if (closed) return;
        if (started) {
            if (!foreground) dirty.set(true);
            foreground = true;
        } else {
            foreground = false;
            windowFocused = false;
            dropRequested.set(true);
            tryDropCache();
        }
        logger.log(started ? "foreground" : "background", 0, STATUS_OK, 0, changeCount, windowFocused, presenterUid);
    }

    void onPrimaryClipChanged() {
        // Never invoke backend.readPrimaryClip() here; respect Android 10+ focus
        // rules and avoid unsolicited Android 12+ paste toast notifications.
        dirty.set(true);
    }

    boolean isWindowFocused() {
        return windowFocused;
    }

    boolean isForeground() {
        return foreground;
    }

    long getChangeCount() {
        return changeCount;
    }

    long getRejectedPeers() {
        return rejectedPeers.get();
    }

    long getAcceptedPeers() {
        return acceptedPeers.get();
    }

    long getProtoErrors() {
        return protoErrors.get();
    }

    /** True while cached clipboard bytes are held in memory (tests and teardown checks). */
    boolean holdsCachedText() {
        lock.lock();
        try {
            return cachedUtf8 != null;
        } finally {
            unlock();
        }
    }

    private void tryDropCache() {
        if (lock.tryLock()) {
            unlock(); // drops on the way out
        }
        // Otherwise the worker holding the lock drops it when it unlocks.
    }

    private void unlock() {
        try {
            if (closed || dropRequested.getAndSet(false)) {
                dropCacheLocked();
            }
        } finally {
            lock.unlock();
        }
    }

    private void dropCacheLocked() {
        wipeCachedBytesLocked();
        cacheValid = false;
        cacheEmpty = false;
        cacheNonText = false;
        cacheSensitive = false;
        cachedTimestamp = -1L;
        dirty.set(true);
    }

    private void wipeCachedBytesLocked() {
        if (cachedUtf8 != null) {
            Arrays.fill(cachedUtf8, (byte) 0);
            cachedUtf8 = null;
        }
    }

    private boolean matchesCacheLocked(boolean empty, boolean nonText, byte[] bytes) {
        if (!cacheValid || cacheSensitive) return false;
        if (cacheEmpty != empty || cacheNonText != nonText) return false;
        if (empty) return true;
        if (cachedUtf8 == null || bytes == null) return cachedUtf8 == bytes;
        return Arrays.equals(cachedUtf8, bytes);
    }

    private int cachedStatusLocked() {
        if (cacheSensitive) return STATUS_UNAUTHORIZED;
        return cacheEmpty ? STATUS_EMPTY : STATUS_OK;
    }

    private void storeEmptyLocked(boolean nonText, long timestamp) {
        if (!matchesCacheLocked(true, nonText, null)) {
            if ((cacheValid && (!cacheEmpty || cacheSensitive)) || (!cacheValid && nonText)) {
                changeCount++;
            }
            wipeCachedBytesLocked();
            cacheEmpty = true;
            cacheNonText = nonText;
            cacheSensitive = false;
            cacheValid = true;
        }
        cachedTimestamp = timestamp;
    }

    /** Refreshes cache from Android ClipboardManager. Caller guarantees focus and foreground. */
    private int refreshFromAndroidLocked() {
        if (!backend.isAvailable()) {
            return STATUS_UNAVAILABLE;
        }
        dirty.set(false); // a change notification from now on forces another refresh
        if (!backend.hasPrimaryClip()) {
            storeEmptyLocked(false, -1L);
            return STATUS_EMPTY;
        }

        long ts = backend.peekClipTimestamp();
        if (cacheValid && ts > 0L && cachedTimestamp > 0L && ts == cachedTimestamp) {
            // Same Android clip timestamp: avoid redundant getPrimaryClip() / paste toast.
            return cachedStatusLocked();
        }

        ClipSnapshot snap = backend.readPrimaryClip();
        if (snap == null || snap.kind == ClipSnapshot.Kind.UNAVAILABLE) {
            dirty.set(true);
            return STATUS_UNAVAILABLE;
        }
        if (snap.kind == ClipSnapshot.Kind.TOO_LARGE) {
            dropCacheLocked(); // an unfocused read must not serve the text this clip replaced
            return STATUS_TOO_LARGE;
        }
        if (snap.kind == ClipSnapshot.Kind.SENSITIVE) {
            boolean same = cacheValid && cacheSensitive && snap.timestamp > 0L && snap.timestamp == cachedTimestamp;
            if (!same) changeCount++;
            wipeCachedBytesLocked();
            cacheEmpty = false;
            cacheNonText = false;
            cacheSensitive = true;
            cacheValid = true;
            cachedTimestamp = snap.timestamp;
            return STATUS_UNAUTHORIZED;
        }
        if (snap.kind == ClipSnapshot.Kind.EMPTY || snap.kind == ClipSnapshot.Kind.NON_TEXT) {
            storeEmptyLocked(snap.kind == ClipSnapshot.Kind.NON_TEXT, snap.timestamp);
            return STATUS_EMPTY;
        }

        byte[] utf8 = snap.utf8;
        try {
            if (utf8 == null || utf8.length == 0) {
                return STATUS_EMPTY;
            }
            if (utf8.length > MAX_TEXT_BYTES) {
                return STATUS_TOO_LARGE;
            }
            if (!isValidUtf8(utf8, 0, utf8.length)) {
                return STATUS_INTERNAL;
            }
            if (!matchesCacheLocked(false, false, utf8)) {
                changeCount++;
                wipeCachedBytesLocked();
                cachedUtf8 = Arrays.copyOf(utf8, utf8.length);
                cacheEmpty = false;
                cacheNonText = false;
                cacheSensitive = false;
                cacheValid = true;
            }
            cachedTimestamp = snap.timestamp;
            return STATUS_OK;
        } finally {
            if (utf8 != null) Arrays.fill(utf8, (byte) 0);
        }
    }

    private int ensureReadableStateLocked() {
        if (closed || !foreground) return STATUS_UNAVAILABLE;
        if (windowFocused) {
            try {
                boolean needRefresh = dirty.get() || !cacheValid;
                if (!needRefresh) {
                    long ts = backend.peekClipTimestamp();
                    if (ts > 0L && cachedTimestamp > 0L && ts != cachedTimestamp) {
                        needRefresh = true;
                    } else if (!cacheEmpty && !backend.hasPrimaryClip()) {
                        needRefresh = true;
                    }
                }
                int st = needRefresh ? refreshFromAndroidLocked() : cachedStatusLocked();
                // The Activity may have stopped or closed the bridge while this read waited for it.
                return (closed || !foreground) ? STATUS_UNAVAILABLE : st;
            } catch (RuntimeException e) {
                // ClipboardManager unreachable (UI thread busy, service died): never guess EMPTY.
                dirty.set(true);
                return STATUS_UNAVAILABLE;
            }
        }
        // Android 10+: NEVER call backend.readPrimaryClip() while unfocused.
        if (!cacheValid) {
            return STATUS_UNAVAILABLE;
        }
        return cachedStatusLocked();
    }

    Reply handleGetText(int peerUid) {
        lock.lock();
        try {
            int st = ensureReadableStateLocked();
            boolean focused = windowFocused;
            if (st == STATUS_UNAVAILABLE || st == STATUS_TOO_LARGE || st == STATUS_INTERNAL) {
                logger.log("get_text", OP_GET_TEXT_REPLY, st, 0, changeCount, focused, peerUid);
                return new Reply(OP_GET_TEXT_REPLY, st, 0, changeCount, null);
            }
            int flags = focused ? 0 : FLAG_CACHED;
            if (st == STATUS_UNAUTHORIZED) {
                logger.log("get_text", OP_GET_TEXT_REPLY, st, 0, changeCount, focused, peerUid);
                return new Reply(OP_GET_TEXT_REPLY, st, flags | FLAG_SENSITIVE, changeCount, null);
            }
            if (cacheEmpty || cachedUtf8 == null || cachedUtf8.length == 0) {
                if (cacheNonText) flags |= FLAG_NON_TEXT;
                logger.log("get_text", OP_GET_TEXT_REPLY, STATUS_EMPTY, 0, changeCount, focused, peerUid);
                return new Reply(OP_GET_TEXT_REPLY, STATUS_EMPTY, flags, changeCount, null);
            }
            if (isHttpUrl(cachedUtf8, 0, cachedUtf8.length)) flags |= FLAG_IS_URL;
            byte[] copy = Arrays.copyOf(cachedUtf8, cachedUtf8.length);
            logger.log("get_text", OP_GET_TEXT_REPLY, STATUS_OK, copy.length, changeCount, focused, peerUid);
            return new Reply(OP_GET_TEXT_REPLY, STATUS_OK, flags, changeCount, copy);
        } finally {
            unlock();
        }
    }

    Reply handleGetMeta(int peerUid) {
        lock.lock();
        try {
            int st = ensureReadableStateLocked();
            boolean focused = windowFocused;
            if (st == STATUS_UNAVAILABLE || st == STATUS_TOO_LARGE || st == STATUS_INTERNAL) {
                logger.log("get_meta", OP_GET_META_REPLY, st, 0, changeCount, focused, peerUid);
                return new Reply(OP_GET_META_REPLY, st, 0, changeCount, null);
            }
            int flags = focused ? 0 : FLAG_CACHED;
            if (st == STATUS_UNAUTHORIZED) {
                logger.log("get_meta", OP_GET_META_REPLY, st, 0, changeCount, focused, peerUid);
                return new Reply(OP_GET_META_REPLY, st, flags | FLAG_SENSITIVE, changeCount, null);
            }
            if (cacheEmpty || cachedUtf8 == null || cachedUtf8.length == 0) {
                if (cacheNonText) flags |= FLAG_NON_TEXT;
                logger.log("get_meta", OP_GET_META_REPLY, STATUS_EMPTY, 0, changeCount, focused, peerUid);
                return new Reply(OP_GET_META_REPLY, STATUS_EMPTY, flags, changeCount, null);
            }
            if (isHttpUrl(cachedUtf8, 0, cachedUtf8.length)) flags |= FLAG_IS_URL;
            logger.log("get_meta", OP_GET_META_REPLY, STATUS_OK, 0, changeCount, focused, peerUid);
            return new Reply(OP_GET_META_REPLY, STATUS_OK, flags, changeCount, null);
        } finally {
            unlock();
        }
    }

    Reply handleSetText(byte[] utf8, int peerUid) {
        lock.lock();
        try {
            boolean focused = windowFocused;
            if (closed || !foreground) {
                // A stopped presenter never lets a guest replace what the user copied elsewhere.
                logger.log("set_text", OP_SET_TEXT_REPLY, STATUS_UNAVAILABLE, 0, changeCount, focused, peerUid);
                return new Reply(OP_SET_TEXT_REPLY, STATUS_UNAVAILABLE, 0, changeCount, null);
            }
            byte[] bytes = (utf8 == null) ? new byte[0] : utf8;
            if (bytes.length > MAX_TEXT_BYTES) {
                logger.log("set_text", OP_SET_TEXT_REPLY, STATUS_TOO_LARGE, bytes.length, changeCount, focused, peerUid);
                return new Reply(OP_SET_TEXT_REPLY, STATUS_TOO_LARGE, 0, changeCount, null);
            }
            if (!isValidUtf8(bytes, 0, bytes.length)) {
                logger.log("set_text", OP_SET_TEXT_REPLY, STATUS_BAD_UTF8, bytes.length, changeCount, focused, peerUid);
                return new Reply(OP_SET_TEXT_REPLY, STATUS_BAD_UTF8, 0, changeCount, null);
            }

            boolean isEmpty = (bytes.length == 0);
            int urlFlag = (!isEmpty && isHttpUrl(bytes, 0, bytes.length)) ? FLAG_IS_URL : 0;

            if (!dirty.get() && matchesCacheLocked(isEmpty, false, bytes)) {
                logger.log("set_text", OP_SET_TEXT_REPLY, STATUS_OK, bytes.length, changeCount, focused, peerUid);
                return new Reply(OP_SET_TEXT_REPLY, STATUS_OK, FLAG_UNCHANGED | urlFlag, changeCount, null);
            }

            boolean changed = dirty.get() || !matchesCacheLocked(isEmpty, false, bytes);
            boolean ok;
            try {
                ok = isEmpty
                    ? backend.clearPrimaryClip()
                    : backend.writePrimaryClip(new String(bytes, StandardCharsets.UTF_8));
            } catch (RuntimeException e) {
                ok = false;
            }
            if (!ok) {
                logger.log("set_text", OP_SET_TEXT_REPLY, STATUS_UNAVAILABLE, bytes.length, changeCount, focused, peerUid);
                return new Reply(OP_SET_TEXT_REPLY, STATUS_UNAVAILABLE, 0, changeCount, null);
            }

            if (changed) {
                changeCount++;
            }
            wipeCachedBytesLocked();
            cacheEmpty = isEmpty;
            cachedUtf8 = isEmpty ? null : Arrays.copyOf(bytes, bytes.length);
            cacheNonText = false;
            cacheSensitive = false;
            cacheValid = true;
            dirty.set(false);
            long ts;
            try {
                ts = backend.peekClipTimestamp();
            } catch (RuntimeException e) {
                ts = -1L;
            }
            cachedTimestamp = ts;

            int flags = urlFlag | (changed ? 0 : FLAG_UNCHANGED);
            logger.log("set_text", OP_SET_TEXT_REPLY, STATUS_OK, bytes.length, changeCount, focused, peerUid);
            return new Reply(OP_SET_TEXT_REPLY, STATUS_OK, flags, changeCount, null);
        } finally {
            unlock();
        }
    }

    byte[] dispatchNativeOp(int op, byte[] payload) {
        Reply r;
        if (op == OP_GET_TEXT) {
            r = handleGetText(presenterUid);
        } else if (op == OP_SET_TEXT) {
            r = handleSetText(payload, presenterUid);
        } else if (op == OP_GET_META) {
            r = handleGetMeta(presenterUid);
        } else {
            r = new Reply(OP_ERROR, STATUS_BAD_REQUEST, 0, getChangeCount(), null);
        }
        return r.encodeFrame();
    }

    /**
     * Serves one peer-authenticated byte stream speaking the IWPB v1 protocol.
     * Checks peerUid BEFORE reading a single byte from the stream.
     */
    void serveStream(int peerUid, InputStream in, OutputStream out) throws IOException {
        if (!isAllowedPeerUid(peerUid, presenterUid)) {
            rejectedPeers.incrementAndGet();
            logger.log("peer_rejected", 0, STATUS_UNAUTHORIZED, 0, getChangeCount(), isWindowFocused(), peerUid);
            Reply rej = new Reply(OP_ERROR, STATUS_UNAUTHORIZED, 0, 0L, null);
            out.write(rej.encodeFrame());
            out.flush();
            return;
        }

        acceptedPeers.incrementAndGet();
        logger.log("peer_accepted", 0, STATUS_OK, 0, getChangeCount(), isWindowFocused(), peerUid);

        byte[] hdrBuf = new byte[HDR_SIZE];
        for (;;) {
            int first = readExactOrCleanEof(in, hdrBuf, 0, HDR_SIZE);
            if (first == 0) {
                return; // Clean EOF between frames.
            }
            if (first < 0) {
                recordProtoError("truncated_header", 0, 0, peerUid);
                return;
            }

            Header h = decodeHeader(hdrBuf);
            if (h == null || h.version != VERSION || h.status != 0 || h.flags != 0) {
                recordProtoError("bad_request", h == null ? 0 : h.op, 0, peerUid);
                out.write(new Reply(OP_ERROR, STATUS_BAD_REQUEST, 0, 0L, null).encodeFrame());
                out.flush();
                return;
            }
            if (h.payloadLen < 0 || h.payloadLen > MAX_TEXT_BYTES) {
                recordProtoError("oversize_request", h.op, h.payloadLen, peerUid);
                out.write(new Reply(OP_ERROR, STATUS_TOO_LARGE, 0, 0L, null).encodeFrame());
                out.flush();
                return;
            }

            Reply reply;
            if (h.op == OP_GET_TEXT) {
                if (h.payloadLen != 0) {
                    recordProtoError("bad_request", h.op, h.payloadLen, peerUid);
                    out.write(new Reply(OP_ERROR, STATUS_BAD_REQUEST, 0, 0L, null).encodeFrame());
                    out.flush();
                    return;
                }
                reply = handleGetText(peerUid);
            } else if (h.op == OP_GET_META) {
                if (h.payloadLen != 0) {
                    recordProtoError("bad_request", h.op, h.payloadLen, peerUid);
                    out.write(new Reply(OP_ERROR, STATUS_BAD_REQUEST, 0, 0L, null).encodeFrame());
                    out.flush();
                    return;
                }
                reply = handleGetMeta(peerUid);
            } else if (h.op == OP_SET_TEXT) {
                byte[] payload = (h.payloadLen == 0) ? new byte[0] : new byte[h.payloadLen];
                if (h.payloadLen > 0) {
                    try {
                        readExact(in, payload, 0, h.payloadLen);
                    } catch (EOFException e) {
                        Arrays.fill(payload, (byte) 0);
                        recordProtoError("truncated_payload", h.op, h.payloadLen, peerUid);
                        return;
                    }
                }
                try {
                    reply = handleSetText(payload, peerUid);
                } finally {
                    if (payload.length > 0) Arrays.fill(payload, (byte) 0);
                }
            } else {
                recordProtoError("bad_op", h.op, h.payloadLen, peerUid);
                out.write(new Reply(OP_ERROR, STATUS_BAD_REQUEST, 0, 0L, null).encodeFrame());
                out.flush();
                return;
            }

            byte[] frame = reply.encodeFrame();
            try {
                out.write(frame);
                out.flush();
            } finally {
                Arrays.fill(frame, (byte) 0);
                if (reply.payload != null) Arrays.fill(reply.payload, (byte) 0);
            }
        }
    }

    private void recordProtoError(String event, int op, int len, int peerUid) {
        protoErrors.incrementAndGet();
        logger.log(event, op, STATUS_BAD_REQUEST, len, getChangeCount(), isWindowFocused(), peerUid);
    }

    /** Returns 1 if full len read, 0 if clean EOF at byte 0, -1 if truncated EOF mid-read. */
    private static int readExactOrCleanEof(InputStream in, byte[] buf, int off, int len) throws IOException {
        int got = 0;
        while (got < len) {
            int n = in.read(buf, off + got, len - got);
            if (n < 0) {
                return (got == 0) ? 0 : -1;
            }
            got += n;
        }
        return 1;
    }

    private static void readExact(InputStream in, byte[] buf, int off, int len) throws IOException {
        int got = 0;
        while (got < len) {
            int n = in.read(buf, off + got, len - got);
            if (n < 0) {
                throw new EOFException("truncated payload");
            }
            got += n;
        }
    }

    /** Never blocks the UI thread: a worker that holds the cache lock wipes it on its way out. */
    void close() {
        closed = true;
        windowFocused = false;
        foreground = false;
        tryDropCache();
    }
}
