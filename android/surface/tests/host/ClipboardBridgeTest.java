package org.ioswine.surface;

import java.io.ByteArrayInputStream;
import java.io.ByteArrayOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.net.StandardProtocolFamily;
import java.net.UnixDomainSocketAddress;
import java.nio.channels.Channels;
import java.nio.channels.ServerSocketChannel;
import java.nio.channels.SocketChannel;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.Paths;
import java.util.Arrays;
import java.util.concurrent.atomic.AtomicBoolean;

/**
 * Host JDK unit and cross-language C-client <-> Java-server Unix socket tests
 * for ClipboardBridgeCore (the exact protocol & Android 10+ focus state machine
 * used by ClipboardBridge.java in the presenter APK).
 */
public final class ClipboardBridgeTest {
    private static int checks;

    private static void check(boolean ok, String label) {
        checks++;
        if (!ok) {
            throw new AssertionError("check " + checks + " failed: " + label);
        }
    }

    private static final class CapturingLogger implements ClipboardBridgeCore.Logger {
        private final StringBuilder sb = new StringBuilder();
        private int count;

        @Override
        public synchronized void log(String event, int op, int status, int payloadLen,
                                     long changeCount, boolean focused, int peerUid) {
            count++;
            sb.append(event)
              .append(" op=").append(op)
              .append(" status=").append(status)
              .append(" len=").append(payloadLen)
              .append(" count=").append(changeCount)
              .append(" focused=").append(focused)
              .append(" uid=").append(peerUid)
              .append('\n');
        }

        synchronized String text() { return sb.toString(); }
        synchronized int count() { return count; }
    }

    private static final class FakeAndroidClipboard implements ClipboardBridgeCore.ClipboardBackend {
        enum Mode { EMPTY, TEXT, NON_TEXT, TOO_LARGE, UNAVAILABLE }

        Mode mode = Mode.EMPTY;
        byte[] textBytes;
        boolean sensitive;
        long timestamp = 100L;
        boolean writeAvailable = true;
        volatile boolean timeout;                 // ClipboardManager unreachable on the UI thread
        volatile java.util.concurrent.CountDownLatch gate; // blocks hasPrimaryClip() until released
        final java.util.concurrent.CountDownLatch entered = new java.util.concurrent.CountDownLatch(1);

        int readCalls;
        int writeCalls;
        int clearCalls;
        String lastWritten;

        synchronized void setAndroidText(String s, boolean isSensitive) {
            mode = Mode.TEXT;
            textBytes = s.getBytes(StandardCharsets.UTF_8);
            sensitive = isSensitive;
            timestamp += 10L;
        }

        synchronized void setAndroidEmpty() {
            mode = Mode.EMPTY;
            textBytes = null;
            sensitive = false;
            timestamp += 10L;
        }

        synchronized void setAndroidNonText() {
            mode = Mode.NON_TEXT;
            textBytes = null;
            sensitive = false;
            timestamp += 10L;
        }

        synchronized void setAndroidTooLarge() {
            mode = Mode.TOO_LARGE;
            textBytes = null;
            sensitive = false;
            timestamp += 10L;
        }

        @Override
        public synchronized boolean isAvailable() {
            return mode != Mode.UNAVAILABLE;
        }

        @Override
        public synchronized ClipboardBridgeCore.ClipSnapshot readPrimaryClip() {
            readCalls++;
            switch (mode) {
                case TEXT:
                    return ClipboardBridgeCore.ClipSnapshot.text(
                            Arrays.copyOf(textBytes, textBytes.length), sensitive, timestamp);
                case EMPTY:
                    return ClipboardBridgeCore.ClipSnapshot.empty(timestamp);
                case NON_TEXT:
                    return ClipboardBridgeCore.ClipSnapshot.nonText(timestamp);
                case TOO_LARGE:
                    return ClipboardBridgeCore.ClipSnapshot.tooLarge(timestamp);
                default:
                    return ClipboardBridgeCore.ClipSnapshot.unavailable();
            }
        }

        @Override
        public synchronized long peekClipTimestamp() {
            if (timeout) throw new ClipboardBridgeCore.BackendUnavailable();
            return (mode == Mode.EMPTY || mode == Mode.UNAVAILABLE) ? -1L : timestamp;
        }

        @Override
        public boolean hasPrimaryClip() {
            java.util.concurrent.CountDownLatch g = gate;
            if (g != null) {
                entered.countDown();
                try {
                    g.await();
                } catch (InterruptedException e) {
                    Thread.currentThread().interrupt();
                }
            }
            synchronized (this) {
                if (timeout) throw new ClipboardBridgeCore.BackendUnavailable();
                return mode != Mode.EMPTY;
            }
        }

        @Override
        public synchronized boolean writePrimaryClip(String text) {
            if (!writeAvailable) return false;
            writeCalls++;
            lastWritten = text;
            mode = Mode.TEXT;
            textBytes = text.getBytes(StandardCharsets.UTF_8);
            sensitive = false;
            timestamp += 10L;
            return true;
        }

        @Override
        public synchronized boolean clearPrimaryClip() {
            if (!writeAvailable) return false;
            clearCalls++;
            lastWritten = "";
            mode = Mode.EMPTY;
            textBytes = null;
            sensitive = false;
            timestamp += 10L;
            return true;
        }
    }

