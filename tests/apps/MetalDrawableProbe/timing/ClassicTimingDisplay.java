package org.ioswine.tests.surface;

import android.content.Context;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.ImageFormat;
import android.hardware.HardwareBuffer;
import android.hardware.display.DisplayManager;
import android.hardware.display.VirtualDisplay;
import android.hardware.display.VirtualDisplayConfig;
import android.media.Image;
import android.media.ImageReader;
import android.os.Handler;
import android.os.HandlerThread;
import android.os.Looper;
import android.os.PowerManager;
import android.os.Process;
import android.os.SystemClock;
import android.view.Display;
import android.view.Surface;
import android.view.SurfaceControl;
import java.io.File;
import java.io.IOException;
import java.util.Locale;
import java.util.concurrent.atomic.AtomicLong;

/** Independent non-mirroring sink: opaque hardware images are only acquired and released. */
public final class ClassicTimingDisplay {
    private final File dir;
    private final int guest, width, height, seconds;
    private final String run;
    private final Handler handler = new Handler(Looper.getMainLooper());
    private VirtualDisplay owned;
    private PrivateTiming timing;
    private SurfaceControl parent;
    private Surface surface;
    private ImageReader sink;
    private HandlerThread sinkThread;
    private PowerManager.WakeLock wakeLock;
    private long wakeStartOffsetNs;
    private int displayId, modeId;
    private long generation;
    private static native long activeGeneration();
    private boolean attached;
    private final AtomicLong acquisitions = new AtomicLong();

    private ClassicTimingDisplay(File dir, int guest, int scale, int seconds) {
        this.dir = dir; this.guest = guest; this.seconds = seconds;
        run = dir.getName().substring("iwct-".length());
        width = 360*scale; height = 800*scale;
    }

    private Display.Mode mode() {
        Display d = owned.getDisplay();
        Display.Mode mode = d.getMode();
        if (!d.isValid() || d.getDisplayId() != displayId || d.getState() != Display.STATE_ON ||
                mode.getModeId() <= 0 || (modeId > 0 && modeId != mode.getModeId()) ||
                mode.getPhysicalWidth() != width || mode.getPhysicalHeight() != height ||
                !(Math.abs(mode.getRefreshRate()-60f) < .25f) || !(Math.abs(d.getRefreshRate()-60f) < .25f))
            throw new IllegalStateException("owned display missing, resized or not in requested 60 Hz mode");
        return mode;
    }

    private synchronized void releaseWakeLock() {
        if (wakeLock == null) return;
        try {
            if (wakeLock.isHeld()) wakeLock.release();
        } finally {
            wakeLock = null;
            long bootNs = SystemClock.elapsedRealtimeNanos();
            long monoNs = SystemClock.uptimeNanos();
            long offsetNs = bootNs - monoNs;
            System.out.printf(Locale.ROOT,
                    "private timing wakelock=released boot_ns=%d mono_ns=%d offset_ns=%d suspend_delta_ns=%d%n",
                    bootNs, monoNs, offsetNs, offsetNs - wakeStartOffsetNs);
        }
    }

    private void close() {
        try {
            if (timing != null) timing.close();
            if (attached) PrivateScanout.stop();
            if (surface != null) surface.release();
            if (parent != null) parent.release();
            if (owned != null) owned.release();
            if (sink != null) sink.close();
            if (sinkThread != null) {
                sinkThread.quitSafely();
                sinkThread = null;
            }
        } finally {
            releaseWakeLock();
        }
    }

    private void checkDone() {
        mode();
        long active = activeGeneration();
        if (generation == 0 && active != 0) {
            generation = active;
            System.out.printf(Locale.ROOT, "private timing bound generation=%016x boot_ns=%d%n",
                    generation, SystemClock.elapsedRealtimeNanos());
        } else if (active != generation) {
            throw new IllegalStateException("bound private scanout generation revoked");
        }
        if (new File(dir, "timing.stop").isFile()) {
            System.out.printf(Locale.ROOT, "private timing stopped display=%d owner=%d acquisitions=%d generation=%016x boot_ns=%d%n",
                    displayId, Process.myPid(), acquisitions.get(), generation, SystemClock.elapsedRealtimeNanos());
            close();
            System.exit(0);
        }
        handler.postDelayed(this::checkDone, 250);
    }

