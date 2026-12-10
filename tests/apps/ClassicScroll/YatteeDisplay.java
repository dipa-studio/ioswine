package org.ioswine.tests.surface;

import android.content.Context;
import android.graphics.Bitmap;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.Paint;
import android.graphics.PixelFormat;
import android.hardware.display.DisplayManager;
import android.hardware.display.VirtualDisplay;
import android.hardware.display.VirtualDisplayConfig;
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
 * a run/PID watermark outside the guest; all saved PNGs contain just the guest. */
public final class YatteeDisplay {
    private static final int W = 360, H = 800, GUTTER = 8, CELLS = 32;
    private final File dir;
    private final String run;
    private final int guest, mark, pixelScale, width, height, seconds;
    private final Handler handler = new Handler(Looper.getMainLooper());
    private final ImageReader reader;
    private PrivateTiming timing;
    private int modeId, displayId;
    private VirtualDisplay display;
    private SurfaceControl parent, stripe;
    private Surface parentSurface, stripeSurface;
    private Surface output;
    private boolean attached;
    private int stack;
    private final RequestedImage<Image> captured;
    private FileObserver requests;

    private YatteeDisplay(File dir, String run, int pid, int scale, int seconds) throws Exception {
        this.dir = dir; this.run = run; guest = pid;
        this.seconds = seconds;
        pixelScale = seconds == 0 ? 1 : scale;
        width = W*pixelScale; height = H*pixelScale;
        reader = ImageReader.newInstance(width, height+GUTTER, PixelFormat.RGBA_8888, 3);
        captured = new RequestedImage<>(dir, seconds != 0, Image::close, this::writeCapture);
        byte[] hash = MessageDigest.getInstance("SHA-256").digest((run+":"+pid).getBytes(StandardCharsets.US_ASCII));
        mark = ByteBuffer.wrap(hash).getInt();
    }

    private void finish(int code, String reason) {
        System.out.println("Yattee private receiver: " + reason);
        if (requests != null) requests.stopWatching();
        reader.setOnImageAvailableListener(null, null);
        captured.close();
        if (timing != null) timing.close();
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
        return Color.argb(b.get(idx+3)&255, b.get(idx)&255, b.get(idx+1)&255, b.get(idx+2)&255);
    }

    private int cell(int i) { return ((mark >>> i) & 1) != 0 ? 0xff00e020 : 0xfff000a0; }

    private void frame(ImageReader source) {
        try {
            if (source != reader) throw new IOException("unexpected image source");
            // Both the ImageReader notification and the request wake this
            // path. Drain a newer queued image first if the events crossed.
            Image image = source.acquireLatestImage();
            captured.update(image, image == null ? 0 : image.getTimestamp());
        } catch (Exception e) { finish(1, e.toString()); }
    }