    private static byte[] buildRequest(int op, byte[] payload) {
        int plen = (payload == null) ? 0 : payload.length;
        byte[] frame = new byte[ClipboardBridgeCore.HDR_SIZE + plen];
        ClipboardBridgeCore.encodeHeader(frame, op, 0, 0, 0L, plen);
        if (plen > 0) {
            System.arraycopy(payload, 0, frame, ClipboardBridgeCore.HDR_SIZE, plen);
        }
        return frame;
    }

    private static void testValidatorsAndUidPolicy() {
        check(ClipboardBridgeCore.isAllowedPeerUid(10234, 10234), "presenter uid allowed");
        check(ClipboardBridgeCore.isAllowedPeerUid(2000, 10234), "shell uid allowed");
        check(ClipboardBridgeCore.isAllowedPeerUid(0, 10234), "root uid allowed");
        check(ClipboardBridgeCore.isAllowedPeerUid(2990, 10234), "non-root WebKit guest uid allowed");
        check(!ClipboardBridgeCore.isAllowedPeerUid(10235, 10234), "other app uid rejected");
        check(!ClipboardBridgeCore.isAllowedPeerUid(60001, 10234), "foreign uid rejected");
        check(!ClipboardBridgeCore.isAllowedPeerUid(-1, 10234), "negative uid rejected");

        byte[] hu = "Árvíztűrő tükörfúrógép 🍐🧑‍🔬\nSor 2".getBytes(StandardCharsets.UTF_8);
        check(ClipboardBridgeCore.isValidUtf8(hu, 0, hu.length), "valid Hungarian + emoji UTF-8");
        check(!ClipboardBridgeCore.isValidUtf8(new byte[]{(byte) 0xC0, (byte) 0x80}, 0, 2), "reject overlong");
        check(!ClipboardBridgeCore.isValidUtf8(new byte[]{(byte) 0xED, (byte) 0xA0, (byte) 0x80}, 0, 3), "reject surrogate");
        check(!ClipboardBridgeCore.isValidUtf8(new byte[]{(byte) 0xF4, (byte) 0x90, (byte) 0x80, (byte) 0x80}, 0, 4), "reject > U+10FFFF");
        check(!ClipboardBridgeCore.isValidUtf8(new byte[]{(byte) 0xE2, (byte) 0x82}, 0, 2), "reject truncated UTF-8");

        byte[] u1 = "https://yattee.stream/watch?v=123".getBytes(StandardCharsets.UTF_8);
        byte[] u2 = "http://localhost:8080/a".getBytes(StandardCharsets.UTF_8);
        byte[] b1 = "https://example.com with spaces".getBytes(StandardCharsets.UTF_8);
        byte[] b2 = "javascript:alert(1)".getBytes(StandardCharsets.UTF_8);
        check(ClipboardBridgeCore.isHttpUrl(u1, 0, u1.length), "https URL recognized");
        check(ClipboardBridgeCore.isHttpUrl(u2, 0, u2.length), "http URL recognized");
        check(!ClipboardBridgeCore.isHttpUrl(b1, 0, b1.length), "URL with space rejected");
        check(!ClipboardBridgeCore.isHttpUrl(b2, 0, b2.length), "javascript URL rejected");
    }

