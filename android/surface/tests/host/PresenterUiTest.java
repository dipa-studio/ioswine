package org.ioswine.surface;

import android.graphics.Bitmap;
import android.graphics.Canvas;
import android.view.KeyEvent;
import android.view.MotionEvent;
import android.view.View;
import android.view.ViewGroup;
import android.widget.ScrollView;
import android.widget.TextView;

import java.io.File;
import java.io.FileOutputStream;
import java.lang.reflect.Field;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.util.ArrayList;
import java.util.List;

import org.junit.After;
import org.junit.Before;
import org.junit.Test;
import org.junit.runner.RunWith;
import org.robolectric.Robolectric;
import org.robolectric.RobolectricTestRunner;
import org.robolectric.android.controller.ActivityController;
import org.robolectric.annotation.Config;
import org.robolectric.annotation.GraphicsMode;
import org.robolectric.annotation.Implementation;
import org.robolectric.annotation.Implements;
import org.robolectric.shadows.ShadowActivity;
import org.robolectric.shadows.ShadowDialog;

import static org.junit.Assert.*;
import static org.ioswine.surface.SurfaceModel.Settings;

/**
 * Drives the real PresenterActivity/SurfaceUi with a scripted native core:
 * mode switching, Settings persistence and launch arguments, agent hooks,
 * accessibility descriptions. Renders each screen to PNG when
 * SURFACE_SCREENS (a directory) is set.
 */
@RunWith(RobolectricTestRunner.class)
@GraphicsMode(GraphicsMode.Mode.NATIVE)
@Config(sdk = 35, manifest = Config.NONE, qualifiers = "w411dp-h914dp-port-xxhdpi",
        shadows = {PresenterUiTest.Core.class, PresenterUiTest.NoLibrary.class})
public class PresenterUiTest {
    /** No NDK library on the host. */
    @Implements(className = "org.ioswine.surface.PresenterActivity$Library", isInAndroidSdk = false)
    public static class NoLibrary {
        @Implementation protected static void __staticInitializer__() { }
    }

    /** The presenter core as seen through JNI. */
    @Implements(value = PresenterActivity.class, isInAndroidSdk = false)
    public static class Core extends ShadowActivity {
        static String state = "{}";
        static String log = "{\"tail\":\"\"}";
        static final List<String> calls = new ArrayList<>();
        static boolean viewerVisible;
        static int touchCount;
        static float touchX, touchY;
        static long[] touchTimes;
        static final List<Integer> touchActions = new ArrayList<>();

        @Implementation protected boolean nativeAttach(int density, boolean landscape) { calls.add("attach"); return true; }
        @Implementation protected void nativeDetach() { calls.add("detach"); }
        @Implementation protected void nativeSurfaceChanged(android.view.Surface s, int w, int h) { }
        @Implementation protected void nativeSurfaceDestroyed() { }
        @Implementation protected void nativeSystemBars(int top, int bottom) { calls.add("bars " + top + " " + bottom); }
        @Implementation protected void nativeConfig(int density, boolean landscape) { }
        @Implementation protected void nativeLifecycle(int cmd) { calls.add("cmd " + cmd); }
        @Implementation protected void timingDisplay(int d, int m, long p, boolean v) { calls.add("timing " + d + " " + v); }
        @Implementation protected static void nativeViewerVisible(boolean v) { viewerVisible = v; calls.add("viewer " + v); }
        @Implementation protected static boolean nativeTouch(int a, int c, int[] i, float[] xy, float[] p,
                                                            int h, float[] hx, long[] times) {
            touchCount++;
            touchActions.add(a & 0xff);
            touchX = xy[0];
            touchY = xy[1];
            touchTimes = java.util.Arrays.copyOf(times, h + 1);
            return true;
        }
        @Implementation protected static boolean nativeKey(int code, int action, int repeat) {
            calls.add("key " + code + " " + action);
            return code == KeyEvent.KEYCODE_BACK;
        }
        @Implementation protected static boolean nativeSelectApp(int app) { calls.add("select " + app); return true; }
        @Implementation protected static boolean nativeLaunch(int app, int renderer, int screen, int credits, boolean glass,
                                                              boolean trustd, boolean playback, boolean clipboard) {
            calls.add("launch " + app + " " + renderer + " " + screen + " " + credits + " " + glass + " " + trustd + " " +
                    playback + " " + clipboard);
            return true;
        }
        @Implementation protected static boolean nativeStop(boolean force) { calls.add("stop"); if (force) calls.add("force"); return true; }
        @Implementation protected static void nativeProbeLaunch() { calls.add("probeLaunch"); }
        static volatile boolean failBundle;
        static volatile Process bundleChild;
        static java.util.concurrent.CountDownLatch bundleStarted;
        @Implementation protected static Process startBundleProcess(String command) throws java.io.IOException {
            assertTrue(command.contains("|| exit 143;"));
            assertTrue(command.endsWith("exec /data/local/tmp/ioswine/launch.sh --bundle GLESProbe.app"));
            bundleChild = failBundle ? new ProcessBuilder("sh", "-c", "echo 'launch.sh: trustd timed out'; exit 1").start()
                    : new ProcessBuilder("sleep", "60").start();
            bundleStarted.countDown();
            return bundleChild;
        }
        @Implementation protected static void nativeRefresh(int mask) { calls.add("refresh " + mask); }
        @Implementation protected static boolean nativePurgeCache(int app) { calls.add("purge " + app); return true; }
        /** The core reports the viewer visibility Java last set, like presenter_set_viewer_visible. */
        @Implementation protected static String nativeState() {
            return state.replaceFirst("\"viewerVisible\":(true|false)", "\"viewerVisible\":" + viewerVisible);
        }
        @Implementation protected static String nativeLog() { return log; }
        @Implementation protected static boolean startImport(int app) { calls.add("import " + app); return true; }

        /** su reads of bundle icons, from AppIcons' worker thread. */
        static final List<String> iconReads = java.util.Collections.synchronizedList(new ArrayList<>());

        @Implementation protected static byte[] nativeReadAppIcon(String bundle) {
            iconReads.add(bundle);
            File f = hostIcon(bundle);
            try {
                return f == null ? null : Files.readAllBytes(f.toPath());
            } catch (java.io.IOException e) {
                return null;
            }
        }

        /** Local unpacked IPAs (never committed), in sysinfo.c's preference order. */
        static File hostIcon(String bundle) {
            File[] pkgs = new File("vendor-local/apps").listFiles();
            if (pkgs == null) return null;
            for (String name : new String[]{"AppIcon60x60@3x.png", "AppIcon76x76@2x~ipad.png", "AppIcon60x60@2x.png"}) {
                for (File pkg : pkgs) {
                    File f = new File(pkg, "x/Payload/" + bundle + "/" + name);
                    if (f.isFile()) return f;
                }
            }
            return null;
        }
    }

    private static final String BUILD = "\"build\":{\"scanout\":true,\"twoCredits\":true,\"timing\":true,\"minApi\":29,"
            + "\"protocol\":1,\"built\":\"Dec  7 2026 16:00:00\"}";
    private static final String STORAGE = "\"storage\":{\"sharedKb\":4823449,\"apps\":["
            + "{\"app\":\"aidoku\",\"name\":\"Aidoku\",\"measured\":true,\"pending\":false,\"bundleKb\":61440,\"privateKb\":12595,\"purgeableKb\":4198},"
            + "{\"app\":\"yattee\",\"name\":\"Yattee\",\"measured\":true,\"pending\":false,\"bundleKb\":48230,\"privateKb\":2310,\"purgeableKb\":18800},"
            + "{\"app\":\"feather\",\"name\":\"Feather\",\"measured\":true,\"pending\":false,\"bundleKb\":38912,\"privateKb\":156000,\"purgeableKb\":920}]}";
    private static final String DEVICE = "\"device\":{\"probed\":true,\"root\":true,\"selinux\":\"Permissive\","
            + "\"dataTotalKb\":234567890,\"dataAvailKb\":114567890,\"loaderRunning\":%s,\"loaderPid\":%s,"
            + "\"gpuSelected\":\"3f9a1c0d2e4b6a8c0e1f3a5b7c9d0e2f4a6b8c0d1e3f5a7b9c0d2e4f6a8b0c1d\",\"loaderSha256\":\"\","
            + "\"loaderMtime\":0,\"release\":\"v0.81\",\"staged\":[\"Aidoku.app\",\"Feather.app\",\"Yattee.app\",\"GLESProbe.app\"]}";