    private boolean writeCapture(Image image, int next, long stamp) throws Exception {
        Os.kill(guest, 0);
        Display current = display.getDisplay();
        if (!new File(dir,"allow-"+guest).isDirectory() || !attached || !current.isValid() ||
            current.getDisplayId() != displayId || (current.getFlags() & Display.FLAG_PRIVATE) == 0 ||
            (Integer)Display.class.getMethod("getLayerStack").invoke(current) != stack ||
            display.getSurface() != output || !output.isValid() || image.getTimestamp() != stamp ||
            stamp > System.nanoTime() || image.getWidth() != width || image.getHeight() != height+GUTTER ||
            image.getPlanes().length != 1) throw new IOException("unowned or unexpected image");
        Image.Plane p = image.getPlanes()[0];
        ByteBuffer buf = p.getBuffer();
        int base = buf.position(), stride = p.getRowStride(), step = p.getPixelStride();
        if (step != 4 || stride < width*step || (long)base+(height+GUTTER-1L)*stride+width*step > buf.limit())
            throw new IOException("invalid image plane");
        for (int i=0; i<CELLS; ++i) {
            int x = (2*i+1)*width/(2*CELLS);
            if (argb(buf, base+4*stride+x*step) != cell(i)) return false;
        }
        File temp = new File(dir, "capture.pending"), out = new File(dir, "capture-"+next+".png");
        if (out.exists() || !temp.createNewFile()) throw new IOException("stale capture");
        int[] pixels = new int[W*H];
        MessageDigest raster = MessageDigest.getInstance("SHA-256");
        byte[] row = new byte[W*4];
        for (int y=0; y<H; ++y) {
            int pos = base + (GUTTER+y*pixelScale+pixelScale/2)*stride + pixelScale/2*step;
            for (int x=0; x<W; ++x, pos+=step*pixelScale) {
                pixels[y*W+x] = argb(buf, pos);
                for (int c=0; c<4; ++c) row[4*x+c] = buf.get(pos+c);
            }
            raster.update(row);
        }
        Bitmap bitmap = Bitmap.createBitmap(pixels, W, H, Bitmap.Config.ARGB_8888);
        try (FileOutputStream stream = new FileOutputStream(temp)) {
            if (!bitmap.compress(Bitmap.CompressFormat.PNG, 100, stream)) throw new IOException("PNG write");
        } finally { bitmap.recycle(); }
        if (!temp.renameTo(out)) throw new IOException("PNG publish");
        // The receipt exposes provenance, not a guessed GPU frame ID.
        StringBuilder rgbHash = new StringBuilder(64);
        for (byte b : raster.digest()) rgbHash.append(String.format(Locale.ROOT,"%02x", b & 255));
        String meta = String.format(Locale.ROOT, "%s %d %d %d %d %d %08x %s\n", run, guest,
            current.getDisplayId(), stack, next, stamp, mark, rgbHash);
        File tag = new File(dir, "meta.pending");
        if (!tag.createNewFile()) throw new IOException("stale metadata");
        Files.write(tag.toPath(), meta.getBytes(StandardCharsets.US_ASCII));
        File target = new File(dir, "capture-"+next+".meta");
        if (target.exists() || !tag.renameTo(target)) throw new IOException("metadata publish");
        return true;
    }

    private static Context shellContext() throws Exception {
        Class<?> at = Class.forName("android.app.ActivityThread");
        Object thread = at.getMethod("systemMain").invoke(null);
        Context system = (Context)at.getMethod("getSystemContext").invoke(thread);
        return system.createPackageContext("com.android.shell", 0);
    }

    private void start(Context context, int scale) throws Exception {
        DisplayManager dm = context.getSystemService(DisplayManager.class);
        output = reader.getSurface();
        int flags = DisplayManager.VIRTUAL_DISPLAY_FLAG_OWN_CONTENT_ONLY | DisplayManager.VIRTUAL_DISPLAY_FLAG_PRESENTATION;
        if (seconds == 0) display = dm.createVirtualDisplay("ioswine-Yattee-"+run, width, height+GUTTER, 200, output, flags);
        else display = dm.createVirtualDisplay(new VirtualDisplayConfig.Builder("ioswine-Yattee-"+run, width, height+GUTTER, 200)
                .setFlags(flags).setSurface(output).setRequestedRefreshRate(60f).build());
        if (display == null || display.getDisplay().getDisplayId() <= 0) throw new IOException("no own display");
        displayId = display.getDisplay().getDisplayId();
        stack = (Integer)Display.class.getMethod("getLayerStack").invoke(display.getDisplay());
        if (stack <= 0) throw new IOException("not a private stack");
        if (seconds != 0) {
            modeId = display.getDisplay().getMode().getModeId();
            checkMode();  // Before any layer is shown or the guest can attach.
        }
        parent = new SurfaceControl.Builder().setName("ioswine-Yattee-content-"+run).setBufferSize(width,height).setHidden(true).build();
        stripe = new SurfaceControl.Builder().setName("ioswine-Yattee-watermark-"+run).setBufferSize(width,GUTTER).setHidden(true).build();
        parentSurface = new Surface(parent); stripeSurface = new Surface(stripe);
        try (SurfaceControl.Transaction tx = new SurfaceControl.Transaction()) {
            for (SurfaceControl layer : new SurfaceControl[]{parent,stripe}) {
                SurfaceControl.Transaction.class.getMethod("setLayerStack", SurfaceControl.class, int.class).invoke(tx,layer,stack);
                tx.setVisibility(layer,true);
            }
            tx.setPosition(parent,0,GUTTER).setPosition(stripe,0,0).apply();
        }
        Canvas c = parentSurface.lockHardwareCanvas();
        try { c.drawColor(Color.BLACK); } finally { parentSurface.unlockCanvasAndPost(c); }
        c = stripeSurface.lockHardwareCanvas();
        try {
            Paint paint = new Paint();
            for (int i=0; i<CELLS; ++i) {
                paint.setColor(cell(i)); c.drawRect(i*width/CELLS,0,(i+1)*width/CELLS,GUTTER,paint);
            }
        } finally { stripeSurface.unlockCanvasAndPost(c); }
        reader.setOnImageAvailableListener(this::frame,handler);
        if (!PrivateScanout.attach(parentSurface,guest,W*scale,H*scale)) throw new IOException("scanout attach failed");
        attached = true;
        if (seconds != 0) {
            timing = new PrivateTiming(context, display);
            System.out.printf(Locale.ROOT, "Yattee private timing ready run=%s display=%d stack=%d owner=%d guest=%d mode=%d viewport=%dx%d display_height=%d boot_ns=%d%n",
                run, displayId, stack, Process.myPid(), guest, modeId, width, height, height+GUTTER, SystemClock.elapsedRealtimeNanos());
            handler.post(this::checkTiming);
        }
        requests = new FileObserver(dir, FileObserver.CREATE | FileObserver.MOVED_TO) {
            @Override public void onEvent(int event, String path) {
                if (path != null && (path.startsWith("request-") || path.equals("granted-once")))
                    handler.post(() -> frame(reader));
            }
        };
        requests.startWatching();
        handler.post(() -> frame(reader));  // Also cover a request present before registration.
        if (!new File(dir,"receiver.ready").createNewFile()) throw new IOException("stale ready");
        System.out.println("owned display="+display.getDisplay().getDisplayId()+" stack="+stack+" run="+run+" guest="+guest);
        handler.postDelayed(() -> finish(1,"receiver deadline"), (seconds == 0 ? 120 : seconds+210)*1000L);
        Looper.loop();
    }