    private static void testFocusCacheToastHygieneAndPrivacy() {
        FakeAndroidClipboard android = new FakeAndroidClipboard();
        CapturingLogger log = new CapturingLogger();
        ClipboardBridgeCore core = new ClipboardBridgeCore(android, 10234, log);

        // (1) Unfocused cold start: Android 10+ must NOT call readPrimaryClip(), returns UNAVAILABLE.
        String secret1 = "JAVA_CANARY_UNFOCUSED_9f3c7e";
        android.setAndroidText(secret1, false);
        ClipboardBridgeCore.Reply r = core.handleGetText(10234);
        check(r.status == ClipboardBridgeCore.STATUS_UNAVAILABLE, "cold unfocused -> UNAVAILABLE");
        check(r.payload == null, "unavailable has no payload");
        check(android.readCalls == 0, "never reads ClipboardManager while unfocused");

        // (2) Gain focus with an Android 13+ sensitive clip: denied, no bytes, nothing cached.
        String secret2 = "JAVA_CANARY_Árvíztűrő 🍐🧑‍🔬\nSor 2";
        android.setAndroidText(secret2, true);
        core.onWindowFocusChanged(true);
        r = core.handleGetText(10234);
        check(r.status == ClipboardBridgeCore.STATUS_UNAUTHORIZED, "sensitive clip -> UNAUTHORIZED");
        check(r.payload == null, "sensitive clip has no payload");
        check((r.flags & ClipboardBridgeCore.FLAG_SENSITIVE) != 0, "sensitive flag reported");
        check(r.changeCount == 1L, "sensitive clip counts as a change");
        check(!core.holdsCachedText(), "sensitive text never cached");
        r = core.handleGetMeta(10234);
        check(r.status == ClipboardBridgeCore.STATUS_UNAUTHORIZED
                && (r.flags & ClipboardBridgeCore.FLAG_SENSITIVE) != 0 && r.changeCount == 1L, "sensitive META denied");

        // Same text without the mark -> live read of Hungarian + emoji.
        android.setAndroidText(secret2, false);
        core.onPrimaryClipChanged();
        r = core.handleGetText(10234);
        check(r.status == ClipboardBridgeCore.STATUS_OK, "focused read OK");
        check(new String(r.payload, StandardCharsets.UTF_8).equals(secret2), "exact Hungarian/emoji text");
        check(r.changeCount == 2L, "changeCount advanced to 2");
        check((r.flags & ClipboardBridgeCore.FLAG_CACHED) == 0, "live read not cached");
        check((r.flags & ClipboardBridgeCore.FLAG_SENSITIVE) == 0, "unmarked text not sensitive");
        check(android.readCalls == 2, "two live reads");

        // (3) Android 12+ toast hygiene: repeated focused read with unchanged timestamp skips getPrimaryClip().
        r = core.handleGetText(10234);
        check(r.status == ClipboardBridgeCore.STATUS_OK && r.changeCount == 2L, "repeat focused read OK");
        check(android.readCalls == 2, "no redundant getPrimaryClip() toast on unchanged timestamp");

        // (4) Lose focus + external Android change: returns cached value with FLAG_CACHED, readCalls stays 1!
        android.setAndroidText("JAVA_CANARY_BACKGROUND_SECRET", false);
        core.onWindowFocusChanged(false);
        core.onPrimaryClipChanged();
        r = core.handleGetText(10234);
        check(r.status == ClipboardBridgeCore.STATUS_OK, "unfocused cached read OK");
        check((r.flags & ClipboardBridgeCore.FLAG_CACHED) != 0, "FLAG_CACHED set while unfocused");
        check(new String(r.payload, StandardCharsets.UTF_8).equals(secret2), "serves cached value");
        check(android.readCalls == 2, "still zero background getPrimaryClip() calls");

        // (5) Regain focus with URL -> live refresh sees URL, sets FLAG_IS_URL, advances count to 4.
        String url = "https://feather.example/CANARY_URL_77/repo.json";
        android.setAndroidText(url, false);
        core.onWindowFocusChanged(true);
        r = core.handleGetText(10234);
        check(r.status == ClipboardBridgeCore.STATUS_OK, "regained focus read OK");
        check((r.flags & ClipboardBridgeCore.FLAG_IS_URL) != 0, "FLAG_IS_URL set");
        check((r.flags & ClipboardBridgeCore.FLAG_CACHED) == 0, "live read after focus gain");
        check(r.changeCount == 3L, "changeCount advanced to 3");
        check(android.readCalls == 3, "third live read");

        // (6) Non-text & empty & oversize (> 256 KiB)
        android.setAndroidNonText();
        core.onPrimaryClipChanged();
        r = core.handleGetText(10234);
        check(r.status == ClipboardBridgeCore.STATUS_EMPTY, "non-text -> EMPTY");
        check((r.flags & ClipboardBridgeCore.FLAG_NON_TEXT) != 0, "FLAG_NON_TEXT set");
        check(r.changeCount == 4L, "changeCount advanced to 4");

        android.setAndroidTooLarge();
        core.onPrimaryClipChanged();
        r = core.handleGetText(10234);
        check(r.status == ClipboardBridgeCore.STATUS_TOO_LARGE, "oversize Android clip -> TOO_LARGE");

        // (7) Guest -> Android SET_TEXT: advance + idempotent repeat + empty clear + bad UTF-8 + oversize
        byte[] g1 = "JAVA_CANARY_GUEST_WRITE_OK".getBytes(StandardCharsets.UTF_8);
        r = core.handleSetText(g1, 2000);
        check(r.status == ClipboardBridgeCore.STATUS_OK, "SET_TEXT OK");
        check((r.flags & ClipboardBridgeCore.FLAG_UNCHANGED) == 0, "first write changed");
        check(r.changeCount == 5L, "changeCount advanced to 5");
        check("JAVA_CANARY_GUEST_WRITE_OK".equals(android.lastWritten), "written to Android backend");
        int writesAfterFirst = android.writeCalls;

        // Idempotent repeat write: UNCHANGED, count stays 4, no redundant backend write.
        r = core.handleSetText(g1, 2000);
        check(r.status == ClipboardBridgeCore.STATUS_OK, "repeat SET_TEXT OK");
        check((r.flags & ClipboardBridgeCore.FLAG_UNCHANGED) != 0, "FLAG_UNCHANGED set");
        check(r.changeCount == 5L, "changeCount did not advance on identical write");
        check(android.writeCalls == writesAfterFirst, "no redundant writePrimaryClip()");

        // Exact 256 KiB SET_TEXT accepted; 256 KiB + 1 rejected.
        byte[] maxBuf = new byte[ClipboardBridgeCore.MAX_TEXT_BYTES];
        Arrays.fill(maxBuf, (byte) 'Z');
        r = core.handleSetText(maxBuf, 0);
        check(r.status == ClipboardBridgeCore.STATUS_OK && r.changeCount == 6L, "exact 256 KiB accepted");
        byte[] tooBig = new byte[ClipboardBridgeCore.MAX_TEXT_BYTES + 1];
        r = core.handleSetText(tooBig, 0);
        check(r.status == ClipboardBridgeCore.STATUS_TOO_LARGE && r.changeCount == 6L, "256 KiB + 1 rejected");

        // Invalid UTF-8 rejected.
        r = core.handleSetText(new byte[]{(byte) 0xED, (byte) 0xA0, (byte) 0x80}, 0);
        check(r.status == ClipboardBridgeCore.STATUS_BAD_UTF8 && r.changeCount == 6L, "invalid UTF-8 rejected");

        // Empty SET_TEXT clears Android clipboard.
        r = core.handleSetText(new byte[0], 0);
        check(r.status == ClipboardBridgeCore.STATUS_OK && r.changeCount == 7L, "clear advances changeCount");
        check(android.clearCalls == 1, "clearPrimaryClip invoked");

        // Backend unavailable on focused read returns UNAVAILABLE (not EMPTY).
        android.mode = FakeAndroidClipboard.Mode.UNAVAILABLE;
        core.onPrimaryClipChanged();
        r = core.handleGetText(10234);
        check(r.status == ClipboardBridgeCore.STATUS_UNAVAILABLE, "unavailable ClipboardManager -> UNAVAILABLE");

        // Backend unavailable on write returns UNAVAILABLE without bumping count.
        android.writeAvailable = false;
        r = core.handleSetText("ignored".getBytes(StandardCharsets.UTF_8), 0);
        check(r.status == ClipboardBridgeCore.STATUS_UNAVAILABLE && r.changeCount == 7L, "backend write failure handled");

        // Close wipes cache and returns UNAVAILABLE afterward.
        core.close();
        r = core.handleGetText(10234);
        check(r.status == ClipboardBridgeCore.STATUS_UNAVAILABLE, "closed bridge returns UNAVAILABLE");

        // Strict privacy assertion: ZERO secret canary text in any captured log line!
        String allLogs = log.text();
        check(log.count() > 0, "metadata logger recorded events");
        check(!allLogs.contains("JAVA_CANARY"), "zero canary prefix in logs");
        check(!allLogs.contains("Árvíztűrő"), "zero Hungarian clipboard text in logs");
        check(!allLogs.contains("CANARY_URL_77"), "zero URL clipboard text in logs");
    }

