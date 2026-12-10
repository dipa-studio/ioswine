package org.ioswine.tests.surface;

import android.content.Context;
import android.graphics.Bitmap;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.PixelFormat;
import android.hardware.display.DisplayManager;
import android.hardware.display.VirtualDisplay;
import android.hardware.display.VirtualDisplayConfig;
import android.media.Image;
import android.media.ImageReader;
import android.os.Handler;
import android.os.Looper;
import android.os.Process;
import android.os.SystemClock;
import android.view.Display;
import android.view.Surface;
import android.view.SurfaceControl;

import java.io.BufferedReader;
import java.io.File;
import java.io.FileOutputStream;
import java.io.FileReader;
import java.io.IOException;
import java.nio.ByteBuffer;
import java.util.Locale;

/** Output consumer for the bounded private run. Only the guest supplies colored content. */
public final class PacedDisplay {
    private static final int W = 360, H = 800;
    private final File dir;
    private final int pid, tag;
    private final boolean visual;
    private final Handler handler = new Handler(Looper.getMainLooper());
    private final ImageReader reader = ImageReader.newInstance(W, H, PixelFormat.RGBA_8888, 3);
    private int lastSeq, acquired, duplicates, midSeq;
    private long firstAt;
    private Image lastImage;
    private VirtualDisplay display;
    private DisplayManager manager;
    private DisplayManager.DisplayListener listener;
    private float requestedHz;
    private SurfaceControl layer;
    private Surface surface;
    // Optional build-time private diagnostic. The ordinary receiver has no such native entry.
    private static native void setPhaseDisplay(int id);

    private PacedDisplay(File dir, int pid, int tag, boolean visual) {
        this.dir = dir; this.pid = pid; this.tag = tag; this.visual = visual;
    }

    private static int argb(ByteBuffer data, int offset) {
        return Color.argb(data.get(offset+3)&255, data.get(offset)&255, data.get(offset+1)&255, data.get(offset+2)&255);
    }

    private static int digit(int value, int base, int step) {
        int d = (value - base + step/2) / step;
        return d < 0 || d > 15 || Math.abs(value - base - step*d) > 1 ? -1 : d;
    }

    /* The high 12 bits come from the clear. The scissored PSO tile supplies an
     * independent low byte (four bits overlap) and a 16-bit run-specific RGB. */
    private int sequence(Image image) {
        if (image.getWidth() != W || image.getHeight() != H || image.getFormat() != PixelFormat.RGBA_8888 ||
                image.getPlanes().length != 1) throw new IllegalStateException("unexpected consumer image");
        Image.Plane plane = image.getPlanes()[0];
        ByteBuffer data = plane.getBuffer();
        int base = data.position(), stride = plane.getRowStride();
        if (plane.getPixelStride() != 4 || stride < 4*W || (long)(H-1)*stride + 4*W > data.remaining())
            throw new IllegalStateException("unexpected consumer layout");
        int bg = argb(data, base + stride*2 + 8);
        int r = digit(Color.red(bg), 16, 6), g = digit(Color.green(bg), 20, 8), b = digit(Color.blue(bg), 32, 8);
        if (Color.alpha(bg) != 255 || r < 0 || g < 0 || b < 0) return 0;
        int high = (r << 12) | (g << 8) | (b << 4);
        int row = (high >> 6) & 3;
        int y = (20 + row*18) * (H/100);
        for (int col = 0; col < 64; ++col) {
            int x = (5+col)*(W/90) + W/180;
            int c = argb(data, base + y*stride + x*4);
            if (Color.alpha(c) != 255 || Math.abs(Color.red(c) - (180 + 4*(tag >> 12))) > 1 ||
                    Math.abs(Color.green(c) - 4*((tag >> 6) & 63)) > 1 || Math.abs(Color.blue(c) - 4*(tag & 63)) > 1) continue;
            int pos = row*64 + ((row & 1) == 0 ? col : 63-col);
            int seq = high | (pos & 15);
            return (seq & 255) == pos ? seq : 0;
        }
        return 0;
    }