    static String idleState() {
        return "{\"schema\":1,\"serial\":3," + BUILD + ",\"presenter\":{\"running\":true,\"listening\":true,"
                + "\"resumed\":true,\"focused\":true,\"viewerVisible\":false,\"visibility\":\"started\","
                + "\"visibilityRevision\":1,\"window\":{\"w\":1233,\"h\":2412},\"mapping\":{\"valid\":false}},"
                + "\"session\":{\"connected\":false,\"hello\":false,\"pid\":0,\"app\":null,\"appName\":null,\"clientW\":0,"
                + "\"clientH\":0,\"uptimeS\":0,\"fps\":0.00,\"frames\":0,\"dropped\":0,\"touches\":0,\"haptics\":0,\"hapticsSkipped\":0},"
                + "\"launcher\":{\"selected\":\"aidoku\",\"idle\":true,\"canImport\":true,\"launching\":false,\"launchingApp\":null,"
                + "\"stopping\":false,\"importing\":false,\"purging\":false,\"status\":\"Copied to Aidoku: Documents/Local/One Piece/Chapter 1101.cbz\","
                + "\"lastLaunchRc\":0},"
                + "\"launch\":{\"known\":false,\"renderer\":\"gpu\",\"screen\":\"1440x3200@4\",\"credits\":2,\"liquidGlass\":false,"
                + "\"trustd\":false,\"yatteePlayback\":false},"
                + "\"bridges\":{\"isws\":\"listening\",\"docPicker\":\"ready\",\"docPickerApp\":null,\"safari\":\"ready\"},"
                + "\"scanout\":{\"listening\":true,\"active\":false,\"generation\":\"0000000000000000\",\"credits\":0,"
                + "\"canvasW\":0,\"canvasH\":0,\"ahbW\":0,\"ahbH\":0,\"ahbStride\":0,\"ahbFormat\":0,\"submitted\":0,"
                + "\"completed\":0,\"declined\":0,\"lastFrame\":0,\"fps\":0.00,\"timing\":{\"build\":true,\"tagged\":0}},"
                + String.format(DEVICE, "false", "0") + ","
                + "\"lastRun\":{\"known\":true,\"app\":\"yattee\",\"exit\":0,\"durationS\":754,\"frames\":-1,\"crash\":\"\","
                + "\"settings\":\"renderer=gpu screen=default credits=2 glass=0 trustd=0 playback=0\",\"gpu\":true,"
                + "\"trustdActive\":false,\"playbackReady\":false,\"playbackFailed\":false}," + STORAGE + "}";
    }

    static String runningState(boolean viewer) {
        return "{\"schema\":1,\"serial\":9," + BUILD + ",\"presenter\":{\"running\":true,\"listening\":true,"
                + "\"resumed\":true,\"focused\":true,\"viewerVisible\":" + viewer + ",\"visibility\":\"started\","
                + "\"visibilityRevision\":2,\"window\":{\"w\":1233,\"h\":2412},\"mapping\":{\"valid\":true,\"x\":74,\"y\":0,"
                + "\"w\":1085,\"h\":2412,\"scale\":0.75,\"rotation\":0}},"
                + "\"session\":{\"connected\":true,\"hello\":true,\"pid\":28411,\"app\":\"aidoku\",\"appName\":\"Aidoku\","
                + "\"clientW\":1440,\"clientH\":3200,\"uptimeS\":763,\"fps\":0.00,\"frames\":0,\"dropped\":0,\"touches\":412,"
                + "\"haptics\":9,\"hapticsSkipped\":0},"
                + "\"launcher\":{\"selected\":\"aidoku\",\"idle\":false,\"canImport\":false,\"launching\":false,"
                + "\"launchingApp\":null,\"stopping\":false,\"importing\":false,\"purging\":false,\"status\":\"\",\"lastLaunchRc\":-1},"
                + "\"launch\":{\"known\":true,\"renderer\":\"gpu\",\"screen\":\"1440x3200@4\",\"credits\":2,\"liquidGlass\":false,"
                + "\"trustd\":true,\"yatteePlayback\":false},"
                + "\"bridges\":{\"isws\":\"connected\",\"docPicker\":\"ready\",\"docPickerApp\":null,\"safari\":\"ready\"},"
                + "\"scanout\":{\"listening\":true,\"active\":" + viewer + ",\"generation\":\"7c41e09a33d2b815\",\"credits\":2,"
                + "\"canvasW\":1440,\"canvasH\":3200,\"ahbW\":1440,\"ahbH\":3200,\"ahbStride\":1472,\"ahbFormat\":1,"
                + "\"submitted\":45812,\"completed\":45810,\"declined\":1,\"lastFrame\":45812,\"fps\":59.80,"
                + "\"timing\":{\"build\":true,\"scope\":1,\"display\":0,\"mode\":2,\"periodNs\":16666666,\"vote60\":true,"
                + "\"voted\":true,\"tagged\":45790,\"prefetched\":30122,\"inflight\":812,\"late\":3,\"timeouts\":0,"
                + "\"unavailable\":2,\"untraced\":0,\"wrongDisplay\":0}},"
                + String.format(DEVICE, "true", "28411") + ","
                + "\"lastRun\":{\"known\":true,\"app\":\"aidoku\",\"exit\":-1,\"durationS\":-1,\"frames\":-1,\"crash\":\"\","
                + "\"settings\":\"renderer=gpu screen=1440x3200@4 credits=2 glass=0 trustd=1 playback=0\",\"gpu\":true,"
                + "\"trustdActive\":true,\"playbackReady\":false,\"playbackFailed\":false}," + STORAGE + "}";
    }

    /** The phone after an Activity recreation: HELLO and a PID, no app identity, the launch still marked. */
    static String unknownGuestState(boolean scanoutActive, long lastFrame) {
        return runningState(true)
                .replace("\"app\":\"aidoku\",\"appName\":\"Aidoku\"", "\"app\":null,\"appName\":null")
                .replace("\"launching\":false,", "\"launching\":true,")
                .replace("\"active\":true,\"generation\"", "\"active\":" + scanoutActive + ",\"generation\"")
                .replace("\"lastFrame\":45812,\"fps\":59.80", "\"lastFrame\":" + lastFrame + ",\"fps\":0.00");
    }

    static final String LOG = "{\"probed\":true,\"crash\":\"\",\"tail\":\"=== ioswine launch start=1765119600 app=aidoku ===\\n"
            + "settings: renderer=gpu screen=1440x3200@4 credits=2 glass=0 trustd=1 playback=0\\n"
            + "classic GPU scanout requested; presenter_uid=1010231 candidate=3f9a1c0d credits=2\\n"
            + "metal-helper: IWM2 hello from pid 28411, Turnip Adreno 730\\n"
            + "trustd broker active; app=aidoku daemon_uid=282 daemon_pid=28433 sock=/data/local/tmp/ioswine/.iwt.Xb3/app.sock\\n"
            + "ca_layer_scene: commit 4411 layers=212 scanout=1440x3200\\n"
            + "metal-helper: IWC1 READY credits=2 canvas=1440x3200\\n"
            + "ca_layer_scene: commit 4412 layers=212 scanout=1440x3200\\n"
            + "dyld: loaded Aidoku (arm64e) in 412 ms\\n"
            + "URLSession: GET https://aidoku.app/sources.json 200 (trustd)\\n"
            + "ca_layer_scene: commit 4413 layers=214 scanout=1440x3200\\n\"}";

    private PresenterActivity activity;
    private ActivityController<PresenterActivity> controller;

    @Before public void start() {
        Core.calls.clear();
        Core.state = idleState();
        Core.bundleChild = null;
        Core.bundleStarted = new java.util.concurrent.CountDownLatch(1);
        Core.failBundle = false;
        Core.log = LOG;
        controller = Robolectric.buildActivity(PresenterActivity.class).setup();
        activity = controller.get();
        idle();
    }

    @After public void stop() {
        if (controller != null) controller.pause().stop().destroy();
        assertTrue(Core.calls.contains("detach"));
    }

    /** Runs posted work and lets view animations finish. */
    private static void idle() {
        org.robolectric.Shadows.shadowOf(android.os.Looper.getMainLooper()).idleFor(java.time.Duration.ofMillis(600));
    }

    private void push(String state) {
        Core.state = state;
        activity.refreshState();
        idle();
    }

    @Test public void forceStopBeforeLoaderForBuiltInBundleAndOrphan() throws Exception {
        String early = idleState().replace("\"idle\":true", "\"idle\":false")
                .replace("\"launching\":false,\"launchingApp\":null", "\"launching\":true,\"launchingApp\":\"aidoku\",\"elapsedS\":8")
                .replace("\"loaderRunning\":false", "\"trustdRunning\":true,\"loaderRunning\":false");
        Core.log = "{\"tail\":\"[trust-launch] begin\"}";
        push(early);
        assertNotNull(findText(activity.ui.root, "Starting Apple trustd… (8s)"));
        assertNotNull(findPrefix(activity.ui.root, "Aidoku: Launching."));
        assertTrue(find(activity.ui.root, "Force Stop Aidoku").isEnabled());
        tap("Force Stop Aidoku");
        assertTrue(Core.calls.contains("stop"));
        activity.selectTab(SurfaceUi.TAB_STATUS);
        assertNotNull(findText(activity.ui.root, "Starting Apple trustd… (8s)"));

        push(idleState());
        activity.selectTab(SurfaceUi.TAB_APPS);
        tap("Launch GLESProbe");
        try {
            assertNotNull(findPrefix(activity.ui.root, "GLESProbe: Launching."));
            assertTrue(find(activity.ui.root, "Force Stop GLESProbe").isEnabled());
            assertTrue("worker started wrapper", Core.bundleStarted.await(3, java.util.concurrent.TimeUnit.SECONDS));
            tap("Force Stop launch");
            assertTrue(Core.calls.contains("force"));
            assertTrue(Core.bundleChild.waitFor(3, java.util.concurrent.TimeUnit.SECONDS));
        } finally {
            SurfaceUi.markBundleStopRequested();
            if (Core.bundleChild != null) Core.bundleChild.destroyForcibly();
            awaitBundleCompletion();
        }
        push(idleState().replace("\"idle\":true", "\"idle\":false")
                .replace("\"loaderRunning\":false", "\"launchShRunning\":true,\"loaderRunning\":false"));
        Core.calls.clear();
        tap("Force Stop launch");
        assertTrue(Core.calls.contains("stop"));
    }

