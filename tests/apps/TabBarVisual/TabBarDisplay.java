package org.ioswine.tests.surface;

import android.content.Context;
import android.graphics.Bitmap;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.Paint;
import android.graphics.PixelFormat;
import android.hardware.display.DisplayManager;
import android.hardware.display.VirtualDisplay;
import android.media.Image;
import android.media.ImageReader;
import android.os.FileObserver;
import android.os.Handler;
import android.os.Looper;
import android.os.Process;
import android.os.SystemClock;
import android.system.Os;
import android.view.Display;
import android.view.Surface;
import android.view.SurfaceControl;

import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.nio.ByteBuffer;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.security.MessageDigest;
import java.util.Locale;

/** Read only this shell UID's non-mirrored ImageReader. The eight-pixel gutter is
 * an app/run/PID watermark outside the guest; saved PNGs contain only the guest. */
public final class TabBarDisplay {
    private static final int W = TabBarRequestGate.W, H = TabBarRequestGate.H,
        GUTTER = TabBarRequestGate.GUTTER, CELLS = TabBarRequestGate.CELLS;
    private static final long POLL_MS = 50L, DIAG_START_MS = 500L, DIAG_INTERVAL_MS = 1000L;
    private final File dir;
    private final String app, run;
    private final int guest, mark;
    private final Handler handler = new Handler(Looper.getMainLooper());
    private final ImageReader reader = ImageReader.newInstance(W, H + GUTTER, PixelFormat.RGBA_8888, 4);
    private final TabBarRequestGate<Image> gate;
    private VirtualDisplay display;
    private SurfaceControl parent, stripe;
    private Surface parentSurface, stripeSurface;
    private Surface output;
    private FileObserver requests;
    private boolean attached, closed;
    private int displayId, stack;
    private long lastDiagMs;
    private String lastMismatch = "none";

    private TabBarDisplay(File dir, String app, String run, int pid) throws Exception {
        this.dir = dir;
        this.app = app;
        this.run = run;
        guest = pid;
        byte[] hash = MessageDigest.getInstance("SHA-256")
            .digest((app + ":" + run + ":" + pid).getBytes(StandardCharsets.US_ASCII));
        mark = ByteBuffer.wrap(hash).getInt();
        gate = new TabBarRequestGate<>(dir, Image::close, this::postGutter, this::writeCapture);
    }

    private void finish(int code, String reason) {
        if (closed) return;
        closed = true;
        System.out.println("TabBar private receiver (" + app + "): " + reason);
        handler.removeCallbacksAndMessages(null);
        if (requests != null) requests.stopWatching();
        reader.setOnImageAvailableListener(null, null);
        gate.close();
        if (attached) PrivateScanout.stop();
        if (parentSurface != null) parentSurface.release();
        if (stripeSurface != null) stripeSurface.release();
        if (parent != null) parent.release();
        if (stripe != null) stripe.release();
        if (display != null) display.release();
        reader.close();
        System.exit(code);
    }

    private static int argb(ByteBuffer b, int idx) {
        return Color.argb(b.get(idx + 3) & 255, b.get(idx) & 255, b.get(idx + 1) & 255, b.get(idx + 2) & 255);
    }

    private void postGutter(int seq, int attempt) {
        Canvas canvas = stripeSurface.lockHardwareCanvas();
        try {
            Paint paint = new Paint();
            paint.setAntiAlias(false);
            paint.setDither(false);
            for (int i = 0; i < CELLS; ++i) {
                paint.setColor(TabBarRequestGate.cellColor(mark, i));
                canvas.drawRect(TabBarRequestGate.cellLeft(i), TabBarRequestGate.REQ_BAND_H,
                    TabBarRequestGate.cellRight(i), GUTTER, paint);
            }
            paint.setColor(TabBarRequestGate.requestColor(seq));
            canvas.drawRect(0, 0, W, TabBarRequestGate.REQ_BAND_H, paint);
            if (attempt > 0) {
                // Flip a tiny top-left corner away from both sample coordinates so
                // a bounded retry always submits genuinely distinct buffer pixels.
                paint.setColor(TabBarRequestGate.retryTickColor(attempt));
                canvas.drawRect(0, 0, 4, 1, paint);
            }
        } finally { stripeSurface.unlockCanvasAndPost(canvas); }
    }

    private void drain(ImageReader source) {
        if (closed) return;
        try {
            if (source != reader) throw new IOException("unowned or unexpected image");
            Image image = source.acquireLatestImage();
            gate.onImage(image, image == null ? 0L : image.getTimestamp(), SystemClock.elapsedRealtime());
        } catch (Exception e) { finish(1, e.toString()); }
    }

    private void wake() {
        drain(reader);
    }