    private void save(Image image, String file, int seq) throws IOException {
        Image.Plane p = image.getPlanes()[0];
        ByteBuffer data = p.getBuffer();
        int[] pixels = new int[W*H];
        for (int y = 0; y < H; ++y) {
            int offset = data.position() + y*p.getRowStride();
            for (int x = 0; x < W; ++x) pixels[y*W+x] = argb(data, offset+4*x);
        }
        File path = new File(dir, file);
        if (!path.createNewFile()) throw new IOException("stale " + path);
        Bitmap bitmap = Bitmap.createBitmap(pixels, W, H, Bitmap.Config.ARGB_8888);
        try (FileOutputStream stream = new FileOutputStream(path)) {
            if (!bitmap.compress(Bitmap.CompressFormat.PNG, 100, stream)) throw new IOException("PNG encode failed");
        } finally { bitmap.recycle(); }
        System.out.println("private image=" + file + " seq=" + seq);
    }

    private void onImage(ImageReader source) {
        Image image = source.acquireLatestImage();
        if (image == null) return;
        try {
            ++acquired;
            if (!visual) return; // consume/release only: no getPlanes, pixel sampling, per-frame output or PNG
            int seq = sequence(image);
            if (seq == 0 && lastSeq == 0) return; // initial black parent
            if (seq < lastSeq) throw new IllegalStateException("unrecognized or reversed content after " + lastSeq);
            if (seq == lastSeq) { ++duplicates; return; }
            if (lastSeq == 0) {
                firstAt = SystemClock.elapsedRealtime();
                save(image, "first.png", seq);
            } else if (midSeq == 0 && SystemClock.elapsedRealtime() - firstAt >= 3500) {
                midSeq = seq;
                save(image, "middle.png", seq);
            }
            System.out.println("private content=" + seq);
            lastSeq = seq;
            if (lastImage != null) lastImage.close();
            lastImage = image; // one held Image, two free for acquireLatestImage, visual run only
            image = null;
        } catch (IOException e) { throw new IllegalStateException(e); }
        finally { if (image != null) image.close(); }
    }

    private void checkEnd() {
        File done = new File(dir, "guest.done");
        if (done.isFile()) {
            try (BufferedReader in = new BufferedReader(new FileReader(done))) {
                int finalSeq = Integer.parseInt(in.readLine());
                if (!visual || finalSeq == lastSeq) {
                    if (visual) {
                        if (midSeq == 0 || midSeq == lastSeq) throw new IOException("missing separate middle/final content");
                        save(lastImage, "last.png", lastSeq);
                    }
                    logRates("end");
                    System.out.println("private end acquired=" + acquired + " last=" + lastSeq + " duplicates=" + duplicates);
                    close();
                    System.exit(0); // app_process's main Looper cannot quit
                    return;
                }
            } catch (IOException e) { throw new IllegalStateException(e); }
        }
        handler.postDelayed(this::checkEnd, 250);
    }

    private void close() {
        if (listener != null) {
            manager.unregisterDisplayListener(listener);
            listener = null;
        }
        reader.setOnImageAvailableListener(null, null);
        if (lastImage != null) {
            lastImage.close();
            lastImage = null;
        }
        PrivateScanout.stop();
        if (surface != null) surface.release();
        if (layer != null) layer.release();
        if (display != null) display.release();
        reader.close();
    }

    private void logRates(String phase) {
        Display d = display.getDisplay();
        if (!d.isValid()) throw new IllegalStateException("private display removed");
        Display.Mode mode = d.getMode();
        // Contrast simultaneous logical-display metadata. Never create a Surface on display 0.
        String primary = "primary=unavailable";
        try {
            Display p = manager.getDisplay(Display.DEFAULT_DISPLAY);
            if (p != null && p.isValid()) {
                Display.Mode m = p.getMode();
                primary = String.format(Locale.ROOT, "primary_mode_id=%d primary_mode_hz=%.3f primary_refresh_hz=%.3f",
                        m.getModeId(), m.getRefreshRate(), p.getRefreshRate());
            }
        } catch (SecurityException ignored) { /* Private measurements do not depend on primary display access. */ }
        System.out.printf(Locale.ROOT, "private rates phase=%s time_ns=%d display=%d requested_hz=%.3f " +
                "mode_id=%d size=%dx%d mode_hz=%.3f refresh_hz=%.3f %s%n", phase, SystemClock.elapsedRealtimeNanos(),
                d.getDisplayId(), requestedHz, mode.getModeId(), mode.getPhysicalWidth(), mode.getPhysicalHeight(),
                mode.getRefreshRate(), d.getRefreshRate(), primary);
    }

