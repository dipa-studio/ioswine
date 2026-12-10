package org.ioswine.tests.surface;

import android.content.Context;
import android.graphics.Bitmap;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.HardwareBufferRenderer;
import android.graphics.PixelFormat;
import android.graphics.RenderNode;
import android.hardware.HardwareBuffer;
import android.hardware.display.DisplayManager;
import android.hardware.display.VirtualDisplay;
import android.media.Image;
import android.media.ImageReader;
import android.os.Handler;
import android.os.Looper;
import android.os.Process;
import android.view.Display;
import android.view.Surface;
import android.view.SurfaceControl;

import java.io.File;
import java.io.FileOutputStream;
import java.nio.ByteBuffer;
import java.time.Duration;

/** Test-only SurfaceFlinger output. Never attaches to or mirrors the user's default display. */
public final class PrivateDisplay {
    private static final int WIDTH = 360;
    private static final int HEIGHT = 800;
    private final Handler handler = new Handler(Looper.getMainLooper());
    private final File out;
    private final ImageReader reader = ImageReader.newInstance(WIDTH, HEIGHT, PixelFormat.RGBA_8888, 3);
    private VirtualDisplay display;
    private SurfaceControl layer;
    private Surface surface;
    private HardwareBufferRenderer renderer;
    private HardwareBuffer store;
    private boolean scanout;
    private boolean finished;
    private int guestPid;
    private int guestFrames;
    private boolean classic;
    private ProbeImages toolbarImages;

    private PrivateDisplay(File out) { this.out = out; }

    private static native boolean presentBuffer(HardwareBuffer buffer);
    private static native void closeProducer();

    private void finish(boolean success, String message) {
        if (finished) return;
        finished = true;
        System.out.println(message);
        reader.setOnImageAvailableListener(null, null);
        if (scanout) {
            closeProducer();
            PrivateScanout.stop();
        }
        if (renderer != null) renderer.close();
        if (store != null) store.close();
        if (surface != null) surface.release();
        if (layer != null) layer.release();
        if (display != null) display.release();
        reader.close();
        System.exit(success ? 0 : 1);
    }

    private static boolean swatch(Image.Plane plane, int x, int y, int color) {
        ByteBuffer pixels = plane.getBuffer();
        int p = pixels.position() + y * plane.getRowStride() + x * plane.getPixelStride();
        return (pixels.get(p) & 255) == Color.red(color) && (pixels.get(p + 1) & 255) == Color.green(color)
                && (pixels.get(p + 2) & 255) == Color.blue(color);
    }

    private void frame(ImageReader source) {
        if (toolbarImages != null) {
            try {
                if (toolbarImages.onImage()) finish(true, "PASS: three distinct classic guest patterns on private display");
            } catch (Exception e) { finish(false, "Classic image capture failed: " + e); }
            return;
        }
        try (Image image = source.acquireLatestImage()) {
            if (image == null || image.getPlanes().length != 1) return;
            Image.Plane plane = image.getPlanes()[0];
            if (plane.getPixelStride() != 4) return;
            int left = Color.RED, right = Color.CYAN;
            if (guestPid > 0) {
                if (guestFrames >= 2) return;
                left = guestFrames == 0 ? Color.CYAN : Color.MAGENTA;
                right = guestFrames == 0 ? Color.CYAN : Color.YELLOW;
            }
            if (!swatch(plane, WIDTH / 4, HEIGHT / 2, left) || !swatch(plane, WIDTH * 3 / 4, HEIGHT / 2, right)) return;
            // Verify the colors in the consumer image before saving it. Earlier black
            // frames from initial display or layer creation are not evidence.
            int[] rgba = new int[WIDTH * HEIGHT];
            ByteBuffer pixels = plane.getBuffer();
            for (int y = 0; y < HEIGHT; y++) {
                int p = pixels.position() + y * plane.getRowStride();
                for (int x = 0; x < WIDTH; x++, p += 4) {
                    rgba[y * WIDTH + x] = Color.argb(pixels.get(p + 3) & 255, pixels.get(p) & 255,
                            pixels.get(p + 1) & 255, pixels.get(p + 2) & 255);
                }
            }
            Bitmap bitmap = Bitmap.createBitmap(rgba, WIDTH, HEIGHT, Bitmap.Config.ARGB_8888);
            String filename = guestPid > 0 ? "guest-" + (guestFrames + 1) + ".png" : "private-display.png";
            try (FileOutputStream f = new FileOutputStream(new File(out, filename))) {
                if (!bitmap.compress(Bitmap.CompressFormat.PNG, 100, f)) throw new IllegalStateException("PNG");
            } finally { bitmap.recycle(); }
            if (guestPid == 0) {
                finish(true, "PASS: private virtual display composed " + (scanout ? "the IWC1 hardware buffer" : "the parent layer")
                        + "; physical fps unmeasured");
            } else if (++guestFrames == 2) {
                // Keep the receiver alive through the guest's final command completion.
                handler.postDelayed(() -> finish(true, "PASS: both guest drawables composed on private display"), 1500);
            }
        } catch (Exception e) {
            finish(false, "Capture failed: " + e);
        }
    }

    static Context shellContext() throws ReflectiveOperationException, android.content.pm.PackageManager.NameNotFoundException {
        // app_process has no Activity or application Context. Ask Android for the
        // context of the UID running the fixture (shell), never a user's package.
        Class<?> at = Class.forName("android.app.ActivityThread");
        Object thread = at.getMethod("systemMain").invoke(null);
        Context system = (Context) at.getMethod("getSystemContext").invoke(thread);
        return system.createPackageContext("com.android.shell", 0);
    }