    private static void testStreamFramingAuthAndTruncation() throws IOException {
        FakeAndroidClipboard android = new FakeAndroidClipboard();
        android.setAndroidText("STREAM_SECRET_CANARY", false);
        CapturingLogger log = new CapturingLogger();
        ClipboardBridgeCore core = new ClipboardBridgeCore(android, 10234, log);
        core.onWindowFocusChanged(true);

        // (1) Unauthorized UID rejected BEFORE reading a single byte from input stream!
        final AtomicBoolean readAttempted = new AtomicBoolean(false);
        InputStream poisonIn = new InputStream() {
            @Override public int read() { readAttempted.set(true); return -1; }
        };
        ByteArrayOutputStream out = new ByteArrayOutputStream();
        core.serveStream(10999, poisonIn, out);
        check(!readAttempted.get(), "unauthorized peer rejected before reading input");
        ClipboardBridgeCore.Header rej = ClipboardBridgeCore.decodeHeader(out.toByteArray());
        check(rej != null && rej.op == ClipboardBridgeCore.OP_ERROR
                && rej.status == ClipboardBridgeCore.STATUS_UNAUTHORIZED, "UNAUTHORIZED frame written");
        check(core.getRejectedPeers() == 1L, "rejectedPeers == 1");

        // (2) Truncated 10-byte header rejected cleanly.
        out.reset();
        core.serveStream(10234, new ByteArrayInputStream(new byte[]{'I', 'W', 'P', 'B', 1, 0, 1, 0, 0, 0}), out);
        check(out.size() == 0, "truncated header produces no reply");
        check(core.getProtoErrors() == 1L, "protoErrors == 1");

        // (3) Truncated SET_TEXT payload rejected cleanly.
        byte[] truncPayload = new byte[ClipboardBridgeCore.HDR_SIZE + 5];
        ClipboardBridgeCore.encodeHeader(truncPayload, ClipboardBridgeCore.OP_SET_TEXT, 0, 0, 0L, 40);
        out.reset();
        core.serveStream(10234, new ByteArrayInputStream(truncPayload), out);
        check(out.size() == 0 && core.getProtoErrors() == 2L, "truncated payload rejected");

        // (4) Oversize header rejected BEFORE allocating payload.
        byte[] overHdr = new byte[ClipboardBridgeCore.HDR_SIZE];
        ClipboardBridgeCore.encodeHeader(overHdr, ClipboardBridgeCore.OP_SET_TEXT, 0, 0, 0L, 300000);
        out.reset();
        core.serveStream(2000, new ByteArrayInputStream(overHdr), out);
        ClipboardBridgeCore.Header errH = ClipboardBridgeCore.decodeHeader(out.toByteArray());
        check(errH != null && errH.op == ClipboardBridgeCore.OP_ERROR
                && errH.status == ClipboardBridgeCore.STATUS_TOO_LARGE, "oversize rejected with TOO_LARGE");

        // (5) Valid multi-request stream over allowed shell UID 2000 succeeds.
        ByteArrayOutputStream reqs = new ByteArrayOutputStream();
        reqs.write(buildRequest(ClipboardBridgeCore.OP_GET_TEXT, null));
        reqs.write(buildRequest(ClipboardBridgeCore.OP_GET_META, null));
        out.reset();
        core.serveStream(2000, new ByteArrayInputStream(reqs.toByteArray()), out);
        byte[] resp = out.toByteArray();
        ClipboardBridgeCore.Header h1 = ClipboardBridgeCore.decodeHeader(resp);
        check(h1 != null && h1.op == ClipboardBridgeCore.OP_GET_TEXT_REPLY
                && h1.status == ClipboardBridgeCore.STATUS_OK
                && h1.payloadLen == "STREAM_SECRET_CANARY".length(), "multi-request GET_TEXT OK");
        byte[] h2Bytes = Arrays.copyOfRange(resp, ClipboardBridgeCore.HDR_SIZE + h1.payloadLen, resp.length);
        ClipboardBridgeCore.Header h2 = ClipboardBridgeCore.decodeHeader(h2Bytes);
        check(h2 != null && h2.op == ClipboardBridgeCore.OP_GET_META_REPLY
                && h2.status == ClipboardBridgeCore.STATUS_OK
                && h2.changeCount == h1.changeCount, "multi-request GET_META OK");

        check(!log.text().contains("STREAM_SECRET_CANARY"), "zero stream secret in logs");
        core.close();
    }