    @Test public void bundleFailureSurvivesNavigationAndRefresh() throws Exception {
        Core.failBundle = true;
        tap("Launch GLESProbe");
        awaitBundleCompletion();
        assertNotNull(findPrefix(activity.ui.root, "Status message: GLESProbe: Failed (exit 1"));
        activity.selectTab(SurfaceUi.TAB_STATUS);
        assertNotNull(findPrefix(activity.ui.root, "Active App: GLESProbe: Failed (exit 1"));
        activity.selectTab(SurfaceUi.TAB_APPS);
        push(idleState());
        assertTrue(findPrefix(activity.ui.root, "Status message: GLESProbe: Failed").getContentDescription().toString().contains("trustd timed out"));
    }

    private void awaitBundleCompletion() throws InterruptedException {
        for (int i = 0; i < 500 && !SurfaceUi.activeBundleName().isEmpty(); i++) {
            Thread.sleep(5); // wait for the real worker; Robolectric alone only advances the UI clock
            org.robolectric.Shadows.shadowOf(android.os.Looper.getMainLooper()).idle();
        }
        assertTrue("worker cleared bundle", SurfaceUi.activeBundleName().isEmpty());
    }

    private static View find(View root, String description) {
        if (description.contentEquals(String.valueOf(root.getContentDescription())) && root.isShown()) return root;
        if (root instanceof ViewGroup) {
            ViewGroup g = (ViewGroup) root;
            for (int i = 0; i < g.getChildCount(); i++) {
                View v = find(g.getChildAt(i), description);
                if (v != null) return v;
            }
        }
        return null;
    }

    private static View findPrefix(View root, String prefix) {
        if (String.valueOf(root.getContentDescription()).startsWith(prefix) && root.isShown()) return root;
        if (root instanceof ViewGroup) {
            ViewGroup g = (ViewGroup) root;
            for (int i = 0; i < g.getChildCount(); i++) {
                View v = findPrefix(g.getChildAt(i), prefix);
                if (v != null) return v;
            }
        }
        return null;
    }

    private void tap(String description) {
        View v = find(activity.ui.root, description);
        assertNotNull("no visible control " + description, v);
        assertTrue(description + " enabled", v.isEnabled());
        v.performClick();
        idle();
    }

    private void tapPrefix(String prefix) {
        View v = findPrefix(activity.ui.root, prefix);
        assertNotNull("no visible control " + prefix, v);
        assertTrue(prefix + " enabled", v.isEnabled());
        v.performClick();
        idle();
    }

    private void tapDialog(String description) {
        android.app.Dialog d = ShadowDialog.getLatestDialog();
        assertNotNull("no dialog for " + description, d);
        View v = find(d.getWindow().getDecorView(), description);
        assertNotNull("no dialog button " + description, v);
        v.performClick();
        idle();
    }

    private static File screens() {
        String dir = System.getenv("SURFACE_SCREENS");
        return dir == null ? null : new File(dir);
    }

    private void shot(String name) throws Exception {
        File dir = screens();
        if (dir == null) return;
        View root = activity.ui.root;
        Bitmap b = Bitmap.createBitmap(root.getWidth(), root.getHeight(), Bitmap.Config.ARGB_8888);
        root.draw(new Canvas(b));
        save(b, new File(dir, name + ".png"));
    }

    /** The whole scrollable tab, not just the first screen. */
    private void page(String name) throws Exception {
        File dir = screens();
        if (dir == null) return;
        Field f = SurfaceUi.class.getDeclaredField("page");
        f.setAccessible(true);
        ScrollView s = ((ScrollView[]) f.get(activity.ui))[activity.ui.tab()];
        View content = s.getChildAt(0);
        if (content.getWidth() == 0) { // a tab made visible after the last traversal
            int w = activity.ui.root.getWidth();
            content.measure(View.MeasureSpec.makeMeasureSpec(w, View.MeasureSpec.EXACTLY),
                    View.MeasureSpec.makeMeasureSpec(0, View.MeasureSpec.UNSPECIFIED));
            content.layout(0, 0, w, content.getMeasuredHeight());
        }
        Bitmap b = Bitmap.createBitmap(content.getWidth(), content.getHeight(), Bitmap.Config.ARGB_8888);
        Canvas c = new Canvas(b);
        c.drawColor(activity.ui.kit().p.bg);
        content.draw(c);
        save(b, new File(dir, name + ".png"));
    }

    private static void save(Bitmap b, File file) throws Exception {
        file.getParentFile().mkdirs();
        try (FileOutputStream out = new FileOutputStream(file)) {
            assertTrue(b.compress(Bitmap.CompressFormat.PNG, 100, out));
        }
    }

    private void layoutPhone() {
        View root = activity.ui.root;
        root.measure(View.MeasureSpec.makeMeasureSpec(1440, View.MeasureSpec.EXACTLY),
                View.MeasureSpec.makeMeasureSpec(3200, View.MeasureSpec.EXACTLY));
        root.layout(0, 0, 1440, 3200);
    }

    @Test public void guestInputUsesSurfaceLocalPixelsAndPhysicalSampleTimes() {
        push(runningState(true));
        int top = 120, bottom = 90; // status bar and gesture area drawn over the edge-to-edge guest
        activity.ui.applyInsets(0, top, 0, bottom);
        layoutPhone();
        View root = activity.ui.root;
        View surface = activity.ui.surface;
        assertEquals(1440, surface.getWidth());
        assertEquals(3200, surface.getHeight());
        int[] loc = new int[2];
        surface.getLocationInWindow(loc);
        assertEquals(0, loc[1]);

        // The revealed control bar keeps its touches; nothing under it reaches the guest.
        assertTrue(activity.ui.chromeShown());
        Core.touchCount = 0;
        for (int action : new int[]{MotionEvent.ACTION_DOWN, MotionEvent.ACTION_UP}) {
            MotionEvent bar = MotionEvent.obtain(900, 920, action, 500, 3200 - bottom - 4, 0);
            root.dispatchTouchEvent(bar);
            bar.recycle();
        }
        assertEquals(0, Core.touchCount);
        assertTrue(activity.ui.chromeShown());

        // Under the status bar is guest too; the first guest touch dismisses the bar.
        for (int action : new int[]{MotionEvent.ACTION_DOWN, MotionEvent.ACTION_MOVE, MotionEvent.ACTION_UP}) {
            long time = action == MotionEvent.ACTION_DOWN ? 1000 : action == MotionEvent.ACTION_MOVE ? 1004 : 1020;
            MotionEvent event = MotionEvent.obtain(1000, time, action, 580, top - 1, 0);
            if (action == MotionEvent.ACTION_MOVE) {
                event.addBatch(1008, 581, top, 1, 1, 0);
                event.addBatch(1012, 582, top + 1, 1, 1, 0);
            }
            assertTrue(root.dispatchTouchEvent(event));
            event.recycle();
            if (action == MotionEvent.ACTION_MOVE) {
                assertArrayEquals(new long[]{1_004_000_000L, 1_008_000_000L, 1_012_000_000L}, Core.touchTimes);
                assertEquals(582f, Core.touchX, 0f);
                assertEquals(top + 1f, Core.touchY, 0f);
            } else {
                assertArrayEquals(new long[]{time * 1_000_000L}, Core.touchTimes);
                assertEquals(580f, Core.touchX, 0f);
                assertEquals(top - 1f, Core.touchY, 0f);
            }
        }
        assertEquals(3, Core.touchCount);
        assertFalse(activity.ui.chromeShown());

        // With the bar hidden, the bottom edge is guest as well, except the floating pill.
        for (int action : new int[]{MotionEvent.ACTION_DOWN, MotionEvent.ACTION_UP}) {
            MotionEvent edge = MotionEvent.obtain(2000, 2000, action, 200, 3200 - bottom - 4, 0);
            assertTrue(root.dispatchTouchEvent(edge));
            edge.recycle();
        }
        assertEquals(5, Core.touchCount);
        idle();
        layoutPhone();
        View pill = findPrefix(root, "Live status: GPU, 60 frames per second");
        assertNotNull(pill);
        assertTrue(pill.isShown());
        int[] p = new int[2];
        pill.getLocationInWindow(p);
        assertTrue(p[1] >= top && p[1] + pill.getHeight() < 3200 - bottom); // under the status bar, off the gesture area
        assertTrue(p[0] > 720 && p[0] + pill.getWidth() < 1440); // top-right corner
        float px = p[0] + pill.getWidth() / 2f, py = p[1] + pill.getHeight() / 2f;
        for (int action : new int[]{MotionEvent.ACTION_DOWN, MotionEvent.ACTION_UP}) {
            MotionEvent tap = MotionEvent.obtain(3000, 3000, action, px, py, 0);
            root.dispatchTouchEvent(tap);
            tap.recycle();
        }
        idle();
        assertEquals(5, Core.touchCount); // the pill keeps its tap
        assertTrue(activity.ui.sheetOpen()); // and opens the live status sheet, as before
    }

