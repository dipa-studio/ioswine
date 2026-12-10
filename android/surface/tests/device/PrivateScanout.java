package org.ioswine.tests.surface;

import android.view.Surface;

/** Device fixture only. Keep the library loaded until the private app_process exits. */
final class PrivateScanout {
    private PrivateScanout() {}

    // Call after the parent layer has been assigned to the private non-default display stack.
    // guestPid is the expected IWM peer PID (Process.myPid() for an in-process test guest).
    static native boolean attach(Surface parent, int guestPid, int canvasWidth, int canvasHeight);
    static native void stop(); // before releasing the Java Surface or virtual display
}
