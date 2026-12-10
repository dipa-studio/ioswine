package org.ioswine.surface;

import android.content.Context;
import android.graphics.Bitmap;
import android.graphics.BitmapFactory;
import android.graphics.BitmapShader;
import android.graphics.Canvas;
import android.graphics.ColorFilter;
import android.graphics.Matrix;
import android.graphics.Outline;
import android.graphics.Paint;
import android.graphics.PixelFormat;
import android.graphics.Rect;
import android.graphics.RectF;
import android.graphics.Shader;
import android.graphics.drawable.Drawable;
import android.graphics.drawable.GradientDrawable;
import android.os.Handler;
import android.os.Looper;
import android.os.SystemClock;
import android.view.View;
import android.view.ViewGroup;
import android.view.ViewOutlineProvider;
import android.widget.FrameLayout;
import android.widget.LinearLayout;

import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.lang.ref.WeakReference;
import java.nio.file.Files;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.HashMap;
import java.util.HashSet;
import java.util.Iterator;
import java.util.List;
import java.util.Map;
import java.util.Set;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;
import java.util.concurrent.TimeUnit;

/**
 * Home-screen icons of staged .app bundles. Each icon starts as the monogram
 * and fades to the bundle's own art once loaded: memory first, then
 * files/app-icons/<bundle>.png, then one su read per bundle and process on a
 * single worker thread. Caches survive tab switches and Activity recreation.
 */
final class AppIcons {
    /** Blocking read of a bundle's icon PNG (null if none); runs on the worker. */
    interface Reader { byte[] read(String bundle); }

    static final float CORNER = 0.225f;
    private static final long RETRY_MS = 30_000;
    private static final int MAX_ATTEMPTS = 3;

    // Main thread only.
    private static final Map<String, Bitmap> MEMORY = new HashMap<>();
    private static final Set<String> CHECKED = new HashSet<>(); // read from the device in this process
    private static final Map<String, long[]> FAILED = new HashMap<>(); // {attempts, last uptime ms}
    private static ExecutorService worker;

    private final File dir;
    private final Reader reader;
    private final Handler main = new Handler(Looper.getMainLooper());
    private final Map<String, List<WeakReference<View>>> slots = new HashMap<>();
    private final Set<String> inFlight = new HashSet<>();
    private boolean detached;

    AppIcons(Context ctx, Reader reader) {
        dir = new File(ctx.getFilesDir(), "app-icons");
        this.reader = reader;
    }

