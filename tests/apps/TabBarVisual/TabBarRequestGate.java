package org.ioswine.tests.surface;

import java.io.File;
import java.util.function.Consumer;

/** Single-threaded (receiver Looper) request coordinator for TabBarDisplay.
 *
 * Keeps ImageReader drained even when no request is active so startup/idle
 * compositions cannot fill the BufferQueue and stall SurfaceFlinger. When
 * request-<next> appears, posts the external gutter sequence stripe (retrying
 * at a bounded interval if a composition is dropped or coalesced) and accepts
 * only a freshly composited image with a strictly increasing timestamp whose
 * gutter matches request-<next> and the run/PID watermark. */
final class TabBarRequestGate<T> {
    static final int W = 360, H = 800, GUTTER = 8, CELLS = 32, LIMIT = 24;
    static final int REQ_BAND_H = 3, REQ_SAMPLE_Y = 1, MARK_SAMPLE_Y = 5;
    static final long RETRY_MS = 250L;

    interface GutterPoster {
        void post(int seq, int attempt) throws Exception;
    }

    interface Writer<T> {
        /** Validate ownership + gutter(seq) + watermark and publish capture-<seq>.{png,meta}.
         * Returns true if published, false if the image does not yet match seq/watermark. */
        boolean publish(T image, int seq, long stamp) throws Exception;
    }

    private final File stage;
    private final int limit;
    private final long retryMs;
    private final Consumer<T> release;
    private final GutterPoster poster;
    private final Writer<T> writer;

    private int next = 1;
    private int postedSeq;
    private int postAttempt;
    private long lastPostMs;
    private long waitStartMs;
    private boolean waiting;
    private long lastStamp;
    private long framesSeen;
    private long rejectedNonMatch;
    private long rejectedStaleStamp;
    private boolean closed;

    TabBarRequestGate(File stage, Consumer<T> release, GutterPoster poster, Writer<T> writer) {
        this(stage, LIMIT, RETRY_MS, release, poster, writer);
    }

    TabBarRequestGate(File stage, int limit, long retryMs,
                      Consumer<T> release, GutterPoster poster, Writer<T> writer) {
        this.stage = stage;
        this.limit = limit;
        this.retryMs = retryMs;
        this.release = release;
        this.poster = poster;
        this.writer = writer;
    }

    static int cellColor(int mark, int index) {
        return ((mark >>> index) & 1) != 0 ? 0xff00e020 : 0xfff000a0;
    }

    static int requestColor(int seq) {
        return 0xff000000 | ((seq & 0xff) << 16) | (75 << 8) | 165;
    }

    static int retryTickColor(int attempt) {
        return 0xff000000 | (((attempt * 37) & 0xff) << 16) | (195 << 8) | 45;
    }

    static int cellLeft(int index) { return index * W / CELLS; }
    static int cellRight(int index) { return (index + 1) * W / CELLS; }
    static int cellSampleX(int index) { return (cellLeft(index) + cellRight(index)) / 2; }

    int next() { return next; }
    int postAttemptsForCurrent() { return postedSeq == next ? postAttempt + 1 : 0; }
    long framesSeen() { return framesSeen; }
    long rejectedNonMatch() { return rejectedNonMatch; }
    long rejectedStaleStamp() { return rejectedStaleStamp; }

    long waitingMs(long nowMs) {
        return waiting && postedSeq == next ? Math.max(0L, nowMs - waitStartMs) : 0L;
    }

    private boolean requestReady(int seq) {
        return seq <= limit && new File(stage, "request-" + seq).isDirectory();
    }

    private void ensurePosted(long nowMs) throws Exception {
        if (closed || !requestReady(next)) return;
        if (postedSeq != next) {
            poster.post(next, 0);
            postedSeq = next;
            postAttempt = 0;
            lastPostMs = nowMs;
            waitStartMs = nowMs;
            waiting = true;
        } else if (nowMs - lastPostMs >= retryMs) {
            int attempt = postAttempt + 1;
            poster.post(next, attempt);
            postAttempt = attempt;
            lastPostMs = nowMs;
        }
    }

    void onImage(T incoming, long stamp, long nowMs) throws Exception {
        if (incoming == null) {
            ensurePosted(nowMs);
            return;
        }
        try {
            ++framesSeen;
            if (closed || !requestReady(next)) return;
            if (postedSeq != next) {
                // Request appeared before FileObserver/poll ran; trigger the fresh
                // gutter composition now and do not publish this pre-request image.
                ensurePosted(nowMs);
                return;
            }
            if (stamp <= 0L || stamp <= lastStamp) {
                ++rejectedStaleStamp;
                ensurePosted(nowMs);
                return;
            }
            if (!writer.publish(incoming, next, stamp)) {
                ++rejectedNonMatch;
                ensurePosted(nowMs);
                return;
            }
            lastStamp = stamp;
            ++next;
            waiting = false;
        } finally {
            release.accept(incoming);
        }
        // If request-<next> already exists on disk, arm its gutter immediately.
        ensurePosted(nowMs);
    }

    void close() {
        closed = true;
        waiting = false;
    }
}