    private void drawScanoutBuffer() {
        store = HardwareBuffer.create(WIDTH, HEIGHT, HardwareBuffer.RGBA_8888, 1,
                HardwareBuffer.USAGE_GPU_COLOR_OUTPUT | HardwareBuffer.USAGE_GPU_SAMPLED_IMAGE | HardwareBuffer.USAGE_COMPOSER_OVERLAY);
        renderer = new HardwareBufferRenderer(store);
        RenderNode node = new RenderNode("ioswine-scanout-colors");
        node.setPosition(0, 0, WIDTH, HEIGHT);
        Canvas c = node.beginRecording(WIDTH, HEIGHT);
        c.drawColor(Color.RED);
        c.clipRect(WIDTH / 2, 0, WIDTH, HEIGHT);
        c.drawColor(Color.CYAN);
        node.endRecording();
        renderer.setContentRoot(node);
        renderer.obtainRenderRequest().draw(handler::post, result -> {
            try (android.hardware.SyncFence fence = result.getFence()) {
                if (result.getStatus() != HardwareBufferRenderer.RenderResult.SUCCESS ||
                        (fence.isValid() && !fence.await(Duration.ofSeconds(3))) || !presentBuffer(store))
                    finish(false, "IWC1 GPU buffer submission failed");
            }
        });
    }

    private void run(Context context) {
        try {
            DisplayManager dm = context.getSystemService(DisplayManager.class);
            display = dm.createVirtualDisplay("ioswine-private-" + Process.myPid(), WIDTH, HEIGHT, 200,
                    reader.getSurface(), DisplayManager.VIRTUAL_DISPLAY_FLAG_OWN_CONTENT_ONLY
                            | DisplayManager.VIRTUAL_DISPLAY_FLAG_PRESENTATION);
            if (display == null || display.getDisplay().getDisplayId() == Display.DEFAULT_DISPLAY)
                throw new IllegalStateException("No private display");
            int stack = (Integer) Display.class.getMethod("getLayerStack").invoke(display.getDisplay());
            if (stack <= 0) throw new IllegalStateException("Refusing a non-private layer stack");
            System.out.println("Private virtual display ID=" + display.getDisplay().getDisplayId() + " layerStack=" + stack);
            // Keep the new layer hidden until its binding to our private stack
            // and the visibility change can be applied in a single transaction.
            layer = new SurfaceControl.Builder().setName("ioswine-private-content-" + Process.myPid())
                    .setBufferSize(WIDTH, HEIGHT).setHidden(true).build();
            surface = new Surface(layer);
            if (classic) toolbarImages = new ProbeImages(display, reader, out);
            reader.setOnImageAvailableListener(this::frame, handler);
            try (SurfaceControl.Transaction tx = new SurfaceControl.Transaction()) {
                SurfaceControl.Transaction.class.getMethod("setLayerStack", SurfaceControl.class, int.class)
                        .invoke(tx, layer, stack);
                tx.setVisibility(layer, true).apply();
            }
            Canvas c = surface.lockHardwareCanvas();
            try {
                c.drawColor(scanout ? Color.BLACK : Color.RED);
                if (!scanout) {
                    c.clipRect(WIDTH / 2, 0, WIDTH, HEIGHT);
                    c.drawColor(Color.CYAN);
                }
            } finally { surface.unlockCanvasAndPost(c); }
            if (scanout) {
                if (!PrivateScanout.attach(surface, guestPid > 0 ? guestPid : Process.myPid(), WIDTH, HEIGHT))
                    throw new IllegalStateException("Could not attach private scanout target");
                if (guestPid == 0) drawScanoutBuffer();
                else if (!new File(out, "receiver.ready").createNewFile()) throw new IllegalStateException("Stale receiver");
            }
            handler.postDelayed(() -> finish(false, "Timed out waiting for the private display's colors"), guestPid > 0 ? 60000 : 10000);
            Looper.loop();
        } catch (Exception e) {
            e.printStackTrace(System.out);
            finish(false, "Private display failed");
        }
    }

    public static void main(String[] args) throws Exception {
        if (args.length < 2 || Process.myUid() != 2000) throw new IllegalArgumentException("Expected shell UID and mode");
        boolean guest = args[1].equals("guest") || args[1].equals("classic");
        if (args.length != (guest ? 3 : 2)) throw new IllegalArgumentException("RUN_DIR {parent|scanout|guest PID|classic PID}");
        File out = new File(args[0]).getCanonicalFile();
        if (!out.isDirectory() || !out.getParent().equals("/data/local/tmp/ioswine"))
            throw new IllegalArgumentException("Expected private ioswine run directory");
        Looper.prepareMainLooper();
        PrivateDisplay test = new PrivateDisplay(out);
        test.classic = args[1].equals("classic");
        if (guest) {
            test.guestPid = Integer.parseInt(args[2]);
            if (test.guestPid <= 1) throw new IllegalArgumentException("Expected a live guest pid");
        }
        if (args[1].equals("scanout") || test.guestPid > 0) {
            System.load(new File(out, "libscanout-test.so").getPath());
            test.scanout = true;
        } else if (!args[1].equals("parent")) throw new IllegalArgumentException("Unknown private display mode");
        test.run(shellContext());
    }
}