    private void poll() {
        if (closed) return;
        drain(reader);
        if (closed) return;
        long now = SystemClock.elapsedRealtime();
        long waited = gate.waitingMs(now);
        if (waited >= DIAG_START_MS && now - lastDiagMs >= DIAG_INTERVAL_MS) {
            lastDiagMs = now;
            int state = display != null && display.getDisplay() != null ? display.getDisplay().getState() : -1;
            System.out.printf(Locale.ROOT,
                "TabBar wait seq=%d waited_ms=%d posts=%d frames=%d non_match=%d stale_stamp=%d last_mismatch=%s display_state=%d%n",
                gate.next(), waited, gate.postAttemptsForCurrent(), gate.framesSeen(),
                gate.rejectedNonMatch(), gate.rejectedStaleStamp(), lastMismatch, state);
        }
        if (gate.next() <= TabBarRequestGate.LIMIT) {
            handler.postDelayed(this::poll, POLL_MS);
        }
    }

    private boolean writeCapture(Image image, int seq, long stamp) throws Exception {
        Os.kill(guest, 0);
        Display current = display == null ? null : display.getDisplay();
        if (!new File(dir, "allow-" + guest).isDirectory() || !attached || current == null || !current.isValid() ||
            current.getDisplayId() != displayId || (current.getFlags() & Display.FLAG_PRIVATE) == 0 ||
            (Integer) Display.class.getMethod("getLayerStack").invoke(current) != stack ||
            display.getSurface() != output || !output.isValid() || image.getTimestamp() != stamp ||
            stamp > System.nanoTime() || image.getWidth() != W || image.getHeight() != H + GUTTER ||
            image.getPlanes().length != 1)
            throw new IOException("unowned or unexpected image");
        Image.Plane p = image.getPlanes()[0];
        ByteBuffer buf = p.getBuffer();
        int base = buf.position(), stride = p.getRowStride(), step = p.getPixelStride();
        if (step != 4 || stride < W * step || (long) base + (H + GUTTER - 1L) * stride + W * step > buf.limit())
            throw new IOException("invalid image plane");
        int gotReq = argb(buf, base + TabBarRequestGate.REQ_SAMPLE_Y * stride + (W / 2) * step);
        int wantReq = TabBarRequestGate.requestColor(seq);
        if (gotReq != wantReq) {
            lastMismatch = String.format(Locale.ROOT, "req=%08x!=%08x", gotReq, wantReq);
            return false;
        }
        for (int i = 0; i < CELLS; ++i) {
            int x = TabBarRequestGate.cellSampleX(i);
            int gotCell = argb(buf, base + TabBarRequestGate.MARK_SAMPLE_Y * stride + x * step);
            int wantCell = TabBarRequestGate.cellColor(mark, i);
            if (gotCell != wantCell) {
                lastMismatch = String.format(Locale.ROOT, "cell[%d]=%08x!=%08x", i, gotCell, wantCell);
                return false;
            }
        }
        File temp = new File(dir, "capture.pending"), out = new File(dir, "capture-" + seq + ".png");
        if (out.exists() || !temp.createNewFile()) throw new IOException("stale capture");
        int[] pixels = new int[W * H];
        MessageDigest raster = MessageDigest.getInstance("SHA-256");
        byte[] row = new byte[W * 4];
        ByteBuffer scan = buf.duplicate();
        for (int y = 0; y < H; ++y) {
            int pos = base + (GUTTER + y) * stride;
            scan.position(pos);
            scan.get(row);
            raster.update(row);
            for (int x = 0; x < W; ++x, pos += step) pixels[y * W + x] = argb(buf, pos);
        }
        Bitmap bitmap = Bitmap.createBitmap(pixels, W, H, Bitmap.Config.ARGB_8888);
        try (FileOutputStream stream = new FileOutputStream(temp)) {
            if (!bitmap.compress(Bitmap.CompressFormat.PNG, 100, stream)) throw new IOException("PNG write");
        } finally { bitmap.recycle(); }
        if (!temp.renameTo(out)) throw new IOException("PNG publish");
        // The receipt exposes provenance, not a guessed GPU frame ID.
        StringBuilder rgbHash = new StringBuilder(64);
        for (byte b : raster.digest()) rgbHash.append(String.format(Locale.ROOT, "%02x", b & 255));
        String meta = String.format(Locale.ROOT, "%s %s %d %d %d %d %d %08x %s\n", app, run, guest,
            displayId, stack, seq, stamp, mark, rgbHash);
        File tag = new File(dir, "meta.pending");
        if (!tag.createNewFile()) throw new IOException("stale metadata");
        Files.write(tag.toPath(), meta.getBytes(StandardCharsets.US_ASCII));
        File target = new File(dir, "capture-" + seq + ".meta");
        if (target.exists() || !tag.renameTo(target)) throw new IOException("metadata publish");
        lastMismatch = "none";
        lastDiagMs = 0L;
        return true;
    }