    private static final String[] SAMPLES = {
        "árvíztűrő tükörfúrógép ÁRVÍZTŰRŐ TÜKÖRFÚRÓGÉP",
        "😀",
        "első sor\nmásodik sor\r\nharmadik 😀\n",
        "http://example.com/a?b=c&d=%20#frag",
        "https://hu.wikipedia.org/wiki/Árvíztűrő_tükörfúrógép",
        "https://example.com\nhttps://example.org",
        "  https://example.com",
    };
    private static final boolean[] SAMPLE_URL = {false, false, false, true, true, false, false};

    /** Foreground-only access, then the user-visible payloads both ways. */
    private static void testForegroundGateAndPayloads() {
        FakeAndroidClipboard android = new FakeAndroidClipboard();
        CapturingLogger log = new CapturingLogger();
        ClipboardBridgeCore core = new ClipboardBridgeCore(android, 10234, log);

        // Never started: a guest can neither read nor replace the Android clipboard.
        android.setAndroidText("FG_CANARY_before", false);
        ClipboardBridgeCore.Reply r = core.handleSetText("guest".getBytes(StandardCharsets.UTF_8), 10234);
        check(r.status == ClipboardBridgeCore.STATUS_UNAVAILABLE && android.writeCalls == 0, "write refused before start");
        check(core.handleGetMeta(10234).status == ClipboardBridgeCore.STATUS_UNAVAILABLE, "meta refused before start");
        check(!core.isForeground(), "fail closed until started");

        core.onForegroundChanged(true);
        check(core.handleGetText(10234).status == ClipboardBridgeCore.STATUS_UNAVAILABLE && android.readCalls == 0,
                "started but unfocused: no read");
        core.onWindowFocusChanged(true);
        long count = 0;
        for (int i = 0; i < SAMPLES.length; i++) {
            byte[] bytes = SAMPLES[i].getBytes(StandardCharsets.UTF_8);
            android.setAndroidText(SAMPLES[i], false);
            core.onPrimaryClipChanged();
            r = core.handleGetText(10234);
            check(r.status == ClipboardBridgeCore.STATUS_OK && Arrays.equals(r.payload, bytes), "Android -> guest " + i);
            check(((r.flags & ClipboardBridgeCore.FLAG_IS_URL) != 0) == SAMPLE_URL[i], "URL flag " + i);
            check(r.changeCount > count, "count advances " + i);
            count = r.changeCount;
            ClipboardBridgeCore.Reply meta = core.handleGetMeta(10234);
            check(meta.status == ClipboardBridgeCore.STATUS_OK && meta.payload == null && meta.changeCount == count
                    && ((meta.flags & ClipboardBridgeCore.FLAG_IS_URL) != 0) == SAMPLE_URL[i], "meta " + i);

            android.setAndroidEmpty();
            core.onPrimaryClipChanged();
            r = core.handleGetText(10234);
            check(r.status == ClipboardBridgeCore.STATUS_EMPTY && r.payload == null, "Android cleared " + i);
            count = r.changeCount;
            r = core.handleSetText(bytes, 10234);
            check(r.status == ClipboardBridgeCore.STATUS_OK && r.changeCount == count + 1
                    && (r.flags & ClipboardBridgeCore.FLAG_UNCHANGED) == 0, "guest -> Android " + i);
            check(((r.flags & ClipboardBridgeCore.FLAG_IS_URL) != 0) == SAMPLE_URL[i], "write URL flag " + i);
            check(SAMPLES[i].equals(android.lastWritten), "exact Android text " + i);
            count = r.changeCount;
        }

        // An empty guest write clears Android; the next read is EMPTY, not stale text.
        r = core.handleSetText(new byte[0], 10234);
        check(r.status == ClipboardBridgeCore.STATUS_OK && android.mode == FakeAndroidClipboard.Mode.EMPTY, "empty write clears");
        check(core.handleGetText(10234).status == ClipboardBridgeCore.STATUS_EMPTY, "cleared reads EMPTY");

        // Activity stopped: cache wiped, every request refused, Android untouched.
        android.setAndroidText("FG_CANARY_foreground_text", false);
        core.onPrimaryClipChanged();
        r = core.handleGetText(10234);
        check(r.status == ClipboardBridgeCore.STATUS_OK && core.holdsCachedText(), "foreground read cached");
        count = r.changeCount;
        int writes = android.writeCalls;
        core.onForegroundChanged(false);
        check(!core.holdsCachedText() && !core.isWindowFocused(), "background wipes cache and focus");
        r = core.handleGetText(10234);
        check(r.status == ClipboardBridgeCore.STATUS_UNAVAILABLE && r.payload == null && r.changeCount == count,
                "background GET refused");
        check(core.handleGetMeta(10234).status == ClipboardBridgeCore.STATUS_UNAVAILABLE, "background META refused");
        r = core.handleSetText("FG_CANARY_hijack".getBytes(StandardCharsets.UTF_8), 10234);
        check(r.status == ClipboardBridgeCore.STATUS_UNAVAILABLE && android.writeCalls == writes
                && "FG_CANARY_foreground_text".equals(new String(android.textBytes, StandardCharsets.UTF_8)),
                "background write refused");

        // Started again: unfocused has nothing to serve; focus reads once and reports a change.
        core.onForegroundChanged(true);
        check(core.handleGetText(10234).status == ClipboardBridgeCore.STATUS_UNAVAILABLE, "restart unfocused");
        core.onWindowFocusChanged(true);
        r = core.handleGetText(10234);
        check(r.status == ClipboardBridgeCore.STATUS_OK && r.changeCount == count + 1, "refocus re-reads");

        // An oversized Android clip replaces the cached text instead of leaving it to unfocused reads.
        android.setAndroidTooLarge();
        core.onPrimaryClipChanged();
        check(core.handleGetText(10234).status == ClipboardBridgeCore.STATUS_TOO_LARGE && !core.holdsCachedText(),
                "oversize drops cache");
        core.onWindowFocusChanged(false);
        check(core.handleGetText(10234).status == ClipboardBridgeCore.STATUS_UNAVAILABLE, "no stale text after oversize");

        String logs = log.text();
        check(!logs.contains("FG_CANARY") && !logs.contains("árvíztűrő") && !logs.contains("😀")
                && !logs.contains("wikipedia"), "no payload in logs");
        core.close();
    }

