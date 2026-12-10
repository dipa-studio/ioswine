package org.ioswine.tests.surface;

import android.content.Context;
import android.hardware.display.DisplayManager;
import android.hardware.display.VirtualDisplay;
import android.os.Handler;
import android.os.Looper;
import android.view.Display;

/** Optional diagnostic for the existing own-content-only fixture. Never supplies display 0. */
final class PrivateTiming implements DisplayManager.DisplayListener, AutoCloseable {
    private final DisplayManager manager;
    private final Display display;
    private boolean closed;
    private static native void publish(int id, int mode, long periodNs);

    PrivateTiming(Context context, VirtualDisplay ownedDisplay) {
        display = ownedDisplay.getDisplay();
        if (Looper.myLooper() != Looper.getMainLooper() || !display.isValid() || display.getDisplayId() <= 0)
            throw new IllegalStateException("Expected a live private display on its owner Looper");
        manager = context.getSystemService(DisplayManager.class);
        manager.registerDisplayListener(this, new Handler(Looper.getMainLooper()));
        refresh();
    }

    private void refresh() {
        if (closed) return;
        if (display.isValid() && display.getState() == Display.STATE_ON) {
            Display.Mode mode = display.getMode();
            float hz = mode.getRefreshRate();
            if (mode.getModeId() > 0 && Float.isFinite(hz) && hz > 0) {
                publish(display.getDisplayId(), mode.getModeId(), Math.round(1e9 / hz));
                return;
            }
        }
        publish(-1, 0, 0);
    }

    public void onDisplayChanged(int id) { if (id == display.getDisplayId()) refresh(); }
    public void onDisplayAdded(int id) {}
    public void onDisplayRemoved(int id) { if (!closed && id == display.getDisplayId()) publish(-1, 0, 0); }
    public void close() {
        if (closed) return;
        closed = true;
        manager.unregisterDisplayListener(this);
        publish(-1, 0, 0);
    }
}