    /** The floating pill sits top-right in the guest's 59 pt status strip, below Android's status bar. */
    @Test public void floatingPillInTopSafeArea() {
        // 1440x3200 window, 393x873 pt guest: 1440 px wide frame at y 0, 216 px top safe area.
        SurfaceModel.Status s = SurfaceModel.Status.parse("{\"presenter\":{\"window\":{\"w\":1440,\"h\":3200},"
                + "\"mapping\":{\"valid\":true,\"x\":0,\"y\":0,\"w\":1440,\"h\":3199}}}");
        int top = SurfaceUi.pillFloatTop(s, 108, 62, 14);
        assertEquals(108 + (216 - 108 - 62) / 2, top); // centred between status bar and app content
        assertTrue(top >= 108 && top + 62 <= 216);
        // A status bar as tall as the strip: just below it.
        assertEquals(214, SurfaceUi.pillFloatTop(s, 200, 62, 14));
        // No mapping yet: just below the status bar.
        assertEquals(122, SurfaceUi.pillFloatTop(SurfaceModel.Status.parse("{}"), 108, 62, 14));
    }

    /** Back reveals and hides the viewer's control bar; the guest still receives Back. */
    @Test public void backTogglesViewerControlBar() {
        push(runningState(true));
        assertTrue(activity.ui.viewerShown());
        assertTrue(activity.ui.chromeShown()); // a brief hint when the viewer opens
        org.robolectric.Shadows.shadowOf(android.os.Looper.getMainLooper())
                .idleFor(java.time.Duration.ofMillis(SurfaceUi.CHROME_SHOW_MS + 100));
        assertFalse(activity.ui.chromeShown());
        Core.calls.clear();
        back(100);
        assertTrue(activity.ui.chromeShown());
        assertTrue(Core.calls.toString(), Core.calls.contains("key 4 0") && Core.calls.contains("key 4 1"));
        assertTrue(activity.ui.viewerShown());
        back(100);
        assertFalse(activity.ui.chromeShown());
        back(900); // a long Back is the guest's stop gesture, not a toggle
        assertFalse(activity.ui.chromeShown());
        back(100);
        tap("Apps: return to the ioswine launcher, keep the guest running");
        assertFalse(activity.ui.viewerShown());
        assertFalse(activity.ui.chromeShown());
    }

    private void back(long heldMs) {
        long down = android.os.SystemClock.uptimeMillis();
        activity.dispatchKeyEvent(new KeyEvent(down, down, KeyEvent.ACTION_DOWN, KeyEvent.KEYCODE_BACK, 0));
        activity.dispatchKeyEvent(new KeyEvent(down, down + heldMs, KeyEvent.ACTION_UP, KeyEvent.KEYCODE_BACK, 0));
        idle();
    }

    /** Status bar glyphs follow the guest's own style over the edge-to-edge viewer. */
    @Test public void viewerStatusBarFollowsGuestStyle() {
        String framed = runningState(true), dark = "\"hapticsSkipped\":0,\"statusBar\":\"dark\"";
        assertFalse(PresenterActivity.viewerLightStatusBar(SurfaceModel.Status.parse(runningState(false).replace(
                "\"hapticsSkipped\":0", dark)), false)); // no frame yet: the viewer is black
        assertTrue(PresenterActivity.viewerLightStatusBar(SurfaceModel.Status.parse(framed), false));
        assertFalse(PresenterActivity.viewerLightStatusBar(SurfaceModel.Status.parse(framed), true));
        assertTrue(PresenterActivity.viewerLightStatusBar(SurfaceModel.Status.parse(framed.replace(
                "\"hapticsSkipped\":0", dark)), true));
        assertFalse(PresenterActivity.viewerLightStatusBar(SurfaceModel.Status.parse(framed.replace(
                "\"hapticsSkipped\":0", "\"hapticsSkipped\":0,\"statusBar\":\"light\"")), false));
        assertTrue(Core.calls.toString(), Core.calls.stream().noneMatch(c -> c.startsWith("bars -")));
    }

    @Test public void launcherViewerAndAgentHooks() throws Exception {
        assertTrue(Core.calls.contains("attach"));
        assertTrue(Core.calls.contains("viewer false"));
        assertFalse(activity.ui.viewerShown());
        assertNotNull(find(activity.ui.root, "Apps tab, selected"));
        assertNotNull(findPrefix(activity.ui.root, "Runtime: GPU Turnip · 2-Credit"));
        assertNotNull(findPrefix(activity.ui.root, "Yattee: Stopped. Documents 2.3 MB"));
        assertNotNull(findPrefix(activity.ui.root, "Aidoku: Ready. Documents 12.3 MB"));
        assertNotNull(findPrefix(activity.ui.root, "Status message: Copied to Aidoku"));
        shot("apps-idle-light");
        page("apps-idle-light-full");

        // Launch passes the persisted Settings (GPU beta defaults) to the native launcher.
        tap("Launch Feather");
        assertTrue(Core.calls.toString(), Core.calls.contains("launch 2 0 0 2 false true false false"));

        // A guest HELLO brings the viewer to the front; Apps covers it again.
        push(runningState(true));
        assertTrue(activity.ui.viewerShown());
        assertTrue(Core.viewerVisible);
        View pill = findPrefix(activity.ui.root, "Live status: GPU, 60 frames per second, 2 credits, 1440 by 3200");
        assertNotNull(pill);
        assertEquals("GPU · 60fps · 2C · 1440p", ((TextView) pill).getText().toString());
        shot("viewer-gpu");
        pill.performClick();
        idle();
        assertTrue(activity.ui.sheetOpen());
        assertNotNull(find(activity.ui.root, "FPS: 60"));
        shot("viewer-quick-sheet");
        // Back closes the sheet before anything reaches the guest.
        activity.dispatchKeyEvent(new KeyEvent(KeyEvent.ACTION_DOWN, KeyEvent.KEYCODE_BACK));
        activity.dispatchKeyEvent(new KeyEvent(KeyEvent.ACTION_UP, KeyEvent.KEYCODE_BACK));
        idle();
        assertFalse(activity.ui.sheetOpen());
        assertFalse(Core.calls.contains("key 4 0"));
        activity.dispatchKeyEvent(new KeyEvent(KeyEvent.ACTION_DOWN, KeyEvent.KEYCODE_BACK));
        assertTrue(Core.calls.contains("key 4 0"));
        assertTrue(activity.ui.viewerShown()); // the guest decides what Back means

        tap("Apps: return to the ioswine launcher, keep the guest running");
        assertFalse(activity.ui.viewerShown());
        assertFalse(Core.viewerVisible);
        push(runningState(false));
        assertNotNull(findPrefix(activity.ui.root, "Aidoku: Running"));
        assertNotNull(find(activity.ui.root, "Resume Aidoku"));
        shot("apps-running-light");
        tap("Resume Aidoku");
        assertTrue(activity.ui.viewerShown() && Core.viewerVisible);

        // Agent hook: ioswine.tab=status on the running task.
        activity.onNewIntent(new android.content.Intent().putExtra("ioswine.tab", "status"));
        idle();
        assertFalse(activity.ui.viewerShown());
        assertEquals(SurfaceUi.TAB_STATUS, activity.ui.tab());
        assertTrue(Core.calls.contains("refresh 0"));
        push(runningState(false));
        assertNotNull(findPrefix(activity.ui.root, "Backend: GPU Vulkan Turnip"));
        assertNotNull(findPrefix(activity.ui.root, "Credits: Next launch: 2-credit · 3 AHBs"));
        assertNotNull(findPrefix(activity.ui.root, "trustd HTTPS: Broker active, Active"));
        shot("status-running-light");
        page("status-running-light-full");

        // The agent snapshot is plain JSON.
        String json = new String(Files.readAllBytes(new File(activity.getFilesDir(), "status.json").toPath()),
                StandardCharsets.UTF_8);
        SurfaceModel.Status snapshot = SurfaceModel.Status.parse(json);
        assertTrue(json, snapshot.valid());
        assertEquals("launcher", snapshot.str("ui.mode"));
        assertEquals("status", snapshot.str("ui.tab"));
        assertEquals("aidoku", snapshot.str("native.session.app"));
        assertTrue(snapshot.str("launchEnv").startsWith("IOSWINE_RENDERER=gpu "));

        // Disconnect returns to Apps.
        push(idleState());
        assertFalse(activity.ui.viewerShown());
    }

