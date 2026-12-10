package org.ioswine.tests.surface;

import java.io.File;
import java.util.function.Consumer;

/** Only called on the receiver Looper. Keep at most one acquired, immutable
 * image between a real composition and a later request. Never reissue it. */
final class RequestedImage<T> {
    interface Writer<T> { boolean publish(T image, int request, long stamp) throws Exception; }
    private final File stage;
    private final boolean timed;
    private final Consumer<T> release;
    private final Writer<T> writer;
    private T latest;
    private long newestStamp;
    private int next = 1;
    private boolean closed;

    RequestedImage(File stage, boolean timed, Consumer<T> release, Writer<T> writer) {
        this.stage = stage; this.timed = timed; this.release = release; this.writer = writer;
    }

    void update(T incoming, long stamp) throws Exception {
        if (closed || next > 24 || (timed && new File(stage, "granted-once").isDirectory())) {
            close();
            if (incoming != null) release.accept(incoming);
            return;
        }
        if (incoming != null) {
            discard();
            if (stamp <= newestStamp) { release.accept(incoming); return; }
            latest = incoming;
            newestStamp = stamp;
        }
        if (latest != null && new File(stage, "request-"+next).isDirectory()) {
            try {
                if (writer.publish(latest, next, newestStamp)) ++next;
            } finally { discard(); }
        }
    }

    private void discard() {
        if (latest != null) release.accept(latest);
        latest = null;
    }

    void close() { closed = true; discard(); }
}