    private void run(Context context) throws Exception {
        PowerManager pm = context.getSystemService(PowerManager.class);
        if (pm == null) throw new IllegalStateException("PowerManager unavailable");
        // CPU-only partial wake lock: prevents kernel deep-sleep suspends while
        // the physical screen remains off. Never wakes or turns on the screen.
        long wakeTimeoutMs = (seconds + 135) * 1000L;
        wakeLock = pm.newWakeLock(PowerManager.PARTIAL_WAKE_LOCK, "ioswine:classic-timing-" + run);
        wakeLock.setReferenceCounted(false);
        Runtime.getRuntime().addShutdownHook(new Thread(this::releaseWakeLock, "ioswine-wakelock-release"));
        try {
            wakeLock.acquire(wakeTimeoutMs);
            long wakeBootNs = SystemClock.elapsedRealtimeNanos();
            long wakeMonoNs = SystemClock.uptimeNanos();
            wakeStartOffsetNs = wakeBootNs - wakeMonoNs;
            System.out.printf(Locale.ROOT,
                    "private timing wakelock=partial timeout_ms=%d boot_ns=%d mono_ns=%d offset_ns=%d%n",
                    wakeTimeoutMs, wakeBootNs, wakeMonoNs, wakeStartOffsetNs);
            sink = ImageReader.newInstance(width, height, ImageFormat.PRIVATE, 3, HardwareBuffer.USAGE_GPU_SAMPLED_IMAGE);
            sinkThread = new HandlerThread("ioswine-sink");
            sinkThread.start();
            Handler sinkHandler = new Handler(sinkThread.getLooper());
            VirtualDisplayConfig config = new VirtualDisplayConfig.Builder("ioswine-private-" + Process.myPid(), width, height, 200)
                    .setFlags(DisplayManager.VIRTUAL_DISPLAY_FLAG_OWN_CONTENT_ONLY | DisplayManager.VIRTUAL_DISPLAY_FLAG_PRESENTATION)
                    .setSurface(sink.getSurface()).setRequestedRefreshRate(60f).build();
            owned = context.getSystemService(DisplayManager.class).createVirtualDisplay(config);
            if (owned == null) throw new IllegalStateException("private virtual display unavailable");
            Display d = owned.getDisplay();
            displayId = d.getDisplayId();
            int stack = (Integer)Display.class.getMethod("getLayerStack").invoke(d);
            if (displayId <= 0 || stack <= 0 || (d.getFlags() & Display.FLAG_PRIVATE) == 0)
                throw new IllegalStateException("refusing non-private display/stack");
            Display.Mode m = mode();
            modeId = m.getModeId();
            parent = new SurfaceControl.Builder().setName("ioswine-private-parent-" + Process.myPid())
                    .setBufferSize(width, height).setHidden(true).build();
            surface = new Surface(parent);
            sink.setOnImageAvailableListener(reader -> {
                try (Image image = reader.acquireLatestImage()) { if (image != null) acquisitions.incrementAndGet(); }
            }, sinkHandler);
            try (SurfaceControl.Transaction t = new SurfaceControl.Transaction()) {
                SurfaceControl.Transaction.class.getMethod("setLayerStack", SurfaceControl.class, int.class).invoke(t, parent, stack);
                t.setVisibility(parent, true).apply();
            }
            Canvas canvas = surface.lockHardwareCanvas();
            try { canvas.drawColor(Color.BLACK); } finally { surface.unlockCanvasAndPost(canvas); }
            attached = PrivateScanout.attach(surface, guest, width, height);
            if (!attached) throw new IllegalStateException("private scanout attach failed");
            timing = new PrivateTiming(context, owned);
            System.out.printf(Locale.ROOT, "private timing ready run=%s display=%d stack=%d owner=%d guest=%d mode=%d " +
                    "size=%dx%d requested_hz=%.3f mode_hz=%.3f boot_ns=%d%n", run, displayId, stack, Process.myPid(),
                    guest, modeId, width, height, config.getRequestedRefreshRate(), m.getRefreshRate(), SystemClock.elapsedRealtimeNanos());
            if (!new File(dir, "receiver.ready").createNewFile()) throw new IOException("stale receiver");
            handler.post(this::checkDone);
            handler.postDelayed(() -> { throw new IllegalStateException("private timing deadline"); }, (seconds+125)*1000L);
            Looper.loop();
        } finally { close(); }
    }

    public static void main(String[] args) throws Exception {
        if (Process.myUid() != 2000 || args.length != 4) throw new IllegalArgumentException("shell UID; stage guest scale seconds");
        File dir = new File(args[0]).getCanonicalFile();
        int guest = Integer.parseInt(args[1]), scale = Integer.parseInt(args[2]), seconds = Integer.parseInt(args[3]);
        if (!dir.isDirectory() || !"/data/local/tmp/ioswine".equals(dir.getParent()) || !dir.getName().matches("iwct-[0-9a-f]{12}") || guest <= 1 ||
                (scale != 3 && scale != 4) || (seconds != 60 && seconds != 600)) throw new IllegalArgumentException("invalid private run");
        Looper.prepareMainLooper();
        System.load(new File(dir,"libscanout-test.so").getPath());
        new ClassicTimingDisplay(dir, guest, scale, seconds).run(PrivateDisplay.shellContext());
    }
}