    /** Any connected guest can be reached from every launcher tab, and the viewer says when no frame came. */
    @Test public void unknownGuestReturnAndFirstFrame() throws Exception {
        Core.calls.clear();
        push(unknownGuestState(false, 0));
        assertTrue(activity.ui.viewerShown()); // HELLO brings the viewer forward even without an app identity
        assertNotNull(findPrefix(activity.ui.root, "Waiting for first frame. Unknown guest · PID 28411. "
                + "The GPU helper has not attached to this viewer yet."));
        View pill = findPrefix(activity.ui.root, "Live status: GPU · waiting for first frame, Unknown guest · PID 28411");
        assertNotNull(pill);
        assertEquals("GPU · waiting for first frame", ((TextView) pill).getText().toString());
        // Per-app imports need a known app; the viewer will not guess one.
        View imp = find(activity.ui.root, "Import unavailable: the running guest's app is unknown");
        assertNotNull(imp);
        assertFalse(imp.isEnabled());
        shot("viewer-waiting");

        // Leaving the viewer by mistake: every tab offers the way back; no card claims the guest.
        for (int tab : new int[]{SurfaceUi.TAB_APPS, SurfaceUi.TAB_STATUS, SurfaceUi.TAB_SETTINGS}) {
            activity.showLauncher(tab);
            idle();
            assertFalse(activity.ui.viewerShown());
            assertFalse(Core.viewerVisible);
            push(unknownGuestState(false, 0)); // the core's next snapshot: viewer covered
            if (tab == SurfaceUi.TAB_APPS) {
                assertNotNull(find(activity.ui.root, "Return to viewer: Unknown guest · PID 28411 · GPU paused while covered"));
                assertNull(find(activity.ui.root, "Resume Aidoku"));
                assertFalse(find(activity.ui.root, "Launch Feather").isEnabled());
                assertFalse(find(activity.ui.root, "Import file to Aidoku Documents").isEnabled());
                assertNotNull(findPrefix(activity.ui.root, "Feather: Busy. Documents 152.3 MB · Caches 920 KB · App 38.0 MB. "
                        + "Guest running: Unknown guest · PID 28411"));
                shot("apps-unknown-guest");
            }
            if (tab == SurfaceUi.TAB_STATUS) {
                assertNotNull(findPrefix(activity.ui.root, "Backend: GPU Vulkan Turnip requested, no buffer yet"));
                assertNull(findPrefix(activity.ui.root, "Backend: GPU Vulkan Turnip, Live"));
            }
            tapPrefix("Return to viewer: Unknown guest · PID 28411 · ");
            assertTrue(activity.ui.viewerShown());
            assertTrue(Core.viewerVisible);
        }

        // Still no buffer after the bound: say so, keep Status, Apps and Stop within reach.
        org.robolectric.Shadows.shadowOf(android.os.Looper.getMainLooper())
                .idleFor(java.time.Duration.ofMillis(SurfaceModel.FIRST_FRAME_LIMIT_MS + 1500));
        assertNotNull(findPrefix(activity.ui.root, "No frames yet. Unknown guest · PID 28411. "
                + "The GPU helper has not attached to this viewer yet. Nothing arrived for over 20 s."));
        assertEquals("GPU · no frames yet", ((TextView) findPrefix(activity.ui.root, "Live status: GPU · no frames yet"))
                .getText().toString());
        assertNotNull(find(activity.ui.root, "Stop the guest that shows no frames"));
        assertNotNull(find(activity.ui.root, "Back to Apps, the guest keeps running"));
        shot("viewer-no-frames");
        tap("Open Status: renderer, scanout and logs");
        assertFalse(activity.ui.viewerShown());
        assertEquals(SurfaceUi.TAB_STATUS, activity.ui.tab());
        tapPrefix("Return to viewer: Unknown guest · PID 28411 · ");
        // Each reveal re-offers scanout, so the bound starts again.
        assertNotNull(findPrefix(activity.ui.root, "Waiting for first frame. Unknown guest"));

        // An attached target is not a frame; the first delivered buffer is.
        push(unknownGuestState(true, 0));
        assertNotNull(findPrefix(activity.ui.root, "Waiting for first frame. Unknown guest · PID 28411. GPU scanout is attached"));
        push(unknownGuestState(true, 1));
        assertNull(findPrefix(activity.ui.root, "Waiting for first frame"));
        assertNull(findPrefix(activity.ui.root, "No frames yet"));

        // A guest that already drew is resuming, never cold: no "Waiting for first frame" flash.
        Core.state = unknownGuestState(true, 0);
        activity.refreshState();
        assertNull(findPrefix(activity.ui.root, "Waiting for first frame"));
        assertNull(findPrefix(activity.ui.root, "Resuming app"));
        org.robolectric.Shadows.shadowOf(android.os.Looper.getMainLooper())
                .idleFor(java.time.Duration.ofMillis(SurfaceModel.RESUME_QUIET_MS + 100));
        activity.refreshState();
        assertNotNull(findPrefix(activity.ui.root, "Resuming app\u2026. Unknown guest"));
        assertNull(findPrefix(activity.ui.root, "Waiting for first frame"));
        // The native first-frame callback drops the card at once, without waiting for the poll.
        Core.state = unknownGuestState(true, 2);
        PresenterActivity.onNativeStateChanged();
        org.robolectric.Shadows.shadowOf(android.os.Looper.getMainLooper()).idle();
        assertNull(findPrefix(activity.ui.root, "Resuming app"));
        assertTrue(((TextView) findPrefix(activity.ui.root, "Live status: GPU, ")).getText().toString().startsWith("GPU · "));

        // Android Home and back: the same guest, still reachable, never relaunched.
        tap("Apps: return to the ioswine launcher, keep the guest running");
        controller.pause().stop();
        idle();
        controller.start().resume();
        idle();
        assertFalse(activity.ui.viewerShown());
        assertNotNull(findPrefix(activity.ui.root, "Return to viewer: Unknown guest · PID 28411"));

        // A recreated Activity reaches the same unknown guest.
        controller.pause().stop().destroy();
        controller = Robolectric.buildActivity(PresenterActivity.class).setup();
        activity = controller.get();
        push(unknownGuestState(false, 0));
        assertTrue(activity.ui.viewerShown());
        tap("Apps: return to the ioswine launcher, keep the guest running");
        tapPrefix("Return to viewer: Unknown guest · PID 28411 · ");
        assertTrue(activity.ui.viewerShown());

        // A guest that disconnects takes the viewer and the return bar with it.
        push(idleState());
        assertFalse(activity.ui.viewerShown());
        assertNull(findPrefix(activity.ui.root, "Return to viewer"));

        // A socket before HELLO is reachable too, and its disconnect closes the viewer.
        String early = idleState().replace("\"connected\":false,\"hello\":false,\"pid\":0",
                "\"connected\":true,\"hello\":false,\"pid\":0").replace("\"idle\":true", "\"idle\":false");
        push(early);
        assertFalse(activity.ui.viewerShown());
        tap("Return to viewer: Unknown guest · PID unknown · no frame yet");
        assertTrue(activity.ui.viewerShown());
        assertNotNull(findPrefix(activity.ui.root, "Waiting for first frame. Unknown guest · PID unknown. "
                + "The guest connected and has not sent HELLO yet."));
        push(idleState());
        assertFalse(activity.ui.viewerShown());
        assertFalse(Core.calls.toString(), Core.calls.toString().contains("launch "));
    }

    @Test public void settingsPersistAndShapeTheLaunch() throws Exception {
        activity.selectTab(SurfaceUi.TAB_SETTINGS);
        idle();
        assertNotNull(find(activity.ui.root, "Renderer Mode: GPU Classic, selected"));
        shot("settings-light");
        page("settings-light-full");
        tap("Clipboard Sync");
        assertFalse(activity.clipboardRunning()); // no verified guest yet
        activity.launchApp(1);
        assertTrue(Core.calls.toString(), Core.calls.contains("launch 1 0 0 2 false true false true"));
        tap("Renderer Mode: CPU Classic");
        tap("Guest Resolution: 1080×2400 @3x");
        tap("Liquid Glass");
        tap("Apple trustd HTTPS");
        assertNotNull(findPrefix(activity.ui.root, "Next launch environment: IOSWINE_RENDERER=cpu IOSWINE_SCREEN=1080x2400@3 "
                + "IOSWINE_SCANOUT_CREDITS=1 IOSWINE_LIQUID_GLASS=1 IOSWINE_TRUSTD=0 IOSWINE_YATTEE_PLAYBACK=0"));
        // Two credits and Yattee playback are GPU-only settings.
        assertFalse(find(activity.ui.root, "Two-Credit Pipelining").isEnabled());
        assertFalse(find(activity.ui.root, "Yattee Video Playback").isEnabled());
        assertFalse(find(activity.ui.root, "Clipboard Sync").isEnabled());

        // A new Activity reads the same validated Settings.
        controller.pause().stop().destroy();
        controller = Robolectric.buildActivity(PresenterActivity.class).setup();
        activity = controller.get();
        idle();
        assertEquals(SurfaceModel.Settings.RENDERER_CPU, activity.settings.renderer);
        activity.launchApp(0);
        assertTrue(Core.calls.toString(), Core.calls.contains("launch 0 1 1 1 true false false false"));

        // Safe CPU Mode keeps viewer preferences and turns every experiment off.
        activity.selectTab(SurfaceUi.TAB_SETTINGS);
        tap("Rollback to Safe CPU Mode");
        tapDialog("Use Safe Mode");
        assertEquals("IOSWINE_RENDERER=cpu IOSWINE_SCREEN=1440x3200@4 IOSWINE_SCANOUT_CREDITS=1 IOSWINE_LIQUID_GLASS=0 "
                + "IOSWINE_TRUSTD=0 IOSWINE_YATTEE_PLAYBACK=0 IOSWINE_CLIPBOARD_BRIDGE=0", activity.settings.launchEnv(true, true));
    }

    @Test public void autoLaunchWaitsForTheDeviceProbe() {
        controller.pause().stop().destroy();
        Core.calls.clear();
        Core.state = idleState().replace("\"probed\":true", "\"probed\":false");
        controller = Robolectric.buildActivity(PresenterActivity.class,
                new android.content.Intent().putExtra("ioswine.autoLaunch", "yattee")).setup();
        activity = controller.get();
        idle();
        assertFalse(Core.calls.toString(), Core.calls.toString().contains("launch "));
        push(idleState());
        assertTrue(Core.calls.toString(), Core.calls.contains("launch 1 0 0 2 false true false false"));
    }