    /** Android 13+ sensitive clips: refused focused and unfocused, also over the wire. */
    private static void testSensitiveDenial() throws IOException {
        FakeAndroidClipboard android = new FakeAndroidClipboard();
        CapturingLogger log = new CapturingLogger();
        ClipboardBridgeCore core = new ClipboardBridgeCore(android, 10234, log);
        core.onWindowFocusChanged(true);
        android.setAndroidText("SENS_CANARY_otp 482913", true);
        ClipboardBridgeCore.Reply r = core.handleGetText(10234);
        check(r.status == ClipboardBridgeCore.STATUS_UNAUTHORIZED && r.payload == null, "sensitive refused");
        long count = r.changeCount;
        // Same clip again (same timestamp): no extra change, no extra getPrimaryClip().
        int reads = android.readCalls;
        r = core.handleGetText(10234);
        check(r.status == ClipboardBridgeCore.STATUS_UNAUTHORIZED && r.changeCount == count && android.readCalls == reads,
                "sensitive repeat stable");
        core.onWindowFocusChanged(false);
        r = core.handleGetText(10234);
        check(r.status == ClipboardBridgeCore.STATUS_UNAUTHORIZED && r.payload == null
                && (r.flags & (ClipboardBridgeCore.FLAG_SENSITIVE | ClipboardBridgeCore.FLAG_CACHED))
                   == (ClipboardBridgeCore.FLAG_SENSITIVE | ClipboardBridgeCore.FLAG_CACHED), "sensitive refused unfocused");
        check(!core.holdsCachedText(), "sensitive never cached");
        // Snapshot factory zeroes the bytes it was given.
        byte[] given = "SENS_CANARY_bytes".getBytes(StandardCharsets.UTF_8);
        check(ClipboardBridgeCore.ClipSnapshot.text(given, true, 5L).kind
                == ClipboardBridgeCore.ClipSnapshot.Kind.SENSITIVE, "text(sensitive) -> SENSITIVE");
        boolean zero = true;
        for (byte b : given) zero &= b == 0;
        check(zero, "sensitive bytes zeroed by the snapshot factory");

        // Over the socket framing: a reply header with no payload.
        core.onWindowFocusChanged(true);
        ByteArrayOutputStream out = new ByteArrayOutputStream();
        core.serveStream(2000, new ByteArrayInputStream(buildRequest(ClipboardBridgeCore.OP_GET_TEXT, null)), out);
        byte[] wire = out.toByteArray();
        ClipboardBridgeCore.Header h = ClipboardBridgeCore.decodeHeader(wire);
        check(wire.length == ClipboardBridgeCore.HDR_SIZE && h != null && h.op == ClipboardBridgeCore.OP_GET_TEXT_REPLY
                && h.status == ClipboardBridgeCore.STATUS_UNAUTHORIZED && h.payloadLen == 0
                && (h.flags & ClipboardBridgeCore.FLAG_SENSITIVE) != 0, "sensitive wire reply has no payload");
        check(!new String(wire, StandardCharsets.ISO_8859_1).contains("482913"), "no sensitive bytes on the wire");

        // A guest write replaces the sensitive clip and is readable again.
        r = core.handleSetText("plain".getBytes(StandardCharsets.UTF_8), 10234);
        check(r.status == ClipboardBridgeCore.STATUS_OK && r.changeCount == count + 1, "write replaces sensitive");
        r = core.handleGetText(10234);
        check(r.status == ClipboardBridgeCore.STATUS_OK && (r.flags & ClipboardBridgeCore.FLAG_SENSITIVE) == 0,
                "replacement readable");
        check(!log.text().contains("SENS_CANARY") && !log.text().contains("482913"), "no sensitive text in logs");
        core.close();
    }