    private void checkMode() {
        Display d = display.getDisplay(); Display.Mode m = d.getMode();
        if (!d.isValid() || d.getDisplayId() != displayId || (d.getFlags() & Display.FLAG_PRIVATE) == 0 ||
            d.getState() != Display.STATE_ON || modeId <= 0 || m.getModeId() != modeId ||
            m.getPhysicalWidth() != width || m.getPhysicalHeight() != height+GUTTER ||
            !(Math.abs(m.getRefreshRate()-60f)<.25f) || !(Math.abs(d.getRefreshRate()-60f)<.25f))
            throw new IllegalStateException("private mode changed");
    }

    private void checkTiming() {
        checkMode();
        if (new File(dir,"timing.stop").isFile()) {
            System.out.printf(Locale.ROOT, "Yattee private timing stopped display=%d owner=%d boot_ns=%d%n",
                    displayId, Process.myPid(), SystemClock.elapsedRealtimeNanos());
            finish(0,"stopped");
        }
        handler.postDelayed(this::checkTiming, 250);
    }

    public static void main(String[] args) throws Exception {
        if ((args.length!=3 && args.length!=4) || Process.myUid()!=2000 || !args[0].matches("[0-9a-f]{16}")) throw new IllegalArgumentException();
        String run=args[0]; int pid=Integer.parseInt(args[1]), scale=Integer.parseInt(args[2]);
        int seconds = args.length == 4 ? Integer.parseInt(args[3]) : 0;
        if (args.length == 4 && seconds != 60 && seconds != 600) throw new IllegalArgumentException();
        File dir=new File("/data/local/tmp/ioswine/"+(seconds == 0 ? "yattee-" : "scroll-")+run);
        if (pid<=1 || (scale!=3 && scale!=4) || !dir.equals(dir.getCanonicalFile()) ||
            Os.stat(dir.getPath()).st_uid!=2000 || (Os.stat(dir.getPath()).st_mode&0777)!=0700 ||
            !new File(dir,"allow-"+pid).isDirectory()) throw new IllegalArgumentException("no run-specific grant");
        System.load(new File(dir,"libscanout-test.so").getPath());
        Looper.prepareMainLooper();
        YatteeDisplay test=new YatteeDisplay(dir,run,pid,scale,seconds);
        try { test.start(shellContext(),scale); } catch (Exception e) { test.finish(1,e.toString()); }
    }
}