    /** Ordered broadcast to the automation receiver: {code, data}. */
    private String[] automation(String action, String... extras) {
        android.content.Intent i = new android.content.Intent(action);
        for (int k = 0; k + 1 < extras.length; k += 2) i.putExtra(extras[k], extras[k + 1]);
        return automationIntent(i);
    }

    private String[] automationIntent(android.content.Intent i) {
        android.content.Context app = activity.getApplicationContext();
        final String[] out = new String[2];
        app.sendOrderedBroadcast(i, null, new android.content.BroadcastReceiver() {
            @Override public void onReceive(android.content.Context c, android.content.Intent in) {
                out[0] = String.valueOf(getResultCode());
                out[1] = getResultData();
            }
        }, null, 0, null, null);
        idle();
        return out;
    }

    @Test public void periodicTextChangesLeaveAccessibilityIdleGaps() {
        SurfaceUi.TextChangeThrottle t = new SurfaceUi.TextChangeThrottle();
        android.view.accessibility.AccessibilityEvent text = new android.view.accessibility.AccessibilityEvent(
                android.view.accessibility.AccessibilityEvent.TYPE_WINDOW_CONTENT_CHANGED);
        text.setContentChangeTypes(android.view.accessibility.AccessibilityEvent.CONTENT_CHANGE_TYPE_TEXT);
        android.view.accessibility.AccessibilityEvent subtree = new android.view.accessibility.AccessibilityEvent(
                android.view.accessibility.AccessibilityEvent.TYPE_WINDOW_CONTENT_CHANGED);
        subtree.setContentChangeTypes(android.view.accessibility.AccessibilityEvent.CONTENT_CHANGE_TYPE_SUBTREE |
                android.view.accessibility.AccessibilityEvent.CONTENT_CHANGE_TYPE_TEXT);
        android.view.accessibility.AccessibilityEvent click = new android.view.accessibility.AccessibilityEvent(
                android.view.accessibility.AccessibilityEvent.TYPE_VIEW_CLICKED);
        assertTrue(t.pass(text));
        assertFalse("a 1 s poll tick is dropped", t.pass(text));
        assertTrue("structure changes pass", t.pass(subtree));
        assertTrue("other events pass", t.pass(click));
        org.robolectric.shadows.ShadowSystemClock.advanceBy(java.time.Duration.ofMillis(SurfaceUi.TextChangeThrottle.INTERVAL_MS));
        assertTrue(t.pass(text));
    }

    @Test public void automationApiUsesTheLaunchTilePath() throws Exception {
        android.content.Context app = activity.getApplicationContext();
        android.content.IntentFilter f = new android.content.IntentFilter();
        for (String a : new String[]{SurfaceModel.Automation.ACTION_LAUNCH, SurfaceModel.Automation.ACTION_STOP,
                SurfaceModel.Automation.ACTION_STATUS, SurfaceModel.Automation.ACTION_INPUT}) f.addAction(a);
        app.registerReceiver(new AutomationReceiver(), f);

        String[] noGuest = automation(SurfaceModel.Automation.ACTION_INPUT, "op", "tap");
        assertEquals("input needs coordinates", "2", noGuest[0]);
        android.content.Intent in = new android.content.Intent(SurfaceModel.Automation.ACTION_INPUT)
                .putExtra("op", "tap").putExtra("x", 10f).putExtra("y", 10f);
        assertEquals("input refused: no guest running", automationIntent(in)[1]);

        String[] st = automation(SurfaceModel.Automation.ACTION_STATUS);
        assertEquals("0", st[0]);
        assertTrue(st[1], st[1].startsWith("state=idle app=- bundle=- pid=0 renderer=gpu "));
        assertTrue(st[1], st[1].contains(" root=1 probed=1 apps=4 "));
        assertEquals(st[1] + "\n", new String(Files.readAllBytes(new File(app.getFilesDir(), "auto-status.txt").toPath()),
                StandardCharsets.UTF_8));

        assertEquals("2", automation(SurfaceModel.Automation.ACTION_LAUNCH, "bundle", "../x.app")[0]);
        assertEquals("2", automation(SurfaceModel.Automation.ACTION_LAUNCH, "bundle", "aidoku", "renderer", "metal")[0]);
        String[] missing = automation(SurfaceModel.Automation.ACTION_LAUNCH, "bundle", "Nope.app");
        assertEquals("1", missing[0]);
        assertTrue(missing[1], missing[1].endsWith("Nope.app is not staged in the runtime"));
        assertFalse(Core.calls.toString(), Core.calls.toString().contains("launch "));

        activity.selectTab(SurfaceUi.TAB_SETTINGS);
        String[] ok = automation(SurfaceModel.Automation.ACTION_LAUNCH, "bundle", "yattee", "renderer", "cpu");
        assertEquals(ok[1], "0", ok[0]);
        assertTrue(ok[1], ok[1].startsWith("launch started bundle=Yattee.app IOSWINE_RENDERER=cpu "));
        assertTrue(Core.calls.toString(), Core.calls.contains("launch 1 1 0 1 false true false false"));
        assertEquals("Settings are not changed by an override", Settings.RENDERER_GPU, activity.settings.renderer);
        assertEquals(SurfaceUi.TAB_APPS, activity.ui.tab());

        push(idleState().replace("\"idle\":true", "\"idle\":false")
                .replace("\"launching\":false,\"launchingApp\":null", "\"launching\":true,\"launchingApp\":\"yattee\""));
        String[] busy = automation(SurfaceModel.Automation.ACTION_LAUNCH, "bundle", "Aidoku.app");
        assertEquals("1", busy[0]);
        assertTrue(busy[1], busy[1].endsWith("Stop Yattee first"));

        push(runningState(true));
        st = automation(SurfaceModel.Automation.ACTION_STATUS);
        assertTrue(st[1], st[1].startsWith("state=running app=Aidoku bundle=- pid=28411 "));
        assertTrue(st[1], st[1].contains(" frameShown=1 ") && st[1].contains(" ui=viewer "));
        assertTrue(st[1], st[1].contains(" points=360x800 "));
        assertTrue(st[1], st[1].contains(" firstFrameMs=") && !st[1].contains(" firstFrameMs=-1 "));

        Core.touchActions.clear();
        int before = Core.touchCount;
        String[] tap = automationIntent(new android.content.Intent(SurfaceModel.Automation.ACTION_INPUT)
                .putExtra("op", "tap").putExtra("x", 180f).putExtra("y", 400f));
        assertEquals(tap[1], "0", tap[0]);
        assertEquals(java.util.Arrays.asList(0, 1), Core.touchActions);
        assertEquals(before + 2, Core.touchCount);
        assertEquals(616.5f, Core.touchX, 0.01f);
        assertEquals(1206f, Core.touchY, 0.01f);
        Core.touchActions.clear();
        String[] scroll = automationIntent(new android.content.Intent(SurfaceModel.Automation.ACTION_INPUT)
                .putExtra("op", "scroll").putExtra("x", 180f).putExtra("y", 600f).putExtra("x2", 180f).putExtra("y2", 200f)
                .putExtra("ms", 200));
        assertEquals(scroll[1], "0", scroll[0]);
        assertEquals(0, (int) Core.touchActions.get(0));
        assertEquals(1, (int) Core.touchActions.get(Core.touchActions.size() - 1));
        assertEquals(28, Core.touchActions.size());
        assertTrue(scroll[1], scroll[1].startsWith("input scroll ok events=28 ms=328 "));
        assertEquals("2", automationIntent(new android.content.Intent(SurfaceModel.Automation.ACTION_INPUT)
                .putExtra("op", "swipe").putExtra("x", 1f).putExtra("y", 1f))[0]);
        String[] outside = automationIntent(new android.content.Intent(SurfaceModel.Automation.ACTION_INPUT)
                .putExtra("op", "tap").putExtra("x", 500f).putExtra("y", 400f));
        assertTrue(outside[1], outside[1].startsWith("input refused: point outside the guest screen 360x800"));

        Core.calls.clear();
        String[] stop = automation(SurfaceModel.Automation.ACTION_STOP);
        assertEquals("0", stop[0]);
        assertTrue(Core.calls.toString(), Core.calls.contains("stop"));

        push(idleState());
        assertEquals("stop: nothing running", automation(SurfaceModel.Automation.ACTION_STOP)[1]);
        String[] dyn = automation(SurfaceModel.Automation.ACTION_LAUNCH, "bundle", "GLESProbe");
        try {
            assertEquals(dyn[1], "0", dyn[0]);
            assertTrue(Core.bundleStarted.await(3, java.util.concurrent.TimeUnit.SECONDS));
            String[] again = automation(SurfaceModel.Automation.ACTION_LAUNCH, "bundle", "Aidoku.app");
            assertEquals("1", again[0]);
            assertTrue(again[1], again[1].endsWith("Stop GLESProbe first"));
        } finally {
            SurfaceUi.markBundleStopRequested();
            if (Core.bundleChild != null) Core.bundleChild.destroyForcibly();
            awaitBundleCompletion();
        }
    }