    /** A UI thread that cannot answer in time is UNAVAILABLE, never a spurious EMPTY. */
    private static void testBackendTimeout() {
        FakeAndroidClipboard android = new FakeAndroidClipboard();
        ClipboardBridgeCore core = new ClipboardBridgeCore(android, 10234, null);
        core.onWindowFocusChanged(true);
        android.setAndroidText("TIMEOUT_CANARY", false);
        ClipboardBridgeCore.Reply r = core.handleGetText(10234);
        long count = r.changeCount;
        check(r.status == ClipboardBridgeCore.STATUS_OK, "baseline read");
        android.timeout = true;
        core.onPrimaryClipChanged();
        r = core.handleGetText(10234);
        check(r.status == ClipboardBridgeCore.STATUS_UNAVAILABLE && r.changeCount == count, "timeout -> UNAVAILABLE");
        check(core.handleGetMeta(10234).status == ClipboardBridgeCore.STATUS_UNAVAILABLE, "timeout META");
        android.timeout = false;
        r = core.handleGetText(10234);
        check(r.status == ClipboardBridgeCore.STATUS_OK && r.changeCount == count, "recovers without a false change");
        core.close();
    }

    /** Focus, foreground and close never wait for a worker that is waiting for the UI thread. */
    private static void testUiCallbacksNeverBlock() throws Exception {
        final FakeAndroidClipboard android = new FakeAndroidClipboard();
        final ClipboardBridgeCore core = new ClipboardBridgeCore(android, 10234, null);
        core.onWindowFocusChanged(true);
        android.setAndroidText("BLOCK_CANARY", false);
        check(core.handleGetText(10234).status == ClipboardBridgeCore.STATUS_OK && core.holdsCachedText(), "cached");
        java.util.concurrent.CountDownLatch release = new java.util.concurrent.CountDownLatch(1);
        android.gate = release;
        core.onPrimaryClipChanged();
        final java.util.concurrent.atomic.AtomicReference<ClipboardBridgeCore.Reply> reply =
                new java.util.concurrent.atomic.AtomicReference<>();
        Thread worker = new Thread(() -> reply.set(core.handleGetText(10234)), "held-worker");
        worker.start();
        check(android.entered.await(2, java.util.concurrent.TimeUnit.SECONDS), "worker holds the lock");
        long t0 = System.nanoTime();
        core.onWindowFocusChanged(false);
        core.onWindowFocusChanged(true);
        core.onPrimaryClipChanged();
        core.onForegroundChanged(false);
        core.close();
        long ms = (System.nanoTime() - t0) / 1_000_000L;
        check(ms < 200, "UI callbacks returned in " + ms + " ms while a worker was blocked");
        android.gate = null;
        release.countDown();
        worker.join(2000);
        check(!worker.isAlive() && reply.get() != null, "worker finished");
        check(reply.get().status == ClipboardBridgeCore.STATUS_UNAVAILABLE && reply.get().payload == null,
                "a request racing teardown gets nothing");
        check(!core.holdsCachedText(), "worker wiped the cache on its way out");
        // After close, callbacks cannot reopen the bridge.
        core.onForegroundChanged(true);
        core.onWindowFocusChanged(true);
        check(!core.isForeground() && core.handleGetText(10234).status == ClipboardBridgeCore.STATUS_UNAVAILABLE,
                "closed stays closed");
        check(core.handleSetText("x".getBytes(StandardCharsets.UTF_8), 10234).status
                == ClipboardBridgeCore.STATUS_UNAVAILABLE, "closed refuses writes");
    }