    private void run(Context context, boolean request60) throws Exception {
        manager = context.getSystemService(DisplayManager.class);
        VirtualDisplayConfig.Builder builder = new VirtualDisplayConfig.Builder("ioswine-paced-" + Process.myPid(), W, H, 200)
                .setSurface(reader.getSurface()).setFlags(DisplayManager.VIRTUAL_DISPLAY_FLAG_OWN_CONTENT_ONLY |
                        DisplayManager.VIRTUAL_DISPLAY_FLAG_PRESENTATION);
        if (request60) builder.setRequestedRefreshRate(60f);
        VirtualDisplayConfig config = builder.build();
        requestedHz = config.getRequestedRefreshRate(); // actual request, separate from Display.Mode and observed cadence
        display = manager.createVirtualDisplay(config);
        if (display == null) throw new IllegalStateException("no own-content display");
        Display d = display.getDisplay();
        int stack = (Integer)Display.class.getMethod("getLayerStack").invoke(d);
        if (d.getDisplayId() <= Display.DEFAULT_DISPLAY || (d.getFlags() & Display.FLAG_PRIVATE) == 0 || stack <= 0)
            throw new IllegalStateException("refusing non-private display/stack");
        System.out.printf("private display=%d stack=%d guest=%d tag=%04x mode=%s viewport=360x800%n",
                d.getDisplayId(), stack, pid, tag, visual ? "visual" : "timing");
        listener = new DisplayManager.DisplayListener() {
            @Override public void onDisplayAdded(int id) {}
            @Override public void onDisplayRemoved(int id) {
                if (id == d.getDisplayId()) throw new IllegalStateException("private display removed during run");
            }
            @Override public void onDisplayChanged(int id) {
                if (id == d.getDisplayId() || id == Display.DEFAULT_DISPLAY) logRates("change");
            }
        };
        manager.registerDisplayListener(listener, handler);
        logRates("start");
        layer = new SurfaceControl.Builder().setName("ioswine-paced-parent-" + Process.myPid())
                .setBufferSize(W, H).setHidden(true).build();
        surface = new Surface(layer);
        try {
            reader.setOnImageAvailableListener(this::onImage, handler);
            try (SurfaceControl.Transaction tx = new SurfaceControl.Transaction()) {
                SurfaceControl.Transaction.class.getMethod("setLayerStack", SurfaceControl.class, int.class).invoke(tx, layer, stack);
                tx.setVisibility(layer, true).apply();
            }
            Canvas parent = surface.lockHardwareCanvas();
            try { parent.drawColor(Color.BLACK); } finally { surface.unlockCanvasAndPost(parent); }
            if (!PrivateScanout.attach(surface, pid, W, H)) throw new IllegalStateException("private scanout attach failed");
            try { setPhaseDisplay(d.getDisplayId()); }
            catch (UnsatisfiedLinkError disabled) { /* ordinary non-instrumented receiver */ }
            if (!new File(dir, "receiver.ready").createNewFile()) throw new IOException("stale receiver");
            handler.post(this::checkEnd);
            handler.postDelayed(() -> { throw new IllegalStateException("private output deadline; last content=" + lastSeq); }, 65000);
            Looper.loop();
        } finally { close(); }
    }

    public static void main(String[] args) throws Exception {
        if (Process.myUid() != 2000 || (args.length != 4 && args.length != 5))
            throw new IllegalArgumentException("shell UID, stage pid tag mode [default|60]");
        String refresh = args.length == 5 ? args[4] : "default";
        File dir = new File(args[0]).getCanonicalFile();
        int pid = Integer.parseInt(args[1]);
        if (!dir.isDirectory() || !"/data/local/tmp/ioswine".equals(dir.getParent()) || pid <= 1 ||
                !args[2].matches("[0-9a-f]{4}") || !(args[3].equals("visual") || args[3].equals("timing")) ||
                !(refresh.equals("default") || refresh.equals("60")))
            throw new IllegalArgumentException("invalid private stage or mode");
        Looper.prepareMainLooper();
        Class<?> at = Class.forName("android.app.ActivityThread");
        Object thread = at.getMethod("systemMain").invoke(null);
        Context system = (Context)at.getMethod("getSystemContext").invoke(thread);
        System.load(new File(dir, "libscanout-test.so").getPath());
        new PacedDisplay(dir, pid, Integer.parseInt(args[2],16), args[3].equals("visual"))
                .run(system.createPackageContext("com.android.shell", 0), refresh.equals("60"));
    }
}