    private static void icons(View v, List<AppIcons.IconDrawable> out) {
        if (v.getBackground() instanceof AppIcons.IconDrawable && v.isShown()) out.add((AppIcons.IconDrawable) v.getBackground());
        if (v instanceof ViewGroup) {
            for (int i = 0; i < ((ViewGroup) v).getChildCount(); i++) icons(((ViewGroup) v).getChildAt(i), out);
        }
    }

    private void settleIcons() throws Exception {
        for (int i = 0; i < 3; i++) {
            AppIcons.drain();
            idle();
        }
    }

    @Test public void realAppIcons() throws Exception {
        String[] bundles = {"Aidoku.app", "Yattee.app", "Feather.app", "ChatGPT.app", "Claude.app", "OpenCode.app", "GLESProbe.app"};
        push(idleState().replace("\"GLESProbe.app\"]", "\"GLESProbe.app\",\"ChatGPT.app\",\"Claude.app\",\"OpenCode.app\"]"));
        settleIcons();
        int available = 0;
        for (String b : bundles) if (Core.hostIcon(b) != null) available++;
        assertNotNull(findPrefix(activity.ui.root, "OpenCode: Ready."));
        List<AppIcons.IconDrawable> shown = new ArrayList<>();
        icons(activity.ui.root, shown);
        assertEquals("one real icon per bundle with local art", available, shown.size());
        for (AppIcons.IconDrawable d : shown) assertTrue(d.bitmap.getWidth() >= 120);
        File yattee = new File(activity.getFilesDir(), "app-icons/Yattee.app.png");
        if (Core.hostIcon("Yattee.app") != null) { // a CgBI icon, cached already un-fried
            byte[] cached = Files.readAllBytes(yattee.toPath());
            assertTrue(ApplePng.isPng(cached));
            assertFalse(new String(cached, StandardCharsets.ISO_8859_1).contains("CgBI"));
        }
        page("apps-real-icons");

        int reads = Core.iconReads.size();
        controller.recreate(); // cached in memory: no su read, no monogram flash
        activity = controller.get();
        List<AppIcons.IconDrawable> again = new ArrayList<>();
        icons(activity.ui.root, again);
        int cards = 0;
        for (int i = 0; i < 3; i++) if (Core.hostIcon(bundles[i]) != null) cards++;
        assertTrue(again.size() + " of " + cards, again.size() >= cards);
        settleIcons();
        assertEquals(reads, Core.iconReads.size());
    }

    private static double luminance(int c) {
        double[] ch = {((c >> 16) & 0xFF) / 255.0, ((c >> 8) & 0xFF) / 255.0, (c & 0xFF) / 255.0};
        for (int i = 0; i < 3; i++) ch[i] = ch[i] <= 0.03928 ? ch[i] / 12.92 : Math.pow((ch[i] + 0.055) / 1.055, 2.4);
        return 0.2126 * ch[0] + 0.7152 * ch[1] + 0.0722 * ch[2];
    }

    /** Return to Viewer and the first-frame card under rapid, interrupted and racing use. */
    @Test public void returnBarAndFirstFrameEdges() throws Exception {
        push(unknownGuestState(false, 0));
        assertTrue(activity.ui.viewerShown());
        View launcher = (View) activity.ui.root.getChildAt(1);

        // Rapid cover/reveal without letting animations finish: the last call wins, nothing is left half-faded.
        for (int i = 0; i < 6; i++) {
            activity.showLauncher(SurfaceUi.TAB_APPS);
            activity.showViewerNow();
        }
        activity.showLauncher(SurfaceUi.TAB_STATUS);
        idle();
        assertFalse(activity.ui.viewerShown());
        assertFalse(Core.viewerVisible);
        assertEquals(View.VISIBLE, launcher.getVisibility());
        assertEquals(1f, launcher.getAlpha(), 0f);
        assertEquals(SurfaceUi.TAB_STATUS, activity.ui.tab());
        activity.showViewerNow();
        activity.showLauncher(SurfaceUi.TAB_APPS); // covered again mid-fade
        idle();
        assertEquals(View.VISIBLE, launcher.getVisibility());
        assertEquals(1f, launcher.getAlpha(), 0f);
        activity.showViewerNow();
        idle();
        assertEquals(View.GONE, launcher.getVisibility());
        assertTrue(Core.viewerVisible);

        // Apps from the waiting card: launcher on Apps, guest untouched, a way back offered.
        tap("Back to Apps, the guest keeps running");
        assertFalse(activity.ui.viewerShown());
        assertEquals(SurfaceUi.TAB_APPS, activity.ui.tab());
        push(unknownGuestState(false, 0));
        View bar = findPrefix(activity.ui.root, "Return to viewer: ");
        assertNotNull(bar);
        assertFalse(Core.calls.contains("stop"));

        // The bar is a button for TalkBack, at least 48 dp tall, and white on it reads at WCAG AA.
        assertEquals(android.widget.Button.class.getName(), bar.createAccessibilityNodeInfo().getClassName());
        layoutPhone();
        assertTrue(bar.getHeight() >= Math.round(48 * activity.getResources().getDisplayMetrics().density));
        double contrast = 1.05 / (luminance(SurfaceUi.RETURN_GREEN) + 0.05);
        assertTrue("contrast " + contrast, contrast >= 4.5);

        // The guest exits between the last snapshot and the tap: no viewer, no stale bar, a short reason.
        Core.calls.clear();
        Core.state = idleState();
        bar.performClick();
        idle();
        assertFalse(activity.ui.viewerShown());
        assertFalse(Core.calls.toString(), Core.calls.contains("viewer true"));
        assertNull(findPrefix(activity.ui.root, "Return to viewer"));
        assertEquals("The guest has exited.", org.robolectric.shadows.ShadowToast.getTextOfLatestToast());

        // A guest that reconnects while the launcher is open comes back through the same bar.
        push(unknownGuestState(false, 0));
        assertTrue(activity.ui.viewerShown()); // a new HELLO brings it forward on its own
        activity.showLauncher(SurfaceUi.TAB_SETTINGS);
        push(unknownGuestState(false, 0));
        tapPrefix("Return to viewer: ");
        assertTrue(activity.ui.viewerShown() && Core.viewerVisible);

        // Stalled card: Stop appears; its live-region text does not change from one poll to the next.
        org.robolectric.Shadows.shadowOf(android.os.Looper.getMainLooper())
                .idleFor(java.time.Duration.ofMillis(SurfaceModel.FIRST_FRAME_LIMIT_MS + 1500));
        View card = findPrefix(activity.ui.root, "No frames yet. ");
        assertNotNull(card);
        CharSequence before = card.getContentDescription();
        org.robolectric.Shadows.shadowOf(android.os.Looper.getMainLooper()).idleFor(java.time.Duration.ofMillis(5000));
        assertSame("live region re-announced", before, card.getContentDescription());
        assertNotNull(find(activity.ui.root, "Stop the guest that shows no frames"));
        // Disconnect while the stalled card is up: straight back to Apps, no dangling card or bar.
        push(idleState());
        assertFalse(activity.ui.viewerShown());
        assertNull(findPrefix(activity.ui.root, "Return to viewer"));
    }

    private static boolean ellipsized(View root) {
        if (root instanceof TextView && root.isShown()) {
            android.text.Layout l = ((TextView) root).getLayout();
            if (l != null && l.getLineCount() > 0 && l.getEllipsisCount(l.getLineCount() - 1) > 0) return true;
        }
        if (root instanceof ViewGroup) {
            ViewGroup g = (ViewGroup) root;
            for (int i = 0; i < g.getChildCount(); i++) if (ellipsized(g.getChildAt(i))) return true;
        }
        return false;
    }

    /** A small (320 dp) phone: card buttons keep whole labels; the bar keeps its title. */
    @Test @Config(qualifiers = "w320dp-h640dp-port-xhdpi")
    public void narrowPhoneFirstFrameCard() throws Exception {
        push(unknownGuestState(false, 0));
        org.robolectric.Shadows.shadowOf(android.os.Looper.getMainLooper())
                .idleFor(java.time.Duration.ofMillis(SurfaceModel.FIRST_FRAME_LIMIT_MS + 1500));
        View root = activity.ui.root;
        root.measure(View.MeasureSpec.makeMeasureSpec(640, View.MeasureSpec.EXACTLY),
                View.MeasureSpec.makeMeasureSpec(1280, View.MeasureSpec.EXACTLY));
        root.layout(0, 0, 640, 1280);
        View card = findPrefix(root, "No frames yet. ");
        assertNotNull(card);
        for (String d : new String[]{"Open Status: renderer, scanout and logs", "Back to Apps, the guest keeps running",
                "Stop the guest that shows no frames"}) {
            TextView b = (TextView) find(root, d);
            assertNotNull(d, b);
            assertTrue(d + " height", b.getHeight() >= 88); // 44 dp at xhdpi
            assertEquals(d + " clipped", 0, b.getLayout().getEllipsisCount(0));
        }
        assertFalse("ellipsized text on the card", ellipsized(card));
        shot("viewer-no-frames-narrow");
        tap("Back to Apps, the guest keeps running");
        push(unknownGuestState(false, 0));
        root.measure(View.MeasureSpec.makeMeasureSpec(640, View.MeasureSpec.EXACTLY),
                View.MeasureSpec.makeMeasureSpec(1280, View.MeasureSpec.EXACTLY));
        root.layout(0, 0, 640, 1280);
        assertNotNull(find(root, "Return to viewer: Unknown guest · PID 28411 · GPU paused while covered"));
        shot("apps-return-bar-narrow");
    }