    /** Same rule as isws_app_bundle_name_valid: the name is a path component and a cache file name. */
    static boolean validBundle(String b) {
        if (b == null || b.length() <= 4 || b.length() > 128 || !b.endsWith(".app") || b.contains("..") ||
                b.charAt(0) == '.' || b.charAt(0) == '-') return false;
        for (int i = 0; i < b.length(); i++) {
            char c = b.charAt(i);
            if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
                    c == '.' || c == '_' || c == '-')) return false;
        }
        return true;
    }

    /** A sizeDp rounded-square icon: the monogram until the bundle's own icon arrives. */
    View view(IosKit k, String bundle, String name, int top, int bottom, float sizeDp) {
        int size = k.dp(sizeDp);
        float radius = size * CORNER;
        FrameLayout box = new FrameLayout(k.ctx);
        box.setLayoutParams(new LinearLayout.LayoutParams(size, size));
        box.setImportantForAccessibility(View.IMPORTANT_FOR_ACCESSIBILITY_NO);
        box.addView(k.appIcon(name, top, bottom, sizeDp), new FrameLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT));
        View art = new View(k.ctx);
        art.setVisibility(View.GONE);
        box.addView(art, new FrameLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.MATCH_PARENT));
        box.setOutlineProvider(new ViewOutlineProvider() {
            @Override public void getOutline(View v, Outline o) {
                o.setRoundRect(0, 0, v.getWidth(), v.getHeight(), v.getWidth() * CORNER);
            }
        });
        box.setClipToOutline(true);
        GradientDrawable ring = new GradientDrawable(); // keeps white icons distinct on white cards
        ring.setCornerRadius(radius);
        ring.setStroke(Math.max(1, k.dp(0.5f)), k.p.dark ? 0x26FFFFFF : 0x1F000000);
        box.setForeground(ring);
        if (!validBundle(bundle)) return box;
        Bitmap cached = MEMORY.get(bundle);
        if (cached != null) show(art, cached, false);
        List<WeakReference<View>> list = slots.get(bundle);
        if (list == null) slots.put(bundle, list = new ArrayList<>());
        for (Iterator<WeakReference<View>> it = list.iterator(); it.hasNext(); ) if (it.next().get() == null) it.remove();
        list.add(new WeakReference<>(art));
        request(bundle);
        return box;
    }

    /** Retry bundles still showing a monogram (e.g. root was granted after the first try). */
    void retry() {
        for (String bundle : new ArrayList<>(slots.keySet())) if (!MEMORY.containsKey(bundle)) request(bundle);
    }

    /** The Activity is gone: keep the caches, drop its views. */
    void detach() {
        detached = true;
        slots.clear();
    }

    private void request(String bundle) {
        if (detached || inFlight.contains(bundle) || CHECKED.contains(bundle)) return;
        long[] failed = FAILED.get(bundle);
        long now = SystemClock.uptimeMillis();
        boolean known = MEMORY.containsKey(bundle);
        if (failed != null && (failed[0] >= MAX_ATTEMPTS || now - failed[1] < RETRY_MS)) return;
        inFlight.add(bundle);
        File file = new File(dir, bundle + ".png");
        executor().execute(() -> {
            byte[] disk = readFile(file);
            if (!known) {
                Bitmap b = decode(disk);
                if (b != null) main.post(() -> deliver(bundle, b));
                else disk = null;
            }
            byte[] fresh = null;
            try {
                fresh = ApplePng.normalize(reader.read(bundle));
            } catch (RuntimeException | LinkageError e) {
                // no native core or no root: keep what is shown
            }
            Bitmap updated = null;
            if (fresh != null && !Arrays.equals(fresh, disk)) {
                updated = decode(fresh);
                if (updated != null) writeFile(file, fresh);
            }
            boolean ok = fresh != null && (updated != null || disk != null);
            Bitmap result = updated;
            main.post(() -> {
                inFlight.remove(bundle);
                if (ok) {
                    CHECKED.add(bundle);
                    FAILED.remove(bundle);
                } else {
                    long[] f = FAILED.get(bundle);
                    if (f == null) FAILED.put(bundle, f = new long[2]);
                    f[0]++;
                    f[1] = SystemClock.uptimeMillis();
                }
                if (result != null) deliver(bundle, result);
            });
        });
    }

    private void deliver(String bundle, Bitmap bitmap) {
        MEMORY.put(bundle, bitmap);
        if (detached) return;
        List<WeakReference<View>> list = slots.get(bundle);
        if (list == null) return;
        for (WeakReference<View> ref : list) {
            View art = ref.get();
            if (art != null) show(art, bitmap, true);
        }
    }

    private static void show(View art, Bitmap bitmap, boolean fade) {
        View monogram = ((ViewGroup) art.getParent()).getChildAt(0);
        art.setBackground(new IconDrawable(bitmap));
        art.setVisibility(View.VISIBLE);
        art.animate().cancel();
        if (fade && art.isAttachedToWindow()) {
            art.setAlpha(0f);
            art.animate().alpha(1f).setDuration(180).withEndAction(() -> monogram.setVisibility(View.INVISIBLE)).start();
        } else {
            art.setAlpha(1f);
            monogram.setVisibility(View.INVISIBLE);
        }
    }

    private static synchronized ExecutorService executor() {
        if (worker == null) {
            worker = Executors.newSingleThreadExecutor(r -> {
                Thread t = new Thread(r, "ioswine-icons");
                t.setDaemon(true);
                return t;
            });
        }
        return worker;
    }

    /** Tests: wait until queued reads have finished (their results are posted to the main looper). */
    static void drain() throws Exception {
        executor().submit(() -> { }).get(10, TimeUnit.SECONDS);
    }

    private static Bitmap decode(byte[] png) {
        if (png == null || !ApplePng.isPng(png)) return null;
        BitmapFactory.Options size = new BitmapFactory.Options();
        size.inJustDecodeBounds = true;
        BitmapFactory.decodeByteArray(png, 0, png.length, size);
        if (size.outWidth <= 0 || size.outHeight <= 0 ||
                size.outWidth > ApplePng.MAX_SIDE || size.outHeight > ApplePng.MAX_SIDE) return null;
        size.inJustDecodeBounds = false;
        size.inSampleSize = 1;
        while (Math.max(size.outWidth, size.outHeight) / size.inSampleSize > 256) size.inSampleSize *= 2;
        Bitmap b = BitmapFactory.decodeByteArray(png, 0, png.length, size);
        return b != null && b.getWidth() > 0 && b.getHeight() > 0 ? b : null;
    }

    private static byte[] readFile(File f) {
        try {
            return f.isFile() && f.length() <= ApplePng.MAX_BYTES * 4L ? Files.readAllBytes(f.toPath()) : null;
        } catch (IOException e) {
            return null;
        }
    }

    private static void writeFile(File f, byte[] data) {
        File tmp = new File(f.getParentFile(), f.getName() + ".tmp");
        try {
            if (!f.getParentFile().isDirectory() && !f.getParentFile().mkdirs()) return;
            try (FileOutputStream out = new FileOutputStream(tmp)) {
                out.write(data);
            }
            if (!tmp.renameTo(f)) tmp.delete();
        } catch (IOException e) {
            tmp.delete();
        }
    }

    /** The bitmap scaled into its bounds and clipped to a rounded square, in any canvas. */
    static final class IconDrawable extends Drawable {
        final Bitmap bitmap;
        private final Paint paint = new Paint(Paint.ANTI_ALIAS_FLAG | Paint.FILTER_BITMAP_FLAG | Paint.DITHER_FLAG);
        private final Matrix matrix = new Matrix();
        private final RectF rect = new RectF();

        IconDrawable(Bitmap bitmap) {
            this.bitmap = bitmap;
            paint.setShader(new BitmapShader(bitmap, Shader.TileMode.CLAMP, Shader.TileMode.CLAMP));
        }

        @Override protected void onBoundsChange(Rect bounds) {
            rect.set(bounds);
            matrix.setRectToRect(new RectF(0, 0, bitmap.getWidth(), bitmap.getHeight()), rect, Matrix.ScaleToFit.FILL);
            paint.getShader().setLocalMatrix(matrix);
        }

        @Override public void draw(Canvas canvas) {
            float r = Math.min(rect.width(), rect.height()) * CORNER;
            canvas.drawRoundRect(rect, r, r, paint);
        }

        @Override public void setAlpha(int alpha) { paint.setAlpha(alpha); invalidateSelf(); }
        @Override public void setColorFilter(ColorFilter cf) { paint.setColorFilter(cf); invalidateSelf(); }
        @SuppressWarnings("deprecation")
        @Override public int getOpacity() { return PixelFormat.TRANSLUCENT; }
    }
}