    /** UID policy at the stream boundary: shell and root are served, other apps are refused unread. */
    private static void testPeerUidMatrix() throws IOException {
        FakeAndroidClipboard android = new FakeAndroidClipboard();
        android.setAndroidText("UID_CANARY", false);
        ClipboardBridgeCore core = new ClipboardBridgeCore(android, 10234, null);
        core.onWindowFocusChanged(true);
        int[] allowed = {10234, 2000, 0};
        int[] refused = {10235, 1000, 9999, 99000, -1, Integer.MAX_VALUE};
        for (int uid : allowed) {
            ByteArrayOutputStream out = new ByteArrayOutputStream();
            core.serveStream(uid, new ByteArrayInputStream(buildRequest(ClipboardBridgeCore.OP_GET_META, null)), out);
            ClipboardBridgeCore.Header h = ClipboardBridgeCore.decodeHeader(out.toByteArray());
            check(h != null && h.op == ClipboardBridgeCore.OP_GET_META_REPLY && h.status == ClipboardBridgeCore.STATUS_OK,
                    "uid " + uid + " served");
        }
        for (int uid : refused) {
            final AtomicBoolean touched = new AtomicBoolean();
            InputStream in = new InputStream() {
                @Override public int read() { touched.set(true); return -1; }
                @Override public int read(byte[] b, int o, int l) { touched.set(true); return -1; }
            };
            ByteArrayOutputStream out = new ByteArrayOutputStream();
            core.serveStream(uid, in, out);
            ClipboardBridgeCore.Header h = ClipboardBridgeCore.decodeHeader(out.toByteArray());
            check(!touched.get() && out.size() == ClipboardBridgeCore.HDR_SIZE && h != null
                    && h.status == ClipboardBridgeCore.STATUS_UNAUTHORIZED, "uid " + uid + " refused unread");
        }
        check(core.getRejectedPeers() == refused.length && core.getAcceptedPeers() == allowed.length, "peer counters");
        // A request with non-zero flags or an unknown op is a protocol error, not a read.
        byte[] bad = buildRequest(ClipboardBridgeCore.OP_GET_TEXT, null);
        bad[10] = 1;
        ByteArrayOutputStream out = new ByteArrayOutputStream();
        int reads = android.readCalls;
        core.serveStream(2000, new ByteArrayInputStream(bad), out);
        check(ClipboardBridgeCore.decodeHeader(out.toByteArray()).status == ClipboardBridgeCore.STATUS_BAD_REQUEST
                && android.readCalls == reads, "flagged request refused");
        out.reset();
        core.serveStream(2000, new ByteArrayInputStream(buildRequest(0x0042, null)), out);
        check(ClipboardBridgeCore.decodeHeader(out.toByteArray()).status == ClipboardBridgeCore.STATUS_BAD_REQUEST,
                "unknown op refused");
        // Empty and 256 KiB SET_TEXT payload boundaries over the stream.
        out.reset();
        core.serveStream(2000, new ByteArrayInputStream(buildRequest(ClipboardBridgeCore.OP_SET_TEXT, new byte[0])), out);
        check(ClipboardBridgeCore.decodeHeader(out.toByteArray()).status == ClipboardBridgeCore.STATUS_OK
                && android.mode == FakeAndroidClipboard.Mode.EMPTY, "empty SET clears over stream");
        byte[] max = new byte[ClipboardBridgeCore.MAX_TEXT_BYTES];
        Arrays.fill(max, (byte) 'q');
        out.reset();
        core.serveStream(2000, new ByteArrayInputStream(buildRequest(ClipboardBridgeCore.OP_SET_TEXT, max)), out);
        check(ClipboardBridgeCore.decodeHeader(out.toByteArray()).status == ClipboardBridgeCore.STATUS_OK
                && android.textBytes.length == max.length, "256 KiB SET over stream");
        core.close();
    }

    private static void testLiveCInterop(String cBinary, String socketPathStr) throws Exception {
        Path sockPath = Paths.get(socketPathStr);
        Files.deleteIfExists(sockPath);

        FakeAndroidClipboard android = new FakeAndroidClipboard();
        android.setAndroidText("Árvíz 🍐 https://yattee.stream/watch?v=1", false);
        CapturingLogger log = new CapturingLogger();
        ClipboardBridgeCore core = new ClipboardBridgeCore(android, 1000, log);
        core.onWindowFocusChanged(true);

        final AtomicBoolean stop = new AtomicBoolean(false);
        ServerSocketChannel server = ServerSocketChannel.open(StandardProtocolFamily.UNIX);
        try {
            server.bind(UnixDomainSocketAddress.of(sockPath));
            Thread srvThread = new Thread(() -> {
                while (!stop.get()) {
                    try (SocketChannel ch = server.accept()) {
                        InputStream in = Channels.newInputStream(ch);
                        OutputStream out = Channels.newOutputStream(ch);
                        core.serveStream(1000, in, out);
                    } catch (IOException ignored) {
                        if (stop.get()) break;
                    }
                }
            }, "java-iwpb-interop");
            srvThread.start();

            Process proc = new ProcessBuilder(cBinary, "--interop", socketPathStr)
                    .inheritIO().start();
            int exit = proc.waitFor();
            stop.set(true);
            server.close();
            srvThread.join(2000L);

            check(exit == 0, "live C client <-> Java ClipboardBridgeCore interop exited 0");
            check("https://aidoku.app/interop/ok?x=1".equals(android.lastWritten),
                  "Java backend received exact URL written by C client");
            check(!log.text().contains("Árvíz") && !log.text().contains("aidoku.app"),
                  "zero clipboard text logged during C <-> Java interop");
        } finally {
            server.close();
            core.close();
            Files.deleteIfExists(sockPath);
        }
    }

    public static void main(String[] args) throws Exception {
        testValidatorsAndUidPolicy();
        testFocusCacheToastHygieneAndPrivacy();
        testStreamFramingAuthAndTruncation();
        testForegroundGateAndPayloads();
        testSensitiveDenial();
        testBackendTimeout();
        testUiCallbacksNeverBlock();
        testPeerUidMatrix();
        if (args.length == 3 && "--c-client".equals(args[0])) {
            testLiveCInterop(args[1], args[2]);
        }
        System.out.println("ClipboardBridgeTest: PASS (" + checks + " checks)");
    }
}