    private ClipboardBridge bridge() throws Exception {
        Field f = PresenterActivity.class.getDeclaredField("clipboardBridge");
        f.setAccessible(true);
        return (ClipboardBridge) f.get(activity);
    }

    static String clipboardState(boolean viewer) {
        return runningState(viewer).replace("\"safari\":\"ready\"}", "\"safari\":\"ready\",\"clipboardEligible\":true}")
                .replace("\"yatteePlayback\":false}", "\"yatteePlayback\":false,\"clipboard\":true}");
    }

    /** Clipboard Sync follows the Activity and the viewer: foreground-only, live reads only in front of the guest. */
    @Test public void clipboardBridgeFollowsActivityAndViewer() throws Exception {
        activity.editSettings(st -> st.clipboard = true);
        assertNull("no bridge before a verified guest", bridge());
        push(clipboardState(true));
        ClipboardBridge b = bridge();
        assertNotNull(b);
        ClipboardBridgeCore core = b.core();
        assertTrue(activity.ui.viewerShown());
        assertTrue(core.isForeground());
        activity.onWindowFocusChanged(true);
        assertTrue("viewer in front and focused", core.isWindowFocused());

        // Covering the viewer is "unfocused" for the clipboard; revealing it again reads live.
        activity.showLauncher(SurfaceUi.TAB_APPS);
        assertFalse(core.isWindowFocused());
        assertTrue(core.isForeground());
        activity.showViewerNow();
        assertTrue(core.isWindowFocused());
        activity.onWindowFocusChanged(false); // a dialog or the shade
        assertFalse(core.isWindowFocused());
        activity.onWindowFocusChanged(true);

        // Android Home: background, then back.
        controller.pause().stop();
        idle();
        assertFalse(core.isForeground());
        assertFalse(core.isWindowFocused());
        assertEquals(ClipboardBridgeCore.STATUS_UNAVAILABLE,
                core.handleSetText("x".getBytes(StandardCharsets.UTF_8), 10234).status);
        controller.start().resume();
        idle();
        assertSame(b, bridge());
        assertTrue(core.isForeground());

        // Settings off closes it; on again opens a new one.
        activity.editSettings(st -> st.clipboard = false);
        assertNull(bridge());
        assertFalse(core.isForeground());
        activity.editSettings(st -> st.clipboard = true);
        push(clipboardState(true));
        ClipboardBridge second = bridge();
        assertNotNull(second);
        assertNotSame(b, second);

        // Activity recreation: the old bridge is closed for good, the new Activity has its own.
        controller.pause().stop().destroy();
        assertFalse(second.core().isForeground());
        second.core().onForegroundChanged(true);
        assertFalse("a closed bridge cannot be revived", second.core().isForeground());
        controller = Robolectric.buildActivity(PresenterActivity.class).setup();
        activity = controller.get();
        push(clipboardState(true));
        ClipboardBridge third = bridge();
        assertNotNull(third);
        assertNotSame(second, third);
        assertTrue(third.core().isForeground());

        // The guest leaves: the bridge goes with its eligibility.
        push(idleState());
        assertNull(bridge());
        assertFalse(third.core().isForeground());
    }

    @Test @Config(qualifiers = "w411dp-h914dp-port-night-xxhdpi")
    public void darkScreens() throws Exception {
        assertTrue(activity.ui.kit().p.dark);
        shot("apps-idle-dark");
        push(runningState(false));
        assertTrue(activity.ui.viewerShown()); // a new HELLO brings the guest to the front
        activity.showLauncher(SurfaceUi.TAB_APPS);
        idle();
        shot("apps-running-dark");
        activity.showLauncher(SurfaceUi.TAB_STATUS);
        push(runningState(false));
        page("status-running-dark-full");
        activity.showLauncher(SurfaceUi.TAB_SETTINGS);
        idle();
        page("settings-dark-full");
        activity.showLauncher(SurfaceUi.TAB_APPS);
        idle();
        tap("Feather storage");
        assertTrue(activity.ui.sheetOpen());
        shot("storage-sheet-dark");
        // The first-frame card and the way back, in dark mode.
        push(unknownGuestState(false, 0)); // the same connection, now without an app identity
        tapPrefix("Return to viewer: Unknown guest");
        assertTrue(activity.ui.viewerShown());
        shot("viewer-waiting-dark");
        activity.showLauncher(SurfaceUi.TAB_APPS);
        push(unknownGuestState(false, 0));
        assertNotNull(findPrefix(activity.ui.root, "Return to viewer: "));
        shot("apps-return-bar-dark");
    }

    private static View findText(View root, String text) {
        if (root instanceof TextView && root.isShown() && text.contentEquals(((TextView) root).getText())) return root;
        if (root instanceof ViewGroup) {
            ViewGroup g = (ViewGroup) root;
            for (int i = 0; i < g.getChildCount(); i++) {
                View v = findText(g.getChildAt(i), text);
                if (v != null) return v;
            }
        }
        return null;
    }

    @Test public void unifiedFullAppCardsAndBusyUx() throws Exception {
        String elevenApps = "\"Aidoku.app\",\"Feather.app\",\"Yattee.app\","
                + "\"AIDA64.app\",\"OpenCode.app\",\"Claude.app\",\"Telegram.app\","
                + "\"SpeedTest.app\",\"ChatGPT.app\",\"YouTube.app\",\"RedditApp.app\"";
        String idleEleven = idleState().replace(
                "\"Aidoku.app\",\"Feather.app\",\"Yattee.app\",\"GLESProbe.app\"", elevenApps);
        push(idleEleven);
        assertNotNull("unified header shows total count", findText(activity.ui.root, "INSTALLED APPS (11)"));
        assertNull("no separate Staged apps header", findText(activity.ui.root, "STAGED APPS (8)"));
        assertNull("no busy banner when idle", findPrefix(activity.ui.root, "Apps busy:"));

        // Every App Store app gets a full first-class card: state pill, Launch, Storage, Stop.
        assertNotNull("Telegram full card", findPrefix(activity.ui.root, "Telegram: Ready."));
        assertNotNull("ChatGPT full card", findPrefix(activity.ui.root, "ChatGPT: Ready."));
        assertNotNull("Claude full card", findPrefix(activity.ui.root, "Claude: Ready."));
        assertNotNull("OpenCode full card", findPrefix(activity.ui.root, "OpenCode: Ready."));
        View launchTelegram = find(activity.ui.root, "Launch Telegram");
        assertNotNull(launchTelegram);
        assertTrue(launchTelegram.isEnabled());
        View stopTelegram = find(activity.ui.root, "Stop Telegram");
        assertNotNull(stopTelegram);
        assertFalse("Stop disabled when idle", stopTelegram.isEnabled());

        // Dynamic app Storage button opens a full per-app storage sheet with Clear Caches & Measure.
        tap("Telegram storage");
        assertTrue("Telegram storage sheet opened", activity.ui.sheetOpen());
        assertNotNull(find(activity.ui.root, "Telegram storage sheet"));
        assertNotNull(find(activity.ui.root, "Clear Telegram caches"));
        assertNotNull(find(activity.ui.root, "Measure Telegram storage again"));
        tap("Clear Telegram caches");
        tapDialog("Cancel");
        activity.ui.closeSheet(false);
        idle();

        // When Aidoku is running, Aidoku is at the top, busy banner explains why and offers quick Stop / Return.
        String runningEleven = runningState(false).replace(
                "\"Aidoku.app\",\"Feather.app\",\"Yattee.app\",\"GLESProbe.app\"", elevenApps);
        push(runningEleven);
        activity.showLauncher(SurfaceUi.TAB_APPS);
        idle();
        assertNotNull("unified header keeps count while busy", findText(activity.ui.root, "INSTALLED APPS (11)"));
        assertNotNull("busy banner explains why", find(activity.ui.root, "Apps busy: Stop Aidoku first"));
        assertNotNull("quick Return button", find(activity.ui.root, "Return to running guest"));
        assertNotNull("quick Stop button", find(activity.ui.root, "Stop running guest"));
        View busyLaunch = find(activity.ui.root, "Launch Telegram");
        assertNotNull(busyLaunch);
        assertFalse("Launch disabled while busy", busyLaunch.isEnabled());
        assertNotNull("Telegram card explains why busy",
                findPrefix(activity.ui.root, "Telegram: Busy. "));
        assertNotNull("Aidoku card is running", find(activity.ui.root, "Resume Aidoku"));

        // Quick Stop button in the busy banner opens the Aidoku stop confirmation dialog.
        tap("Stop running guest");
        tapDialog("Stop");
        assertTrue(Core.calls.contains("stop"));

        // Returning to Apps tab after cooldown refreshes device state to pick up newly staged bundles.
        Core.calls.clear();
        org.robolectric.Shadows.shadowOf(android.os.Looper.getMainLooper())
                .idleFor(java.time.Duration.ofMillis(6000));
        activity.selectTab(SurfaceUi.TAB_STATUS);
        Core.calls.clear();
        activity.selectTab(SurfaceUi.TAB_APPS);
        idle();
        assertTrue("returning to Apps triggers device refresh", Core.calls.contains("refresh 0"));
    }
}