    private static Context shellContext() throws Exception {
        Class<?> at = Class.forName("android.app.ActivityThread");
        Object thread = at.getMethod("systemMain").invoke(null);
        Context system = (Context) at.getMethod("getSystemContext").invoke(thread);
        return system.createPackageContext("com.android.shell", 0);
    }

    private void start(Context context, int scale) throws Exception {
        // Register the ImageReader listener BEFORE creating the VirtualDisplay
        // and BEFORE posting startup surfaces so no onImageAvailable event is
        // dropped while listener == null (which could fill the BufferQueue and
        // stall SurfaceFlinger's VirtualDisplay output).
        reader.setOnImageAvailableListener(this::drain, handler);
        DisplayManager dm = context.getSystemService(DisplayManager.class);
        output = reader.getSurface();
        display = dm.createVirtualDisplay("ioswine-TabBar-" + app + "-" + run, W, H + GUTTER, 200, output,
            DisplayManager.VIRTUAL_DISPLAY_FLAG_OWN_CONTENT_ONLY | DisplayManager.VIRTUAL_DISPLAY_FLAG_PRESENTATION);
        if (display == null || display.getDisplay().getDisplayId() <= 0) throw new IOException("no own display");
        displayId = display.getDisplay().getDisplayId();
        if ((display.getDisplay().getFlags() & Display.FLAG_PRIVATE) == 0) throw new IOException("not a private display");
        stack = (Integer) Display.class.getMethod("getLayerStack").invoke(display.getDisplay());
        if (stack <= 0) throw new IOException("not a private stack");
        parent = new SurfaceControl.Builder()
            .setName("ioswine-TabBar-content-" + app + "-" + run).setBufferSize(W, H).setHidden(true).build();
        stripe = new SurfaceControl.Builder()
            .setName("ioswine-TabBar-watermark-" + app + "-" + run).setBufferSize(W, GUTTER).setHidden(true).build();
        parentSurface = new Surface(parent);
        stripeSurface = new Surface(stripe);
        try (SurfaceControl.Transaction tx = new SurfaceControl.Transaction()) {
            for (SurfaceControl layer : new SurfaceControl[]{parent, stripe}) {
                SurfaceControl.Transaction.class.getMethod("setLayerStack", SurfaceControl.class, int.class)
                    .invoke(tx, layer, stack);
                tx.setVisibility(layer, true);
            }
            tx.setPosition(parent, 0, GUTTER).setPosition(stripe, 0, 0).setLayer(stripe, 2).apply();
        }
        Canvas c = parentSurface.lockHardwareCanvas();
        try { c.drawColor(Color.BLACK); } finally { parentSurface.unlockCanvasAndPost(c); }
        postGutter(0, 0);
        if (!PrivateScanout.attach(parentSurface, guest, W * scale, H * scale))
            throw new IOException("scanout attach failed");
        attached = true;
        requests = new FileObserver(dir, FileObserver.CREATE | FileObserver.MOVED_TO) {
            @Override public void onEvent(int event, String path) {
                if (path == null || path.startsWith("request-")) handler.post(TabBarDisplay.this::wake);
            }
        };
        requests.startWatching();
        if (!new File(dir, "receiver.ready").createNewFile()) throw new IOException("stale ready");
        System.out.println("owned display=" + displayId + " stack=" + stack
            + " app=" + app + " run=" + run + " guest=" + guest);
        handler.post(this::poll);
        handler.postDelayed(() -> finish(1, "120 s bound"), 120000);
        Looper.loop();
    }

    public static void main(String[] args) throws Exception {
        if (args.length != 4 || Process.myUid() != 2000 ||
            !("aidoku".equals(args[0]) || "feather".equals(args[0]) || "yattee".equals(args[0])) ||
            !args[1].matches("[0-9a-f]{16}"))
            throw new IllegalArgumentException();
        String app = args[0], run = args[1];
        int pid = Integer.parseInt(args[2]), scale = Integer.parseInt(args[3]);
        File dir = new File("/data/local/tmp/ioswine/tabbar-" + app + "-" + run);
        if (pid <= 1 || (scale != 3 && scale != 4) || !dir.equals(dir.getCanonicalFile()) ||
            Os.stat(dir.getPath()).st_uid != 2000 || (Os.stat(dir.getPath()).st_mode & 0777) != 0700 ||
            !new File(dir, "allow-" + pid).isDirectory())
            throw new IllegalArgumentException("no run-specific grant");
        System.load(new File(dir, "libscanout-test.so").getPath());
        Looper.prepareMainLooper();
        TabBarDisplay test = new TabBarDisplay(dir, app, run, pid);
        try { test.start(shellContext(), scale); } catch (Exception e) { test.finish(1, e.toString()); }
    }
}
