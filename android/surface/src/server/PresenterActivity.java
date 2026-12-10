package org.ioswine.surface;

import android.app.Activity;
import android.app.AlertDialog;
import android.content.ActivityNotFoundException;
import android.content.ClipData;
import android.content.ClipboardManager;
import android.content.ContentResolver;
import android.content.Intent;
import android.content.SharedPreferences;
import android.content.pm.ActivityInfo;
import android.content.pm.PackageManager;
import android.content.pm.ResolveInfo;
import android.content.res.AssetFileDescriptor;
import android.content.res.Configuration;
import android.database.Cursor;
import android.graphics.Insets;
import android.graphics.PixelFormat;
import android.hardware.display.DisplayManager;
import android.net.Uri;
import android.os.Build;
import android.os.Bundle;
import android.os.CancellationSignal;
import android.os.Handler;
import android.os.Looper;
import android.os.ParcelFileDescriptor;
import android.os.SystemClock;
import android.provider.OpenableColumns;
import android.text.Editable;
import android.text.TextWatcher;
import android.util.Log;
import android.view.Display;
import android.view.DisplayCutout;
import android.view.KeyEvent;
import android.view.MotionEvent;
import android.view.SurfaceHolder;
import android.view.View;
import android.view.WindowInsets;
import android.view.WindowInsetsController;
import android.view.WindowManager;
import android.view.inputmethod.InputMethodManager;
import android.widget.EditText;
import android.widget.LinearLayout;
import android.widget.TextView;
import android.widget.Toast;

import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.RandomAccessFile;
import java.lang.ref.WeakReference;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.util.List;
import java.util.Locale;
import java.util.Map;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicBoolean;

import static org.ioswine.surface.SurfaceModel.Settings;
import static org.ioswine.surface.SurfaceModel.Status;

/**
 * The ioswine presenter: an iOS-style launcher (Apps, Status, Settings) over
 * a viewer whose SurfaceView is the guest's window. The native core
 * (server.c via presenter_jni.c) owns ISWS v1, IWC1 scanout and every su
 * action; this Activity hosts the views, Android pickers and Custom Tabs.
 *
 * Agent hooks (Intent extras, also on a running task via onNewIntent):
 * ioswine.autoLaunch=aidoku|yattee|feather, ioswine.tab=apps|status|settings|viewer,
 * ioswine.scanoutTiming=true, ioswine.scanoutVote60=true, ioswine.clipboardBridge=true.
 * Root/shell agents launch, stop and query through AutomationReceiver instead.
 * The current state is written to files/status.json and logged as "ioswine-ui".
 */
public final class PresenterActivity extends Activity {
    /** The native core; loaded before the first native call (and replaceable in host tests). */
    private static final class Library {
        static { System.loadLibrary("ioswine-surface"); }
        static void load() { }
    }

    private static final String TAG = "ioswine-ui";
    private static final String[] APPS = SurfaceModel.APP_NAMES;
    private static final int PICK_OK = 0;
    private static final int PICK_CANCELLED = 1;
    private static final int PICK_ERROR = 2;
    private static final int SAFARI_CLOSED = 0;
    private static final int SAFARI_UNAVAILABLE = 1;
    private static final int SAFARI_ERROR = 2;
    private static final int SAFARI_MAX_URL = 2048;
    // protocol.h ISWS_AUTH_MAX_URL: Google OIDC callbacks often exceed 2048 bytes.
    static final int AUTH_MAX_URL = 8192;
    private static final int AUTH_OK = 0;
    private static final int AUTH_CANCELED = 1;
    private static final int AUTH_UNAVAILABLE = 2;
    private static final int AUTH_ERROR = 3;
    private static final int AUTH_FLAG_EPHEMERAL = 1;
    private static final int AUTH_CALLBACK_CUSTOM_SCHEME = 0;
    private static final int AUTH_CALLBACK_HTTPS = 1;
    private static final int AUTH_MAX_SCHEME = 253;
    private static final int AUTH_MAX_HOST = 253;
    private static final int AUTH_MAX_PATH = 255;
    private static final int AUTH_RESULT_VERIFICATION_FAILED = 2;
    private static final int AUTH_RESULT_VERIFICATION_TIMED_OUT = 3;
    private static final String CUSTOM_TABS_SERVICE = "android.support.customtabs.action.CustomTabsService";
    private static final String CATEGORY_AUTH_TAB = "androidx.browser.auth.category.AuthTab";
    private static final String CATEGORY_EPHEMERAL_BROWSING = "androidx.browser.customtabs.category.EphemeralBrowsing";
    private static final String EXTRA_CUSTOM_TABS_SESSION = "android.support.customtabs.extra.SESSION";
    private static final String EXTRA_CUSTOM_TABS_TITLE_VISIBILITY = "android.support.customtabs.extra.TITLE_VISIBILITY";
    private static final String EXTRA_LAUNCH_AUTH_TAB = "androidx.browser.auth.extra.LAUNCH_AUTH_TAB";
    private static final String EXTRA_REDIRECT_SCHEME = "androidx.browser.auth.extra.REDIRECT_SCHEME";
    private static final String EXTRA_HTTPS_REDIRECT_HOST = "androidx.browser.auth.extra.HTTPS_REDIRECT_HOST";
    private static final String EXTRA_HTTPS_REDIRECT_PATH = "androidx.browser.auth.extra.HTTPS_REDIRECT_PATH";
    private static final String EXTRA_ENABLE_EPHEMERAL_BROWSING = "androidx.browser.customtabs.extra.ENABLE_EPHEMERAL_BROWSING";
    private static final String CHROME_PACKAGE = "com.android.chrome";
    private static final int CUSTOM_TABS_SHOW_PAGE_TITLE = 1;
    static final String EXTRA_TIMING = "ioswine.scanoutTiming";
    static final String EXTRA_VOTE60 = "ioswine.scanoutVote60";
    static final String EXTRA_AUTO_LAUNCH = "ioswine.autoLaunch";
    static final String EXTRA_TAB = "ioswine.tab";
    /* presenter_host.h APP_CMD_* values forwarded by nativeLifecycle */
    private static final int CMD_GAINED_FOCUS = 5, CMD_LOST_FOCUS = 6, CMD_START = 8, CMD_RESUME = 9,
            CMD_PAUSE = 10, CMD_STOP = 11;
    private static final long POLL_MS = 1000;
    private static final long BACK_LONG_PRESS_MS = 700; // server.c: a longer Back stops the guest
    private static final long APPS_REFRESH_MIN_MS = 5000;

    private static native int importTarget();
    private static native boolean startImport(int app);
    private static native boolean importValid(long ticket);
    private static native boolean finishImport(long ticket, String status);
    private static native boolean guestImportValid(long ticket);
    private static native boolean finishGuestImport(long ticket, int status, String subdir, String leaf, String message);
    private static native boolean safariValid(long ticket);
    private static native boolean finishSafari(long ticket, int status);
    private static native boolean authValid(long ticket);
    private static native boolean finishAuth(long ticket, int status, String url);
    private native void timingDisplay(int displayId, int modeId, long periodNs, boolean vote60);
    private native boolean nativeAttach(int densityDpi, boolean landscape);
    private native void nativeDetach();
    private native void nativeSurfaceChanged(android.view.Surface surface, int width, int height);
    private native void nativeSurfaceDestroyed();
    private native void nativeSystemBars(int top, int bottom);
    private native void nativeConfig(int densityDpi, boolean landscape);
    private native void nativeLifecycle(int cmd);
    private static native void nativeViewerVisible(boolean visible);
    private static native boolean nativeTouch(int action, int count, int[] ids, float[] xy, float[] pressure,
                                              int history, float[] historyXy, long[] sampleTimesNs);
    private static native boolean nativeKey(int code, int action, int repeat);
    private static native boolean nativeSelectApp(int app);
    private static native boolean nativeLaunch(int app, int renderer, int screen, int credits, boolean glass,
                                               boolean trustd, boolean playback, boolean clipboard);
    private static native boolean nativeStop(boolean force);
    private static native void nativeProbeLaunch();
    private static native void nativeRefresh(int storageMask);
    private static native boolean nativePurgeCache(int app);
    private static native String nativeState();
    private static native String nativeLog();
    private static native byte[] nativeReadAppIcon(String bundleName);

    private static final Handler MAIN = new Handler(Looper.getMainLooper());
    private static final AtomicBoolean STATE_POSTED = new AtomicBoolean();
    private static volatile WeakReference<PresenterActivity> live = new WeakReference<>(null);

    /** From any native thread after a state change (launch, stop, HELLO, probe). */
    static void onNativeStateChanged() {
        if (!STATE_POSTED.compareAndSet(false, true)) return;
        MAIN.post(() -> {
            STATE_POSTED.set(false);
            PresenterActivity a = live.get();
            if (a != null) a.refreshState();
        });
    }

    private DisplayManager timingManager;
    private final DisplayManager.DisplayListener timingListener = new DisplayManager.DisplayListener() {
        public void onDisplayAdded(int id) { reportTimingDisplay(); }
        public void onDisplayChanged(int id) { reportTimingDisplay(); }
        public void onDisplayRemoved(int id) { reportTimingDisplay(); }
    };

    private void reportTimingDisplay() {
        if (timingManager == null) return;
        View decor = getWindow().peekDecorView();
        Display d = decor != null && decor.isAttachedToWindow() ? decor.getDisplay() : null;
        if (resumed && hasWindowFocus() && d != null && d.isValid() && d.getDisplayId() == Display.DEFAULT_DISPLAY
                && d.getState() == Display.STATE_ON) {
            Display.Mode mode = d.getMode();
            float hz = mode.getRefreshRate(); // actual mode, never preferredDisplayModeId or our vote
            if (Float.isFinite(hz) && hz > 0 && mode.getModeId() > 0) {
                timingDisplay(d.getDisplayId(), mode.getModeId(), Math.round(1e9 / hz), vote60Enabled());
                return;
            }
        }
        timingDisplay(-1, 0, 0, false);
    }

    /** FrameTimeline markers: Settings or the ioswine.scanoutTiming Intent extra. */
    boolean timingEnabled() { return settings.timing || intentTiming; }
    private boolean vote60Enabled() { return settings.vote60 || intentVote60; }

    private void updateTimingListener() {
        boolean want = attached && timingEnabled();
        if (want && timingManager == null) {
            timingManager = getSystemService(DisplayManager.class);
            timingManager.registerDisplayListener(timingListener, null); // owning UI Looper
        } else if (!want && timingManager != null) {
            timingDisplay(-1, 0, 0, false);
            timingManager.unregisterDisplayListener(timingListener);
            timingManager = null;
        }
        reportTimingDisplay();
    }

    @Override public void onWindowFocusChanged(boolean focused) {
        super.onWindowFocusChanged(focused);
        if (attached) nativeLifecycle(focused ? CMD_GAINED_FOCUS : CMD_LOST_FOCUS);
        windowFocused = focused;
        syncClipboardFocus();
        reportTimingDisplay();
    }

    @Override public void onAttachedToWindow() { super.onAttachedToWindow(); reportTimingDisplay(); }

    @Override public void onConfigurationChanged(Configuration config) {
        super.onConfigurationChanged(config);
        if (attached) nativeConfig(config.densityDpi, config.orientation == Configuration.ORIENTATION_LANDSCAPE);
        if (ui != null) {
            ui.rebuildLauncher(night());
            ui.bindAll(status, settings);
            chromeKey = "";
            updateChrome();
        }
        reportTimingDisplay(); // includes Activity/window moves to a different display
    }

    @Override public void onDetachedFromWindow() {
        if (timingManager != null) timingDisplay(-1, 0, 0, false);
        super.onDetachedFromWindow();
    }

    private static final class Request {
        final long ticket;
        final int app, code;
        final boolean guestMode;
        final long requestId;
        final String mimeType;
        final CancellationSignal cancellation = new CancellationSignal();
        boolean copying, cancelled, committing;
        InputStream source;
        Process helper;
        Request(long ticket, int app, int code) {
            this(ticket, app, code, false, 0L, "*/*");
        }
        Request(long ticket, int app, int code, boolean guestMode, long requestId, String mimeType) {
            this.ticket = ticket;
            this.app = app;
            this.code = code;
            this.guestMode = guestMode;
            this.requestId = requestId;
            this.mimeType = DocumentTransfer.sanitizeMime(mimeType);
        }
    }

    private static final class SafariRequest {
        final long ticket;
        final int code;
        SafariRequest(long ticket, int code) {
            this.ticket = ticket;
            this.code = code;
        }
    }

    private static final class AuthRequest {
        final long ticket;
        final int code;
        final int callbackType;
        final String callbackA;
        final String callbackB;
        AuthRequest(long ticket, int code, int callbackType, String callbackA, String callbackB) {
            this.ticket = ticket;
            this.code = code;
            this.callbackType = callbackType;
            this.callbackA = callbackA;
            this.callbackB = callbackB;
        }
    }

    private Request current; // UI thread only
    private SafariRequest safariRequest; // UI thread only
    private AuthRequest authRequest; // UI thread only
    private MediaExportBridge media; // export, share, gallery import and save requests
    private int lastCode;
    private int interruptedPickerCode;
    private boolean resumed, destroying;
    private Runnable pendingDialog;
    private AlertDialog progress;

    // Presenter UI state (UI thread only)
    SurfaceUi ui;
    AppIcons icons;
    Settings settings = Settings.defaults(false);
    Status status = Status.EMPTY;
    private SharedPreferences prefs;
    private boolean attached, started, intentTiming, intentVote60;
    private boolean scanoutBuild, twoCreditBuild;
    private int attachTries;
    private ClipboardBridge clipboardBridge;
    private long clipboardStartedAt;
    private boolean windowFocused; // last onWindowFocusChanged value
    private int pendingAutoLaunch = -1;
    private int pendingImport = -1, relaunchAfterImport = -1, relaunchAfterStop = -1;
    private long pendingSince;
    private String chromeKey = "";
    private int barsTop = -1, barsBottom; // stable system bars over the edge-to-edge guest view
    private long lastLogFetch, lastSnapshotWrite;
    private long nextLaunchProbe;
    private long lastAppsRefreshMs = -APPS_REFRESH_MIN_MS;
    private long frameWaitSince, frameWaitPid = -1; // viewer in front without a real guest frame
    private long framedPid = -1;
    private static long autoLaunchAt, autoFirstFrameMs = -1; // last accepted automation LAUNCH (elapsedRealtime) // a guest that has already drawn: a later wait is a resume, not a cold launch
    private int framePhase = -1;
    private String lastSnapshotKey = "";
    private final int[] touchIds = new int[16];
    private final float[] touchXy = new float[32];
    private final float[] touchPressure = new float[16];
    private final float[] touchHistory = new float[8 * 32];
    private final long[] touchTimesNs = new long[9]; // up to eight historical samples, then the current one

    private final Runnable poll = new Runnable() {
        @Override public void run() {
            refreshState();
            if (started) MAIN.postDelayed(this, POLL_MS);
        }
    };

    @Override protected void onCreate(Bundle saved) {
        Library.load();
        super.onCreate(saved);
        live = new WeakReference<>(this);
        lastCode = saved == null ? 0 : saved.getInt("lastPickerCode");
        interruptedPickerCode = saved == null ? 0 : saved.getInt("pendingPickerCode");
        prefs = getSharedPreferences("ioswine.settings", MODE_PRIVATE);

        if (Build.VERSION.SDK_INT >= 30) getWindow().setDecorFitsSystemWindows(false);
        getWindow().setBackgroundDrawable(new android.graphics.drawable.ColorDrawable(0xFF000000));
        icons = new AppIcons(this, PresenterActivity::nativeReadAppIcon);
        ui = new SurfaceUi(this, night());
        setContentView(ui.root);
        ui.root.setOnApplyWindowInsetsListener((v, insets) -> applyInsets(insets));

        SurfaceHolder holder = ui.surface.getHolder();
        holder.setFormat(PixelFormat.OPAQUE); // letterbox bars stay black
        holder.addCallback(new SurfaceHolder.Callback() {
            @Override public void surfaceCreated(SurfaceHolder h) { }
            @Override public void surfaceChanged(SurfaceHolder h, int format, int width, int height) {
                if (attached) nativeSurfaceChanged(h.getSurface(), width, height);
            }
            @Override public void surfaceDestroyed(SurfaceHolder h) {
                if (attached) nativeSurfaceDestroyed();
            }
        });
        ui.surface.setOnTouchListener((v, e) -> forwardTouch(e));

        media = MediaExportBridge.create(this, () -> current != null || safariRequest != null || authRequest != null);
        handleIntent(getIntent());
        attach();
        updateChrome();
    }

    @Override protected void onNewIntent(Intent intent) {
        super.onNewIntent(intent);
        setIntent(intent);
        handleIntent(intent);
        refreshState();
    }

    private void attach() {
        if (attached || isFinishing() || isDestroyed()) return;
        Configuration c = getResources().getConfiguration();
        attached = nativeAttach(c.densityDpi, c.orientation == Configuration.ORIENTATION_LANDSCAPE);
        if (!attached) {
            // A previous instance can still be detaching (singleTask relaunch).
            if (++attachTries < 40) MAIN.postDelayed(this::attach, 150);
            else Log.e(TAG, "presenter attach failed");
            return;
        }
        Status build = Status.parse(nativeState());
        scanoutBuild = build.bool("build.scanout");
        twoCreditBuild = build.bool("build.twoCredits");
        settings = Settings.fromMap(prefs.getAll(), scanoutBuild);
        nativeViewerVisible(false); // the launcher is in front until a guest says HELLO
        if (barsTop >= 0) nativeSystemBars(barsTop, barsBottom); // before the window: one mapping
        SurfaceHolder h = ui.surface.getHolder();
        if (h.getSurface() != null && h.getSurface().isValid() && h.getSurfaceFrame().width() > 0)
            nativeSurfaceChanged(h.getSurface(), h.getSurfaceFrame().width(), h.getSurfaceFrame().height());
        if (started) nativeLifecycle(CMD_START);
        if (resumed) nativeLifecycle(CMD_RESUME);
        if (hasWindowFocus()) nativeLifecycle(CMD_GAINED_FOCUS);
        updateClipboard();
        updateTimingListener();
        Log.i(TAG, "attached scanout=" + scanoutBuild + " twoCredits=" + twoCreditBuild + " settings=" + settings.toJson());
        refreshState();
        ui.bindAll(status, settings);
    }

    private void handleIntent(Intent intent) {
        if (intent == null) return;
        intentTiming = intent.getBooleanExtra(EXTRA_TIMING, false);
        intentVote60 = intent.getBooleanExtra(EXTRA_VOTE60, false);
        String auto = intent.getStringExtra(EXTRA_AUTO_LAUNCH);
        if (auto != null) {
            pendingAutoLaunch = SurfaceModel.appIndex(auto.trim().toLowerCase(Locale.ROOT));
            if (pendingAutoLaunch < 0) Log.w(TAG, "ignored ioswine.autoLaunch: not aidoku, yattee or feather");
        }
        String tab = intent.getStringExtra(EXTRA_TAB);
        if (tab != null && ui != null) {
            switch (tab.trim().toLowerCase(Locale.ROOT)) {
                case "apps": showLauncher(SurfaceUi.TAB_APPS); break;
                case "status": showLauncher(SurfaceUi.TAB_STATUS); break;
                case "settings": showLauncher(SurfaceUi.TAB_SETTINGS); break;
                case "viewer": showViewerNow(); break;
                default: Log.w(TAG, "ignored ioswine.tab: not apps, status, settings or viewer"); break;
            }
        }
        if (attached) {
            updateTimingListener();
            updateClipboard();
        }
    }

    @Override protected void onStart() {
        super.onStart();
        started = true;
        frameWaitSince = 0; // a returning window waits for its own first frame
        if (clipboardBridge != null) clipboardBridge.onForegroundChanged(true);
        if (attached) {
            nativeLifecycle(CMD_START);
            if (ui != null && !ui.viewerShown() && ui.tab() == SurfaceUi.TAB_APPS) refreshAppsIfStale();
        }
        MAIN.removeCallbacks(poll);
        MAIN.post(poll);
    }

    @Override protected void onResume() {
        super.onResume();
        if (attached) nativeLifecycle(CMD_RESUME);
    }

    @Override protected void onStop() {
        started = false;
        if (clipboardBridge != null) clipboardBridge.onForegroundChanged(false);
        MAIN.removeCallbacks(poll);
        if (attached) nativeLifecycle(CMD_STOP);
        super.onStop();
    }

    @Override protected void onSaveInstanceState(Bundle state) {
        super.onSaveInstanceState(state);
        state.putInt("lastPickerCode", lastCode);
        state.putInt("pendingPickerCode", current != null && !current.copying ? current.code : interruptedPickerCode);
        // No URI, grant or uncommitted request is restored into a new Activity.
    }

    @Override protected void onPostResume() {
        super.onPostResume();
        resumed = true;
        reportTimingDisplay();
        Runnable show = pendingDialog;
        pendingDialog = null;
        if (show != null) show.run();
    }

    @Override protected void onPause() {
        resumed = false;
        if (attached) nativeLifecycle(CMD_PAUSE);
        reportTimingDisplay();
        super.onPause();
    }

    // ------------------------------------------------------------------
    // Window: insets, bars, keep-screen-on
    // ------------------------------------------------------------------

    private boolean night() {
        return (getResources().getConfiguration().uiMode & Configuration.UI_MODE_NIGHT_MASK) == Configuration.UI_MODE_NIGHT_YES;
    }

    @SuppressWarnings("deprecation")
    private WindowInsets applyInsets(WindowInsets insets) {
        int l, t, r, b, stableTop, stableBottom;
        if (Build.VERSION.SDK_INT >= 30) {
            Insets bars = insets.getInsets(WindowInsets.Type.systemBars() | WindowInsets.Type.displayCutout());
            l = bars.left; t = bars.top; r = bars.right; b = bars.bottom;
            // Hidden bars still count: the guest must not move when the status bar hides.
            Insets stable = insets.getInsetsIgnoringVisibility(WindowInsets.Type.systemBars() |
                    WindowInsets.Type.displayCutout());
            stableTop = stable.top;
            stableBottom = stable.bottom;
        } else {
            l = insets.getSystemWindowInsetLeft();
            t = insets.getSystemWindowInsetTop();
            r = insets.getSystemWindowInsetRight();
            b = insets.getSystemWindowInsetBottom();
            DisplayCutout cut = insets.getDisplayCutout();
            if (cut != null) {
                l = Math.max(l, cut.getSafeInsetLeft());
                t = Math.max(t, cut.getSafeInsetTop());
                r = Math.max(r, cut.getSafeInsetRight());
                b = Math.max(b, cut.getSafeInsetBottom());
            }
            stableTop = Math.max(insets.getStableInsetTop(), cut != null ? cut.getSafeInsetTop() : 0);
            stableBottom = Math.max(insets.getStableInsetBottom(), cut != null ? cut.getSafeInsetBottom() : 0);
        }
        ui.applyInsets(l, t, r, b);
        if (stableTop != barsTop || stableBottom != barsBottom) {
            barsTop = stableTop;
            barsBottom = stableBottom;
            if (attached) nativeSystemBars(barsTop, barsBottom);
        }
        return Build.VERSION.SDK_INT >= 30 ? WindowInsets.CONSUMED : insets.consumeSystemWindowInsets();
    }

    /** Light status bar (dark glyphs) over the viewer: what the guest asked for, as on an iPhone. */
    static boolean viewerLightStatusBar(Status s, boolean night) {
        if (!s.frameShown()) return false; // black viewer until the first frame
        String style = s.str("session.statusBar");
        return style.isEmpty() ? !night : style.equals("dark");
    }

    /** Status bar always visible unless Settings or the guest hide it in the viewer; never sticky-immersive by default. */
    @SuppressWarnings("deprecation")
    private void updateChrome() {
        if (ui == null) return;
        boolean viewer = ui.viewerShown();
        boolean light = viewer ? viewerLightStatusBar(status, night()) : !night();
        boolean lightNav = !viewer && !night(); // the viewer's letterbox under the gesture bar is black
        boolean hideStatus = viewer && (!settings.statusBar || status.bool("session.statusBarHidden"));
        boolean keepOn = viewer && settings.keepScreenOn && status.guest();
        String key = viewer + "/" + light + "/" + lightNav + "/" + hideStatus + "/" + keepOn;
        if (key.equals(chromeKey)) return;
        chromeKey = key;
        // The guest scene is portrait-only (FrontBoard interfaceOrientation
        // portrait): rotating the viewer only shrank it into a pillarboxed
        // strip and renegotiated scanout. The launcher still follows the sensor.
        setRequestedOrientation(viewer ? ActivityInfo.SCREEN_ORIENTATION_PORTRAIT
                                       : ActivityInfo.SCREEN_ORIENTATION_FULL_SENSOR);
        if (Build.VERSION.SDK_INT >= 30) {
            WindowInsetsController c = getWindow().getInsetsController();
            if (c != null) {
                int mask = WindowInsetsController.APPEARANCE_LIGHT_STATUS_BARS |
                        WindowInsetsController.APPEARANCE_LIGHT_NAVIGATION_BARS;
                c.setSystemBarsAppearance((light ? WindowInsetsController.APPEARANCE_LIGHT_STATUS_BARS : 0) |
                        (lightNav ? WindowInsetsController.APPEARANCE_LIGHT_NAVIGATION_BARS : 0), mask);
                if (hideStatus) {
                    c.setSystemBarsBehavior(WindowInsetsController.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE);
                    c.hide(WindowInsets.Type.statusBars());
                } else {
                    c.show(WindowInsets.Type.statusBars());
                }
            }
        } else {
            int flags = View.SYSTEM_UI_FLAG_LAYOUT_STABLE | View.SYSTEM_UI_FLAG_LAYOUT_FULLSCREEN |
                    View.SYSTEM_UI_FLAG_LAYOUT_HIDE_NAVIGATION;
            if (light) flags |= View.SYSTEM_UI_FLAG_LIGHT_STATUS_BAR;
            if (lightNav) flags |= View.SYSTEM_UI_FLAG_LIGHT_NAVIGATION_BAR;
            if (hideStatus) flags |= View.SYSTEM_UI_FLAG_FULLSCREEN | View.SYSTEM_UI_FLAG_IMMERSIVE_STICKY;
            getWindow().getDecorView().setSystemUiVisibility(flags);
        }
        if (keepOn) getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        else getWindow().clearFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
    }

    // ------------------------------------------------------------------
    // Guest input
    // ------------------------------------------------------------------

    /** SurfaceView coordinates are the guest window's pixels: no transform. */
    private boolean forwardTouch(MotionEvent e) {
        if (!attached || !ui.viewerShown()) return false;
        if (e.getActionMasked() == MotionEvent.ACTION_DOWN) ui.showChrome(false);
        int count = Math.min(e.getPointerCount(), touchIds.length);
        for (int i = 0; i < count; i++) {
            touchIds[i] = e.getPointerId(i);
            touchXy[2 * i] = e.getX(i);
            touchXy[2 * i + 1] = e.getY(i);
            touchPressure[i] = e.getPressure(i);
        }
        int history = 0;
        if (e.getActionMasked() == MotionEvent.ACTION_MOVE) {
            int histTotal = e.getHistorySize();
            history = Math.min(histTotal, 8);
            int histStart = histTotal - history;
            for (int h = 0; h < history; h++) {
                int srcH = histStart + h;
                touchTimesNs[h] = Build.VERSION.SDK_INT >= 34 ? e.getHistoricalEventTimeNanos(srcH)
                        : e.getHistoricalEventTime(srcH) * 1_000_000L;
                for (int i = 0; i < count; i++) {
                    touchHistory[h * 2 * count + 2 * i] = e.getHistoricalX(i, srcH);
                    touchHistory[h * 2 * count + 2 * i + 1] = e.getHistoricalY(i, srcH);
                }
            }
        }
        touchTimesNs[history] = Build.VERSION.SDK_INT >= 34 ? e.getEventTimeNanos() : e.getEventTime() * 1_000_000L;
        nativeTouch(e.getAction(), count, touchIds, touchXy, touchPressure, history, touchHistory, touchTimesNs);
        return true;
    }

    @Override public boolean dispatchKeyEvent(KeyEvent e) {
        if (attached && ui != null && ui.viewerShown() && !ui.sheetOpen() &&
                nativeKey(e.getKeyCode(), e.getAction(), e.getRepeatCount())) {
            // The guest still gets Back (keyboard dismissal, long-press stop); a
            // short Back also reveals or hides the viewer's control bar.
            if (e.getKeyCode() == KeyEvent.KEYCODE_BACK && e.getAction() == KeyEvent.ACTION_UP &&
                    !e.isCanceled() && e.getEventTime() - e.getDownTime() < BACK_LONG_PRESS_MS) {
                ui.toggleChrome();
            }
            return true;
        }
        return super.dispatchKeyEvent(e);
    }

    @SuppressWarnings("deprecation")
    @Override public void onBackPressed() {
        if (ui == null) { super.onBackPressed(); return; }
        if (ui.closeSheet(true)) return;
        if (ui.viewerShown()) { showLauncher(SurfaceUi.TAB_APPS); return; }
        if (ui.tab() != SurfaceUi.TAB_APPS) { selectTab(SurfaceUi.TAB_APPS); return; }
        moveTaskToBack(true); // keep the presenter (and a running guest's window) alive
    }

    /** ISWS_MSG_KEYBOARD from the guest: best effort until an InputConnection exists. */
    @SuppressWarnings("deprecation")
    private void requestSoftInput(boolean show) {
        runOnUiThread(() -> {
            if (isDestroyed() || ui == null) return;
            InputMethodManager imm = getSystemService(InputMethodManager.class);
            if (imm == null) return;
            if (show) {
                ui.surface.requestFocus();
                imm.showSoftInput(ui.surface, InputMethodManager.SHOW_FORCED);
            } else {
                imm.hideSoftInputFromWindow(ui.surface.getWindowToken(), 0);
            }
        });
    }

    // ------------------------------------------------------------------
    // State
    // ------------------------------------------------------------------

    void refreshState() {
        if (!attached || ui == null || isDestroyed()) return;
        Status next = Status.parse(nativeState());
        if (!next.valid()) return;
        Status prev = status;
        status = next;
        updateClipboard();
        if (next.guest() && next.bool("launch.clipboard") && (!prev.guest() || next.num("session.pid", 0) != prev.num("session.pid", 0)))
            nativeRefresh(0); // Read this loader's startup result after HELLO.
        if (next.guest() && !prev.guest()) {
            Log.i(TAG, "guest connected app=" + next.guestApp() + " pid=" + next.num("session.pid", 0) +
                    " backend=" + SurfaceModel.backend(next));
            if (pendingImport < 0) showViewerNow();
        } else if (!next.guest() && prev.guest()) {
            Log.i(TAG, "guest disconnected status=" + next.str("launcher.status"));
            if (ui.viewerShown()) showLauncher(SurfaceUi.TAB_APPS);
        }
        if (prev.bool("launcher.launching") != next.bool("launcher.launching")) {
            Log.i(TAG, (next.bool("launcher.launching") ? "launching " + next.str("launcher.launchingApp")
                    : "launch.sh returned rc=" + next.num("launcher.lastLaunchRc", -1)));
        }
        driveFlows(next);
        if (autoLaunchAt > 0 && autoFirstFrameMs < 0 && next.frameShown()) {
            autoFirstFrameMs = SystemClock.elapsedRealtime() - autoLaunchAt;
            Log.i(AutomationReceiver.TAG, "first frame " + SurfaceModel.guestLabel(next) + " firstFrameMs=" + autoFirstFrameMs);
        }
        AutomationReceiver.drive(this, next);
        if (ui.viewerShown() && !next.guestConnected()) showLauncher(SurfaceUi.TAB_APPS);
        trackFrames();
        long now = SystemClock.uptimeMillis();
        if (started && ui.starting(next) && now >= nextLaunchProbe) {
            nextLaunchProbe = now + 1000;
            nativeProbeLaunch(); // no storage walk, checksumming or listener restart
            fetchLog();
        }
        ui.bind(next, settings);
        updateChrome();
        if (!ui.viewerShown() && ui.tab() == SurfaceUi.TAB_STATUS && now - lastLogFetch > 3000) fetchLog();
        writeAgentSnapshot(now);
    }

    private void fetchLog() {
        lastLogFetch = SystemClock.uptimeMillis();
        Status log = Status.parse(nativeLog());
        ui.bindLog(log.str("tail"), log.num("startEpoch", 0));
    }

    /** Multi-step actions that wait for the native state: auto-launch, stop-then-import, restarts. */
    private void driveFlows(Status s) {
        boolean stopped = s.bool("device.probed") && s.bool("launcher.idle") && !s.guestConnected() &&
                !s.bool("device.loaderRunning");
        long now = SystemClock.uptimeMillis();
        if (pendingAutoLaunch >= 0 && s.bool("device.probed")) {
            int app = pendingAutoLaunch;
            pendingAutoLaunch = -1;
            if (s.guest() && SurfaceModel.APP_KEYS[app].equals(s.guestApp())) showViewerNow();
            else if (stopped) launchApp(app);
            else toast("ioswine.autoLaunch: another guest is active");
        }
        if (pendingImport >= 0) {
            if (stopped) {
                int app = pendingImport;
                pendingImport = -1;
                nativeSelectApp(app);
                if (startImport(app)) relaunchAfterImport = app;
                else toast("Import unavailable. Try again from the Apps tab.");
            } else if (now - pendingSince > 20000) {
                pendingImport = -1;
                toast("The guest did not stop in time.");
            }
        }
        if (relaunchAfterStop >= 0) {
            if (stopped) {
                int app = relaunchAfterStop;
                relaunchAfterStop = -1;
                launchApp(app);
            } else if (now - pendingSince > 20000) {
                relaunchAfterStop = -1;
            }
        }
    }

    private void importFinished(int app) {
        if (relaunchAfterImport == app) {
            relaunchAfterImport = -1;
            MAIN.postDelayed(() -> launchApp(app), 300);
        }
    }

    /** files/status.json: UI mode, Settings and the native snapshot, for root-capable agents.
     *  Written on every state transition, otherwise (live counters) at most every 15 s. */
    private void writeAgentSnapshot(long now) {
        String stage = ui.starting(status) ? ui.launchStage(status) : "";
        String failure = ui.failure(status);
        String key = ui.viewerShown() + "/" + ui.tab() + "/" + ui.sheetOpen() + "/" + status.guest() + "/" +
                stage + "/" + failure + "/" + SurfaceUi.activeBundleName() + "/" +
                status.guestApp() + "/" + status.bool("launcher.launching") + "/" + status.bool("launcher.stopping") +
                "/" + status.bool("launcher.idle") + "/" + status.str("launcher.status") + "/" +
                status.num("presenter.listenAttempts", 0) + "/" + status.num("scanout.listenAttempts", 0) + "/" +
                status.bool("scanout.active") + "/" + status.bool("device.probed") + "/" + clipboardRunning() + "/" + settings.toJson();
        if (key.equals(lastSnapshotKey) && now - lastSnapshotWrite < 15000) return;
        String snapshot = "{\"ui\":{\"mode\":" + SurfaceModel.Json.quote(ui.viewerShown() ? "viewer" : "launcher") +
                ",\"tab\":" + SurfaceModel.Json.quote(SurfaceUi.TAB_NAMES[ui.tab()].toLowerCase(Locale.ROOT)) +
                ",\"sheet\":" + ui.sheetOpen() + ",\"pill\":" + SurfaceModel.Json.quote(SurfaceModel.pill(status, settings.compactPill)) +
                ",\"launchStage\":" + SurfaceModel.Json.quote(stage) + ",\"launchFailure\":" + SurfaceModel.Json.quote(failure) +
                ",\"activeBundle\":" + SurfaceModel.Json.quote(SurfaceUi.activeBundleName()) +
                ",\"clipboardListening\":" + clipboardRunning() + ",\"display\":" + SurfaceModel.Json.quote(displaySummary()) +
                "},\"settings\":" + settings.toJson() +
                ",\"launchEnv\":" + SurfaceModel.Json.quote(settings.launchEnv(twoCreditBuild, gpuCandidate())) +
                ",\"native\":" + status.json + "}";
        lastSnapshotKey = key;
        lastSnapshotWrite = now;
        File dir = getFilesDir();
        File tmp = new File(dir, "status.json.tmp");
        try (FileOutputStream out = new FileOutputStream(tmp)) {
            out.write(snapshot.getBytes(StandardCharsets.UTF_8));
        } catch (IOException e) {
            return;
        }
        if (!tmp.renameTo(new File(dir, "status.json"))) tmp.delete();
    }

    // ------------------------------------------------------------------
    // Actions used by SurfaceUi
    // ------------------------------------------------------------------

    interface Edit { void apply(Settings s); }

    void editSettings(Edit edit) {
        Settings before = settings.copy();
        edit.apply(settings);
        if (!scanoutBuild) settings.renderer = Settings.RENDERER_CPU;
        saveSettings();
        if (before.clipboard != settings.clipboard) updateClipboard();
        if (before.timing != settings.timing || before.vote60 != settings.vote60) updateTimingListener();
        updateChrome();
        ui.bind(status, settings);
    }

    private void saveSettings() {
        SharedPreferences.Editor e = prefs.edit().clear();
        for (Map.Entry<String, Object> kv : settings.toMap().entrySet()) {
            if (kv.getValue() instanceof Boolean) e.putBoolean(kv.getKey(), (Boolean) kv.getValue());
            else e.putString(kv.getKey(), String.valueOf(kv.getValue()));
        }
        e.apply();
        Log.i(TAG, "settings " + settings.toJson());
    }

    private void refreshAppsIfStale() {
        if (!attached) return;
        long now = SystemClock.uptimeMillis();
        if (now - lastAppsRefreshMs < APPS_REFRESH_MIN_MS) return;
        lastAppsRefreshMs = now;
        nativeRefresh(0);
    }

    void selectTab(int tab) {
        ui.selectTab(tab);
        if (tab == SurfaceUi.TAB_STATUS && attached) {
            nativeRefresh(0);
            fetchLog();
        } else if (tab == SurfaceUi.TAB_APPS && attached) {
            refreshAppsIfStale();
        }
        ui.bind(status, settings);
    }

    void showLauncher(int tab) {
        if (ui == null) return;
        ui.closeSheet(false);
        ui.showViewer(false);
        if (attached) nativeViewerVisible(false);
        syncClipboardFocus();
        selectTab(tab);
        updateChrome();
    }

    /** Any connected guest, whether or not the core knows its app, PID or first frame. */
    void showViewerNow() {
        if (ui == null || !status.guestConnected()) return;
        ui.closeSheet(false);
        ui.showViewer(true);
        if (attached) nativeViewerVisible(true);
        syncClipboardFocus();
        frameWaitSince = 0; // each reveal re-offers scanout; the wait bound starts again
        trackFrames();
        updateChrome();
        ui.bind(status, settings);
    }

    /** The launcher's Return to Viewer bar: check the core first, the guest may have just exited. */
    void returnToViewer() {
        refreshState();
        if (ui == null || ui.viewerShown()) return; // a fresh HELLO already brought the viewer forward
        if (status.guestConnected()) showViewerNow();
        else toast("The guest has exited.");
    }

    /** Times how long the viewer has been in front without a real guest frame. */
    private void trackFrames() {
        boolean waiting = ui.viewerShown() && status.guestConnected() && !status.frameShown();
        long pid = status.num("session.pid", 0);
        if (status.guestConnected() && status.frameShown()) framedPid = pid;
        else if (!status.guestConnected()) framedPid = -1;
        if (!waiting) {
            frameWaitSince = 0;
        } else if (frameWaitSince == 0 || pid != frameWaitPid) {
            frameWaitSince = SystemClock.uptimeMillis();
            frameWaitPid = pid;
        }
        int phase = ui.viewerShown() ? SurfaceModel.viewerPhase(status, frameWaitMs()) : -1;
        if (phase != framePhase) {
            if (phase >= 0) Log.i(TAG, "viewer " + SurfaceModel.VIEW_PHASES[phase] + ": " + SurfaceModel.guestLabel(status) +
                    " · " + SurfaceModel.frameState(status) + (phase == SurfaceModel.VIEW_LIVE ? "" : " · " +
                    SurfaceModel.frameWaitReason(status)));
            framePhase = phase;
        }
    }

    /** Which waiting card fits: a browser bridge, a guest resuming after another screen, or a cold launch. */
    int frameWaitContext() {
        if (authRequest != null) return SurfaceModel.WAIT_SIGN_IN;
        if (safariRequest != null) return SurfaceModel.WAIT_BROWSER;
        long pid = status.num("session.pid", 0);
        return framedPid >= 0 && pid == framedPid ? SurfaceModel.WAIT_RESUME : SurfaceModel.WAIT_COLD;
    }

    long frameWaitMs() { return frameWaitSince == 0 ? 0 : SystemClock.uptimeMillis() - frameWaitSince; }

    void launchApp(int app) { launchApp(app, settings); }

    private boolean launchApp(int app, Settings s) {
        if (!attached || app < 0 || app >= APPS.length || !SurfaceUi.activeBundleName().isEmpty()) return false;
        int[] v = s.launchArgs(twoCreditBuild, gpuCandidate());
        boolean ok = nativeLaunch(app, v[0], v[1], v[2], v[3] != 0, v[4] != 0, v[5] != 0, v[6] != 0);
        if (ok) {
            ui.clearBundleFailure();
            Log.i(TAG, "launch " + SurfaceModel.APP_KEYS[app] + " " + s.launchEnv(twoCreditBuild, gpuCandidate()));
        } else {
            toast(status.guest() || status.bool("device.loaderRunning") ? "Stop the running guest first."
                    : "Launch unavailable right now.");
        }
        refreshState();
        return ok;
    }

    // ------------------------------------------------------------------
    // Automation API (AutomationReceiver)
    // ------------------------------------------------------------------

    /** The presenter that can take automation requests, or null. */
    static PresenterActivity attachedInstance() {
        PresenterActivity a = live.get();
        return a != null && a.attached && a.ui != null && !a.isDestroyed() && !a.isFinishing() ? a : null;
    }

    boolean foreground() { return resumed && hasWindowFocus(); }

    String automationRefusal(String bundle) {
        return SurfaceModel.Automation.refusal(status, bundle, SurfaceUi.launchingBundle(), SurfaceUi.purging());
    }

    /** The Launch tile's path with optional renderer/screen overrides; "" when the launch started. */
    String automationLaunch(String bundle, String renderer, String screen) {
        Settings s = SurfaceModel.Automation.settingsFor(settings, renderer, screen, scanoutBuild);
        if (s == null) return "renderer/screen unavailable in this build";
        int app = SurfaceModel.builtInIndexForBundle(bundle);
        boolean ok = app >= 0 ? launchApp(app, s) : ui.automationLaunchBundle(bundle, s);
        if (!ok) return "launch unavailable right now";
        autoLaunchAt = SystemClock.elapsedRealtime();
        autoFirstFrameMs = -1;
        if (ui.viewerShown() || ui.sheetOpen() || ui.tab() != SurfaceUi.TAB_APPS) showLauncher(SurfaceUi.TAB_APPS);
        return "";
    }

    String automationEnv(String renderer, String screen) {
        Settings s = SurfaceModel.Automation.settingsFor(settings, renderer, screen, scanoutBuild);
        return (s != null ? s : settings).launchEnv(twoCreditBuild, gpuCandidate());
    }

    String automationState() { return SurfaceModel.Automation.state(status, SurfaceUi.launchingBundle()); }

    String automationStatus() {
        return SurfaceModel.Automation.statusLine(status, SurfaceUi.launchingBundle(), settings, ui.viewerShown(),
                autoLaunchAt > 0 ? SystemClock.elapsedRealtime() - autoLaunchAt : -1, autoFirstFrameMs);
    }

    /** Injects one finger gesture through forwardTouch, the SurfaceView's own touch path (never Android
     *  input). Returns a refusal, or "" with done called after the UP with the outcome. */
    String automationInput(String op, String unit, float x, float y, float x2, float y2, long ms,
                           java.util.function.Consumer<String> done) {
        refreshState();
        if (!status.guest()) return "no guest running";
        if (!ui.viewerShown() || ui.sheetOpen()) showViewerNow();
        if (!ui.viewerShown()) return "viewer not shown";
        int scale = SurfaceModel.Automation.pointScale(status, settings);
        float[] a = SurfaceModel.Automation.toSurface(status, scale, unit, x, y);
        float[] b = "tap".equals(op) ? a : SurfaceModel.Automation.toSurface(status, scale, unit, x2, y2);
        if (a == null || b == null) return "point outside the guest screen " + SurfaceModel.Automation.points(status, settings) +
                " or no mapping";
        SurfaceModel.Automation.Gesture g = SurfaceModel.Automation.gesture(op, a, b, ms);
        if (g == null) return "bad op or duration";
        long down = SystemClock.uptimeMillis();
        final int[] delivered = {0};
        for (int i = 0; i < g.size(); i++) {
            final int k = i;
            MAIN.postAtTime(() -> {
                if (attached && !isDestroyed()) {
                    MotionEvent e = MotionEvent.obtain(down, down + g.t[k], g.action[k], g.x[k], g.y[k], 0);
                    e.setSource(android.view.InputDevice.SOURCE_TOUCHSCREEN);
                    if (forwardTouch(e)) delivered[0]++;
                    e.recycle();
                }
                if (k == g.size() - 1) {
                    done.accept(delivered[0] == g.size()
                            ? "input " + op + " ok events=" + g.size() + " ms=" + g.durationMs() +
                              String.format(Locale.ROOT, " surface=%.0f,%.0f->%.0f,%.0f", g.x[0], g.y[0], g.x[k], g.y[k])
                            : "input " + op + " interrupted: " + delivered[0] + "/" + g.size() + " events delivered");
                }
            }, down + g.t[i]);
        }
        return "";
    }

    /** An operator-selected GPU candidate exists (from the last device probe). */
    boolean gpuCandidate() { return !status.str("device.gpuSelected").isEmpty(); }

    static Process startBundleProcess(String command) throws IOException {
        return new ProcessBuilder("su", "-c", command).redirectErrorStream(true).start();
    }

    void confirmStop() {
        if (ui.starting(status)) { stopGuest(); return; }
        String app = status.str("session.appName");
        if (app.isEmpty()) app = SurfaceUi.activeBundleName();
        String name = app.isEmpty() ? "the guest" : app;
        ui.kit().alert(this, "Stop " + name + "?", "The app exits and SELinux returns to Enforcing.",
                new String[]{"Cancel", "Stop"}, 1, i -> {
                    if (i == 1) stopGuest();
                });
    }

    void stopGuest() {
        SurfaceUi.markBundleStopRequested();
        if (attached && !nativeStop(true) && !status.bool("launcher.stopping"))
            toast("Could not start session cleanup.");
        refreshState();
    }

    /** Launcher Import: into a stopped app's Documents. */
    void importToApp(int app) {
        if (!attached) return;
        if (status.guest() && SurfaceModel.APP_KEYS[app].equals(status.guestApp())) {
            confirmStopAndImport(app);
            return;
        }
        if (!status.bool("launcher.idle")) {
            toast("Stop the running guest first.");
            return;
        }
        nativeSelectApp(app);
        if (!startImport(app)) {
            toast(!status.bool("device.probed") ? "Checking the device; try again in a moment."
                    : !status.bool("device.root") ? "Import needs root access." : "Import unavailable right now.");
        }
    }

    /** Viewer Import: stop the app, copy into its Documents, reopen it. */
    void importFromViewer() {
        int app = SurfaceModel.appIndex(status.guestApp());
        if (app < 0) {
            toast(status.guest() ? "Use the app's own document picker for this guest." : "No app is running.");
            return;
        }
        confirmStopAndImport(app);
    }

    private void confirmStopAndImport(int app) {
        ui.kit().alert(this, "Import into " + APPS[app],
                APPS[app] + " stops so the file can be copied into its Documents folder, then it opens again.",
                new String[]{"Cancel", "Stop & Import"}, -1, i -> {
                    if (i != 1) return;
                    pendingImport = app;
                    pendingSince = SystemClock.uptimeMillis();
                    showLauncher(SurfaceUi.TAB_APPS);
                    if (!nativeStop(false)) {
                        pendingImport = -1;
                        toast("Could not stop the guest.");
                    }
                });
    }

    void confirmPurge(int app) {
        ui.kit().alert(this, "Clear " + APPS[app] + " Caches?",
                "Removes Library/Caches and tmp. Documents and preferences stay.",
                new String[]{"Cancel", "Clear"}, 1, i -> {
                    if (i == 1 && !nativePurgeCache(app)) toast("Stop the guest and wait for the device check.");
                    refreshState();
                });
    }

    void confirmSafeMode() {
        boolean running = status.guest();
        String msg = "Next launches use CPU Classic at 1440×3200 with Liquid Glass, trustd, Yattee playback and "
                + "clipboard bridges off. The operator's GPU candidate stays installed.";
        if (running) {
            int app = SurfaceModel.appIndex(status.guestApp());
            ui.kit().alert(this, "Safe CPU Mode", msg,
                    new String[]{"Restart in Safe Mode", "Apply at Next Launch", "Cancel"}, -1, i -> {
                        if (i == 2) return;
                        applySafeMode();
                        if (i == 0 && app >= 0) {
                            relaunchAfterStop = app;
                            pendingSince = SystemClock.uptimeMillis();
                            showLauncher(SurfaceUi.TAB_APPS);
                            nativeStop(false);
                        }
                    });
        } else {
            ui.kit().alert(this, "Safe CPU Mode", msg, new String[]{"Cancel", "Use Safe Mode"}, -1, i -> {
                if (i == 1) applySafeMode();
            });
        }
    }

    private void applySafeMode() {
        Settings safe = settings.safeMode();
        editSettings(s -> {
            s.renderer = safe.renderer; s.screen = safe.screen; s.twoCredits = safe.twoCredits;
            s.vote60 = safe.vote60; s.timing = safe.timing; s.liquidGlass = safe.liquidGlass;
            s.trustd = safe.trustd; s.playback = safe.playback; s.clipboard = safe.clipboard;
        });
        toast("Safe CPU Mode: the next launch uses CPU Classic.");
    }

    void confirmReset() {
        ui.kit().alert(this, "Reset All Settings?", "Restores the defaults of this presenter build.",
                new String[]{"Cancel", "Reset"}, 1, i -> {
                    if (i != 1) return;
                    Settings d = Settings.defaults(scanoutBuild);
                    editSettings(s -> {
                        Map<String, Object> m = d.toMap();
                        Settings fresh = Settings.fromMap(m, scanoutBuild);
                        s.renderer = fresh.renderer; s.screen = fresh.screen; s.twoCredits = fresh.twoCredits;
                        s.vote60 = fresh.vote60; s.timing = fresh.timing; s.liquidGlass = fresh.liquidGlass;
                        s.compactPill = fresh.compactPill; s.keepScreenOn = fresh.keepScreenOn;
                        s.statusBar = fresh.statusBar; s.trustd = fresh.trustd; s.playback = fresh.playback;
                        s.clipboard = fresh.clipboard;
                    });
                });
    }

    void refreshDevice(int storageMask) {
        if (!attached) return;
        nativeRefresh(storageMask);
        lastLogFetch = 0;
        MAIN.postDelayed(this::fetchLog, 1500);
    }

    void copyText(String label, String text) {
        ClipboardManager cm = getSystemService(ClipboardManager.class);
        if (cm == null) return;
        cm.setPrimaryClip(ClipData.newPlainText(label, text));
        if (Build.VERSION.SDK_INT < 33) toast("Copied");
    }

    boolean clipboardRunning() { return clipboardBridge != null && clipboardBridge.isListening(); }

    private void updateClipboard() {
        // A persisted switch alone must not expose the Android board on CPU, or
        // while a requested candidate is still being verified. The guest starts
        // its NSXPC listener without opening an Android clipboard connection.
        boolean normal = settings.clipboard && status.bool("bridges.clipboardEligible");
        // Retain the explicitly invoked standalone bridge probe before any managed launch.
        boolean probe = !settings.clipboard && !status.bool("launch.known") && getIntent().getBooleanExtra(ClipboardBridge.EXTRA_ENABLE, false);
        boolean want = attached && !isFinishing() && !isDestroyed() && (normal || probe);
        long now = SystemClock.uptimeMillis();
        if (want && clipboardBridge != null && !clipboardBridge.isListening() && now - clipboardStartedAt > 3000) {
            // The previous Activity's socket can still hold the name for a moment after a recreation.
            clipboardBridge.close();
            clipboardBridge = null;
        }
        if (want && clipboardBridge == null) {
            clipboardBridge = settings.clipboard ? new ClipboardBridge(this, ClipboardBridge.DEFAULT_SOCKET_NAME)
                    : ClipboardBridge.createIfEnabled(this);
            if (clipboardBridge != null) {
                clipboardStartedAt = now;
                clipboardBridge.start();
                clipboardBridge.onForegroundChanged(started);
                syncClipboardFocus();
            }
        } else if (!want && clipboardBridge != null) {
            clipboardBridge.close();
            clipboardBridge = null;
        }
    }

    /** Live Android clipboard reads only while the guest is what the user is looking at. */
    private void syncClipboardFocus() {
        if (clipboardBridge != null) clipboardBridge.onWindowFocusChanged(windowFocused && ui != null && ui.viewerShown());
    }

    @SuppressWarnings("deprecation")
    private Display display() {
        View decor = getWindow().peekDecorView();
        Display d = decor != null && decor.isAttachedToWindow() ? decor.getDisplay() : null;
        return d != null ? d : getWindowManager().getDefaultDisplay();
    }

    String refreshRateLabel() {
        Display d = display();
        return d == null ? "—" : String.format(Locale.ROOT, "%.0f Hz", d.getMode().getRefreshRate());
    }

    String displaySummary() {
        Display d = display();
        if (d == null) return "—";
        Display.Mode m = d.getMode();
        float hz = m.getRefreshRate();
        return String.format(Locale.ROOT, "%.0f Hz · mode %d · %.2f ms · %d×%d", hz, m.getModeId(),
                hz > 0 ? 1000f / hz : 0f, m.getPhysicalWidth(), m.getPhysicalHeight());
    }

    String versionName() {
        try {
            String v = getPackageManager().getPackageInfo(getPackageName(), 0).versionName;
            return (v == null ? "dev" : v) + " · " + (scanoutBuild ? "GPU beta" : "Classic");
        } catch (Exception e) {
            return "—";
        }
    }

    private int dialogTheme() {
        return night() ? android.R.style.Theme_DeviceDefault_Dialog_Alert
                : android.R.style.Theme_DeviceDefault_Light_Dialog_Alert;
    }

    private void toast(String message) {
        if (!isFinishing() && !isDestroyed() && !destroying) Toast.makeText(this, message, Toast.LENGTH_LONG).show();
    }

    private boolean requestStillValid(Request req) {
        return req.guestMode ? guestImportValid(req.ticket) : importValid(req.ticket);
    }

    // A picker result precedes onResume; a provider query can finish while
    // the launcher is in the background. Only the current Activity may add a window.
    private void withPickerWindow(Request req, Runnable show) {
        if (current != req) return;
        if (isFinishing() || isDestroyed()) {
            complete(req, "Import interrupted. Choose the file again.");
        } else if (!resumed) {
            pendingDialog = () -> withPickerWindow(req, show);
        } else if (!requestStillValid(req)) {
            complete(req, req.guestMode ? "Guest session closed." : "Guest state changed. Stop the app and try again.");
        } else {
            try { show.run(); }
            catch (WindowManager.BadTokenException e) {
                complete(req, "Import interrupted. Choose the file again.");
            }
        }
    }

    private int nextActivityRequestCode() {
        lastCode = (lastCode % 65534) + 1;
        return lastCode;
    }

    // Called from the native launcher after reserving its selected identity.
    private void requestDocument(long ticket, int app) {
        runOnUiThread(() -> {
            if (isDestroyed()) return; // the native launcher for this request was torn down
            if (app < 0 || app >= APPS.length) {
                finishImport(ticket, "Import unavailable for this app.");
                return;
            }
            if (isFinishing() || current != null || safariRequest != null || authRequest != null || !importValid(ticket)) {
                finishImport(ticket, "Import interrupted. Choose the file again.");
                return;
            }
            Request req = current = new Request(ticket, app, nextActivityRequestCode());
            Intent pick = new Intent(Intent.ACTION_OPEN_DOCUMENT).setType("*/*")
                    .addCategory(Intent.CATEGORY_OPENABLE)
                    .addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION);
            try {
                startActivityForResult(pick, req.code);
            } catch (RuntimeException e) {
                complete(req, "Android file picker unavailable.");
            }
        });
    }

    // Called from the native presenter when a running guest opens UIDocumentPickerViewController (asCopy:YES).
    private void requestGuestDocument(long ticket, int app, long requestId, String mimeType) {
        runOnUiThread(() -> {
            if (isDestroyed()) return;
            if (isFinishing() || current != null || safariRequest != null || authRequest != null ||
                    mediaBusy() || requestId == 0 ||
                    app < 0 || app >= APPS.length || !guestImportValid(ticket)) {
                finishGuestImport(ticket, PICK_ERROR, null, null, "Picker busy or guest unavailable.");
                return;
            }
            Request req = current = new Request(ticket, app, nextActivityRequestCode(), true, requestId, mimeType);
            Intent pick = new Intent(Intent.ACTION_OPEN_DOCUMENT).setType(req.mimeType)
                    .addCategory(Intent.CATEGORY_OPENABLE)
                    .addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION);
            try {
                startActivityForResult(pick, req.code);
            } catch (RuntimeException e) {
                completeGuest(req, PICK_ERROR, null, null, "Android file picker unavailable.");
            }
        });
    }

    // Defense-in-depth strict ASCII RFC 3986 http:// and https:// URL validation
    // mirroring protocol.h isws_safari_url_valid_ascii.
    static String validateSafariUrl(String url) {
        return validateHttpUrl(url, SAFARI_MAX_URL);
    }

    static String validateHttpUrl(String url, int maxLen) {
        if (url == null) return null;
        int len = url.length();
        if (len < 8 || len > maxLen) return null;
        int hashes = 0;
        for (int i = 0; i < len; i++) {
            char c = url.charAt(i);
            if (c < 0x21 || c > 0x7e) return null;
            if (c == '<' || c == '>' || c == '"' || c == '\\' ||
                    c == '^' || c == '`' || c == '{' || c == '|' || c == '}') {
                return null;
            }
            if (c == '#' && ++hashes > 1) return null;
            if (c == '%') {
                if (i + 2 >= len) return null;
                if (Character.digit(url.charAt(i + 1), 16) < 0 ||
                        Character.digit(url.charAt(i + 2), 16) < 0) {
                    return null;
                }
            }
        }
        int pos;
        if (url.regionMatches(true, 0, "http://", 0, 7)) {
            pos = 7;
        } else if (len >= 9 && url.regionMatches(true, 0, "https://", 0, 8)) {
            pos = 8;
        } else {
            return null;
        }
        int authEnd = pos;
        while (authEnd < len) {
            char c = url.charAt(authEnd);
            if (c == '/' || c == '?' || c == '#') break;
            authEnd++;
        }
        if (authEnd <= pos) return null;
        for (int i = authEnd; i < len; i++) {
            char c = url.charAt(i);
            if (c == '[' || c == ']') return null;
        }
        int atCount = 0;
        int atPos = authEnd;
        for (int i = pos; i < authEnd; i++) {
            if (url.charAt(i) == '@') {
                atCount++;
                atPos = i;
            }
        }
        if (atCount > 1) return null;
        int hostStart = atCount == 1 ? atPos + 1 : pos;
        if (hostStart >= authEnd) return null;
        if (url.charAt(hostStart) == '[') {
            int close = hostStart + 1;
            while (close < authEnd && url.charAt(close) != ']') close++;
            if (close >= authEnd || close <= hostStart + 2) return null;
            boolean hasColon = false;
            for (int i = hostStart + 1; i < close; i++) {
                char c = url.charAt(i);
                boolean ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') ||
                        (c >= 'A' && c <= 'F') || c == ':' || c == '.';
                if (!ok) return null;
                if (c == ':') hasColon = true;
            }
            if (!hasColon) return null;
            if (close + 1 < authEnd) {
                if (url.charAt(close + 1) != ':') return null;
                if (!validSafariPort(url, close + 2, authEnd)) return null;
            }
        } else {
            int hostEnd = authEnd;
            for (int i = hostStart; i < authEnd; i++) {
                char c = url.charAt(i);
                if (c == '[' || c == ']') return null;
                if (c == ':') {
                    hostEnd = i;
                    break;
                }
            }
            if (hostEnd <= hostStart) return null;
            if ((hostEnd - hostStart == 1 && url.charAt(hostStart) == '.') ||
                    (hostEnd - hostStart == 2 && url.charAt(hostStart) == '.' && url.charAt(hostStart + 1) == '.')) {
                return null;
            }
            for (int i = hostStart; i < hostEnd; i++) {
                char c = url.charAt(i);
                boolean ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') ||
                        (c >= 'A' && c <= 'Z') || c == '.' || c == '-' || c == '_';
                if (!ok) return null;
            }
            if (hostEnd < authEnd && !validSafariPort(url, hostEnd + 1, authEnd)) return null;
        }
        Uri uri = Uri.parse(url);
        if (uri == null) return null;
        String scheme = uri.getScheme();
        String host = uri.getHost();
        if (scheme == null || (!"http".equalsIgnoreCase(scheme) && !"https".equalsIgnoreCase(scheme))) {
            return null;
        }
        if (host == null || host.isEmpty()) return null;
        return url;
    }

    private static boolean validSafariPort(String url, int start, int end) {
        int count = end - start;
        if (count < 1 || count > 5) return false;
        int port = 0;
        for (int i = start; i < end; i++) {
            char c = url.charAt(i);
            if (c < '0' || c > '9') return false;
            port = port * 10 + (c - '0');
        }
        return port >= 1 && port <= 65535;
    }

    private static String tabProvider(PackageManager pm, ResolveInfo handler) {
        if (handler == null || handler.activityInfo == null || !handler.activityInfo.exported) return null;
        String pkg = handler.activityInfo.packageName;
        ResolveInfo service = pm.resolveService(new Intent(CUSTOM_TABS_SERVICE).setPackage(pkg), 0);
        return service != null && service.serviceInfo != null && service.serviceInfo.exported ? pkg : null;
    }

    static Intent buildCustomTabIntent(PackageManager pm, String url) {
        String valid = validateSafariUrl(url);
        if (valid == null) return null;
        Uri uri = Uri.parse(valid).normalizeScheme();
        // Look up a general web browser before attaching the actual URL. A site-specific
        // app link or a plain ACTION_VIEW handler cannot stand in for a Custom Tab.
        Intent web = new Intent(Intent.ACTION_VIEW, Uri.parse(uri.getScheme() + "://"))
                .addCategory(Intent.CATEGORY_BROWSABLE);
        String pkg = tabProvider(pm, pm.resolveActivity(web, PackageManager.MATCH_DEFAULT_ONLY));
        if (pkg == null) {
            for (ResolveInfo handler : pm.queryIntentActivities(web, PackageManager.MATCH_DEFAULT_ONLY)) {
                pkg = tabProvider(pm, handler);
                if (pkg != null) break;
            }
        }
        if (pkg == null) return null;
        Intent intent = new Intent(Intent.ACTION_VIEW, uri).addCategory(Intent.CATEGORY_BROWSABLE).setPackage(pkg);
        Bundle extras = new Bundle();
        extras.putBinder(EXTRA_CUSTOM_TABS_SESSION, null);
        intent.putExtras(extras);
        intent.putExtra(EXTRA_CUSTOM_TABS_TITLE_VISIBILITY, CUSTOM_TABS_SHOW_PAGE_TITLE);
        return intent;
    }

    // Called from the native presenter when a running guest opens SFSafariViewController.
    private void openSafariUrl(long ticket, long requestId, String url) {
        runOnUiThread(() -> {
            if (isDestroyed()) return;
            if (isFinishing() || !resumed || !windowFocused || ui == null || !ui.viewerShown() || ui.sheetOpen()) {
                finishSafari(ticket, SAFARI_UNAVAILABLE);
                return;
            }
            if (current != null || safariRequest != null || authRequest != null ||
                    mediaBusy() || requestId == 0 || !safariValid(ticket)) {
                finishSafari(ticket, SAFARI_ERROR);
                return;
            }
            SafariRequest req = safariRequest = new SafariRequest(ticket, nextActivityRequestCode());
            try {
                Intent intent = buildCustomTabIntent(getPackageManager(), url);
                if (intent == null) {
                    completeSafari(req, SAFARI_UNAVAILABLE, "No Android Custom Tab available.");
                    return;
                }
                startActivityForResult(intent, req.code);
            } catch (ActivityNotFoundException e) {
                completeSafari(req, SAFARI_UNAVAILABLE, "No Android browser available.");
            } catch (RuntimeException e) {
                completeSafari(req, SAFARI_UNAVAILABLE, "Unable to open Android browser.");
            }
        });
    }

    // Defense-in-depth Auth Tab validation mirroring protocol.h isws_auth_*_valid_ascii.
    static boolean isValidAuthScheme(String s) {
        if (s == null) return false;
        int len = s.length();
        if (len == 0 || len > AUTH_MAX_SCHEME) return false;
        char c0 = s.charAt(0);
        if (!((c0 >= 'a' && c0 <= 'z') || (c0 >= 'A' && c0 <= 'Z'))) return false;
        for (int i = 1; i < len; i++) {
            char c = s.charAt(i);
            boolean ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                    (c >= '0' && c <= '9') || c == '+' || c == '-' || c == '.';
            if (!ok) return false;
        }
        String lower = s.toLowerCase(Locale.ROOT);
        switch (lower) {
            case "http":
            case "https":
            case "file":
            case "content":
            case "intent":
            case "javascript":
            case "data":
            case "about":
            case "tel":
            case "mailto":
            case "sms":
            case "chrome":
            case "blob":
            case "ftp":
            case "market":
            case "android-app":
                return false;
            default:
                return true;
        }
    }

    static boolean isValidAuthHost(String s) {
        if (s == null) return false;
        int len = s.length();
        if (len == 0 || len > AUTH_MAX_HOST) return false;
        if (s.charAt(0) == '.' || s.charAt(len - 1) == '.') return false;
        int labelLen = 0;
        boolean hasAlnum = false;
        for (int i = 0; i < len; i++) {
            char c = s.charAt(i);
            if (c == '.') {
                if (labelLen == 0 || s.charAt(i - 1) == '-') return false;
                labelLen = 0;
                continue;
            }
            boolean isAlnum = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
            if (!isAlnum && c != '-') return false;
            if (labelLen == 0 && c == '-') return false;
            if (isAlnum) hasAlnum = true;
            if (++labelLen > 63) return false;
        }
        return labelLen > 0 && s.charAt(len - 1) != '-' && hasAlnum;
    }

    static boolean isValidAuthPath(String s) {
        if (s == null) return false;
        int len = s.length();
        if (len == 0 || len > AUTH_MAX_PATH || s.charAt(0) != '/') return false;
        for (int i = 0; i < len; i++) {
            char c = s.charAt(i);
            if (c < 0x21 || c > 0x7e) return false;
            if (c == '?' || c == '#' || c == '\\' || c == '<' || c == '>' ||
                    c == '"' || c == '^' || c == '`' || c == '{' || c == '|' ||
                    c == '}' || c == '[' || c == ']') {
                return false;
            }
            if (c == '%') {
                if (i + 2 >= len) return false;
                if (Character.digit(s.charAt(i + 1), 16) < 0 ||
                        Character.digit(s.charAt(i + 2), 16) < 0) {
                    return false;
                }
            }
        }
        int segStart = 1;
        for (int i = 1; i <= len; i++) {
            if (i == len || s.charAt(i) == '/') {
                int segLen = i - segStart;
                if ((segLen == 1 && s.charAt(segStart) == '.') ||
                        (segLen == 2 && s.charAt(segStart) == '.' && s.charAt(segStart + 1) == '.')) {
                    return false;
                }
                segStart = i + 1;
            }
        }
        return true;
    }

    static boolean isValidAuthCallbackUrl(String url) {
        if (url == null) return false;
        int len = url.length();
        if (len < 3 || len > AUTH_MAX_URL) return false;
        int colon = -1;
        int hashes = 0;
        for (int i = 0; i < len; i++) {
            char c = url.charAt(i);
            if (c < 0x21 || c > 0x7e) return false;
            if (c == '<' || c == '>' || c == '"' || c == '\\' ||
                    c == '^' || c == '`' || c == '{' || c == '|' || c == '}') {
                return false;
            }
            if (c == '#' && ++hashes > 1) return false;
            if (c == '%') {
                if (i + 2 >= len) return false;
                if (Character.digit(url.charAt(i + 1), 16) < 0 ||
                        Character.digit(url.charAt(i + 2), 16) < 0) {
                    return false;
                }
            }
            if (colon < 0 && c == ':') colon = i;
        }
        if (colon <= 0 || colon + 1 >= len || colon > AUTH_MAX_SCHEME) return false;
        String scheme = url.substring(0, colon);
        if ("https".equalsIgnoreCase(scheme)) {
            return validateHttpUrl(url, AUTH_MAX_URL) != null;
        }
        if (!isValidAuthScheme(scheme)) return false;
        for (int i = colon + 1; i < len; i++) {
            char c = url.charAt(i);
            if (c == '[' || c == ']') return false;
        }
        return true;
    }

    static boolean authUrlMatchesCallback(int callbackType, String callbackA, String callbackB, String url) {
        if (!isValidAuthCallbackUrl(url)) return false;
        if (callbackType == AUTH_CALLBACK_CUSTOM_SCHEME) {
            if (!isValidAuthScheme(callbackA) || (callbackB != null && !callbackB.isEmpty())) return false;
            int colon = url.indexOf(':');
            return colon > 0 && url.substring(0, colon).equalsIgnoreCase(callbackA);
        }
        if (callbackType == AUTH_CALLBACK_HTTPS) {
            if (!isValidAuthHost(callbackA) || !isValidAuthPath(callbackB)) return false;
            int len = url.length();
            if (len < 9 || !url.regionMatches(true, 0, "https://", 0, 8)) return false;
            int authEnd = 8;
            while (authEnd < len) {
                char c = url.charAt(authEnd);
                if (c == '/' || c == '?' || c == '#') break;
                if (c == '@' || c == ':' || c == '[' || c == ']') return false;
                authEnd++;
            }
            if (authEnd <= 8) return false;
            if (!url.substring(8, authEnd).equalsIgnoreCase(callbackA)) return false;
            int pathEnd = authEnd;
            while (pathEnd < len) {
                char c = url.charAt(pathEnd);
                if (c == '?' || c == '#') break;
                pathEnd++;
            }
            String rpath = pathEnd == authEnd ? "/" : url.substring(authEnd, pathEnd);
            String epath = callbackB;
            if (rpath.length() > 1 && rpath.charAt(rpath.length() - 1) == '/') {
                rpath = rpath.substring(0, rpath.length() - 1);
            }
            if (epath.length() > 1 && epath.charAt(epath.length() - 1) == '/') {
                epath = epath.substring(0, epath.length() - 1);
            }
            return rpath.equals(epath);
        }
        return false;
    }

    private static boolean serviceHasCategory(PackageManager pm, String pkg, String category) {
        if (pkg == null || pkg.isEmpty()) return false;
        List<ResolveInfo> services = pm.queryIntentServices(
                new Intent(CUSTOM_TABS_SERVICE).setPackage(pkg),
                PackageManager.GET_RESOLVED_FILTER);
        if (services != null) {
            for (ResolveInfo info : services) {
                if (info != null && info.serviceInfo != null && info.serviceInfo.exported &&
                        pkg.equals(info.serviceInfo.packageName) &&
                        info.filter != null && info.filter.hasCategory(category)) {
                    return true;
                }
            }
        }
        ResolveInfo direct = pm.resolveService(
                new Intent(CUSTOM_TABS_SERVICE).setPackage(pkg).addCategory(category), 0);
        return direct != null && direct.serviceInfo != null && direct.serviceInfo.exported &&
                pkg.equals(direct.serviceInfo.packageName);
    }

    private static String authTabProvider(PackageManager pm, ResolveInfo handler, boolean ephemeral) {
        if (handler == null || handler.activityInfo == null || !handler.activityInfo.exported) return null;
        String pkg = handler.activityInfo.packageName;
        if (!serviceHasCategory(pm, pkg, CATEGORY_AUTH_TAB)) return null;
        if (ephemeral && !serviceHasCategory(pm, pkg, CATEGORY_EPHEMERAL_BROWSING)) return null;
        return pkg;
    }

    static Intent buildAuthTabIntent(PackageManager pm, int flags, int callbackType,
                                     String url, String callbackA, String callbackB) {
        if ((flags & ~AUTH_FLAG_EPHEMERAL) != 0) return null;
        String valid = validateHttpUrl(url, AUTH_MAX_URL);
        if (valid == null) return null;
        if (callbackType == AUTH_CALLBACK_CUSTOM_SCHEME) {
            if (!isValidAuthScheme(callbackA) || (callbackB != null && !callbackB.isEmpty())) {
                return null;
            }
        } else if (callbackType == AUTH_CALLBACK_HTTPS) {
            if (!isValidAuthHost(callbackA) || !isValidAuthPath(callbackB)) {
                return null;
            }
        } else {
            return null;
        }
        Uri uri = Uri.parse(valid).normalizeScheme();
        boolean ephemeral = (flags & AUTH_FLAG_EPHEMERAL) != 0;
        Intent web = new Intent(Intent.ACTION_VIEW, Uri.parse(uri.getScheme() + "://"))
                .addCategory(Intent.CATEGORY_BROWSABLE);
        // Keep sign-ins in Chrome's profile when it is installed, even when
        // another Auth Tab browser handles ordinary web links by default.
        Intent chrome = new Intent(web).setPackage(CHROME_PACKAGE);
        String pkg = authTabProvider(pm, pm.resolveActivity(chrome, PackageManager.MATCH_DEFAULT_ONLY), ephemeral);
        if (pkg == null) {
            pkg = authTabProvider(pm, pm.resolveActivity(web, PackageManager.MATCH_DEFAULT_ONLY), ephemeral);
        }
        if (pkg == null) {
            List<ResolveInfo> handlers = pm.queryIntentActivities(web, PackageManager.MATCH_DEFAULT_ONLY);
            if (handlers != null) {
                for (ResolveInfo handler : handlers) {
                    String candidate = authTabProvider(pm, handler, ephemeral);
                    if (candidate != null) {
                        pkg = candidate;
                        break;
                    }
                }
            }
        }
        if (pkg == null) return null;
        Intent intent = new Intent(Intent.ACTION_VIEW, uri).setPackage(pkg);
        intent.putExtra(EXTRA_LAUNCH_AUTH_TAB, true);
        Bundle extras = new Bundle();
        extras.putBinder(EXTRA_CUSTOM_TABS_SESSION, null);
        intent.putExtras(extras);
        if (callbackType == AUTH_CALLBACK_CUSTOM_SCHEME) {
            intent.putExtra(EXTRA_REDIRECT_SCHEME, callbackA.toLowerCase(Locale.ROOT));
        } else {
            intent.putExtra(EXTRA_HTTPS_REDIRECT_HOST, callbackA.toLowerCase(Locale.ROOT));
            intent.putExtra(EXTRA_HTTPS_REDIRECT_PATH, callbackB);
        }
        if (ephemeral) {
            intent.putExtra(EXTRA_ENABLE_EPHEMERAL_BROWSING, true);
        }
        return intent;
    }

    // Called from the native presenter when a running guest opens ASWebAuthenticationSession.
    private void openAuthTab(long ticket, long requestId, int flags, int callbackType,
                             String url, String callbackA, String callbackB) {
        runOnUiThread(() -> {
            if (isDestroyed()) return;
            if (isFinishing() || !resumed || !windowFocused || ui == null || !ui.viewerShown() || ui.sheetOpen()) {
                finishAuth(ticket, AUTH_UNAVAILABLE, null);
                return;
            }
            if (current != null || safariRequest != null || authRequest != null ||
                    mediaBusy() || requestId == 0 || !authValid(ticket)) {
                finishAuth(ticket, AUTH_ERROR, null);
                return;
            }
            AuthRequest req = authRequest = new AuthRequest(
                    ticket, nextActivityRequestCode(), callbackType, callbackA, callbackB);
            try {
                Intent intent = buildAuthTabIntent(getPackageManager(), flags, callbackType,
                        url, callbackA, callbackB);
                if (intent == null) {
                    completeAuth(req, AUTH_UNAVAILABLE, null);
                    return;
                }
                startActivityForResult(intent, req.code);
            } catch (RuntimeException e) {
                completeAuth(req, AUTH_UNAVAILABLE, null);
            }
        });
    }

    private void completeAuth(AuthRequest req, int status, String callbackUrl) {
        if (authRequest != req) return;
        authRequest = null;
        finishAuth(req.ticket, status, status == AUTH_OK ? callbackUrl : null);
    }

    private boolean mediaBusy() { return media != null && media.busy(); }

    // Called from media_export_bridge.c for each guest export/share/gallery request.
    private MediaExportBridge mediaBridge() { return media; }

    private void completeSafari(SafariRequest req, int status, String toastMessage) {
        if (safariRequest != req) return;
        safariRequest = null;
        if (finishSafari(req.ticket, status) && toastMessage != null && !toastMessage.isEmpty() &&
                !isFinishing() && !isDestroyed()) {
            Toast.makeText(this, toastMessage, Toast.LENGTH_LONG).show();
        }
    }

    @Override protected void onActivityResult(int code, int result, Intent data) {
        super.onActivityResult(code, result, data);
        if (safariRequest != null && code == safariRequest.code) {
            // Both toolbar Close and system Back end the tab. Ignore browser result data.
            completeSafari(safariRequest, SAFARI_CLOSED, null);
            return;
        }
        if (authRequest != null && code == authRequest.code) {
            AuthRequest req = authRequest;
            if (result == RESULT_OK) {
                String uriStr = data != null ? data.getDataString() : null;
                if (uriStr != null &&
                        authUrlMatchesCallback(req.callbackType, req.callbackA, req.callbackB, uriStr)) {
                    completeAuth(req, AUTH_OK, uriStr);
                } else {
                    completeAuth(req, AUTH_UNAVAILABLE, null);
                }
            } else if (result == RESULT_CANCELED) {
                completeAuth(req, AUTH_CANCELED, null);
            } else if (result == AUTH_RESULT_VERIFICATION_FAILED ||
                       result == AUTH_RESULT_VERIFICATION_TIMED_OUT) {
                completeAuth(req, AUTH_UNAVAILABLE, null);
            } else {
                completeAuth(req, AUTH_UNAVAILABLE, null);
            }
            return;
        }
        if (media != null && media.onActivityResult(code, result, data)) return;
        if (code != 0 && code == interruptedPickerCode) {
            interruptedPickerCode = 0;
            if (result == RESULT_OK && !isFinishing() && !isDestroyed()) {
                Toast.makeText(this, "Launcher restarted. Choose Import file again.", Toast.LENGTH_LONG).show();
            }
            return;
        }
        Request req = current;
        if (req == null || req.code != code || req.copying) return;
        if (result != RESULT_OK) {
            if (req.guestMode) completeGuest(req, PICK_CANCELLED, null, null, "Import cancelled.");
            else complete(req, "Import cancelled.");
            return;
        }
        Uri uri = selectedDocument(data);
        if (uri == null) {
            complete(req, "Choose one file from a document provider.");
            return;
        }
        req.copying = true;
        withPickerWindow(req, () -> readDocumentName(req, uri));
    }

    private static Uri selectedDocument(Intent data) {
        if (data == null) return null;
        Uri uri = data.getData();
        ClipData clip = data.getClipData();
        if (clip != null) {
            if (clip.getItemCount() != 1) return null;
            Uri item = clip.getItemAt(0).getUri();
            if (item != null) {
                if (uri != null && !uri.equals(item)) return null;
                uri = item;
            }
        }
        return uri != null && ContentResolver.SCHEME_CONTENT.equals(uri.getScheme()) ? uri : null;
    }

    private void readDocumentName(Request req, Uri uri) {
        String title = req.guestMode ? "Import into " + APPS[req.app] : "Import to " + APPS[req.app] + " Documents";
        progress = new AlertDialog.Builder(this, dialogTheme()).setTitle(title)
                .setMessage("Reading document name…")
                .setNegativeButton(android.R.string.cancel, (d, w) -> cancel(req))
                .setOnCancelListener(d -> cancel(req)).show();
        new Thread(() -> {
            try {
                String name = displayName(req, uri);
                runOnUiThread(() -> withPickerWindow(req, () -> {
                    if (req.guestMode) startGuestCopy(req, uri, name);
                    else if (DocumentTransfer.isLocalBook(req.app, name)) chooseSeries(req, uri, name);
                    else startCopy(req, uri, name, null);
                }));
            } catch (IOException | RuntimeException e) {
                failed(req, e);
            }
        }, "document-name").start();
    }

    private void failed(Request req, Exception e) {
        String message = failureMessage(e);
        runOnUiThread(() -> complete(req, message));
    }

    /** What the user reads when a provider query or copy fails; never the provider's own text. */
    static String failureMessage(Exception e) {
        if (e instanceof DocumentTransfer.Failure) return e.getMessage();
        if (e instanceof SecurityException) return "Access to this file was withdrawn. Choose it again.";
        if (e instanceof java.io.FileNotFoundException) return "The file is no longer available. Choose it again.";
        if (e instanceof android.os.OperationCanceledException) return "Import cancelled.";
        return "Cannot read or copy file. Check access and retry.";
    }

    private String displayName(Request req, Uri uri) throws IOException {
        try (Cursor c = getContentResolver().query(uri, new String[]{OpenableColumns.DISPLAY_NAME},
                null, null, null, req.cancellation)) {
            int column = c == null ? -1 : c.getColumnIndex(OpenableColumns.DISPLAY_NAME);
            if (column < 0 || !c.moveToFirst() || c.isNull(column)) {
                throw new DocumentTransfer.Failure("Document name unavailable.");
            }
            String name = c.getString(column);
            DocumentTransfer.leaf(name);
            if (!req.guestMode && DocumentTransfer.isLocalBook(req.app, name) && name.startsWith(".")) {
                throw new DocumentTransfer.Failure("Aidoku skips hidden files. Rename the file before importing.");
            }
            return name;
        }
    }

    private void chooseSeries(Request req, Uri uri, String name) {
        progress.dismiss();
        LinearLayout fields = new LinearLayout(this);
        fields.setOrientation(LinearLayout.VERTICAL);
        int pad = Math.round(20 * getResources().getDisplayMetrics().density);
        fields.setPadding(pad, 0, pad, 0);
        TextView label = new TextView(this);
        label.setText("Series name (use the same name to group chapters)");
        EditText series = new EditText(this);
        series.setSingleLine();
        series.setId(View.generateViewId());
        label.setLabelFor(series.getId());
        series.setText(name.substring(0, name.lastIndexOf('.')));
        series.setSelectAllOnFocus(true);
        TextView path = new TextView(this);
        fields.addView(label); fields.addView(series); fields.addView(path);
        AlertDialog dialog = new AlertDialog.Builder(this, dialogTheme()).setTitle("Import to Aidoku Local Files")
                .setView(fields).setPositiveButton("Import chapter", null)
                .setNegativeButton(android.R.string.cancel, (d, w) -> cancel(req))
                .setOnCancelListener(d -> cancel(req)).show();
        progress = dialog;
        Runnable update = () -> {
            String folder = null;
            try { folder = DocumentTransfer.seriesLeaf(series.getText().toString()); }
            catch (DocumentTransfer.Failure ignored) { }
            path.setText(folder == null ? "Enter a single, visible folder name (up to 255 UTF-8 bytes)."
                    : DocumentTransfer.destination(name, folder));
            dialog.getButton(AlertDialog.BUTTON_POSITIVE).setEnabled(folder != null);
        };
        series.addTextChangedListener(new TextWatcher() {
            public void beforeTextChanged(CharSequence s, int start, int count, int after) { }
            public void onTextChanged(CharSequence s, int start, int before, int count) { update.run(); }
            public void afterTextChanged(Editable s) { }
        });
        update.run();
        dialog.getButton(AlertDialog.BUTTON_POSITIVE).setOnClickListener(v -> {
            if (current != req || progress != dialog) return;
            try {
                String folder = DocumentTransfer.seriesLeaf(series.getText().toString());
                withPickerWindow(req, () -> startCopy(req, uri, name, folder));
            }
            catch (DocumentTransfer.Failure e) { series.setError(e.getMessage()); }
        });
    }

    private void startCopy(Request req, Uri uri, String name, String series) {
        String path = DocumentTransfer.destination(name, series);
        progress.dismiss();
        progress = new AlertDialog.Builder(this, dialogTheme()).setTitle(series == null ? "Import file" : "Import Aidoku chapter")
                .setMessage("Copying to " + path + " (1 GiB limit)…")
                .setNegativeButton(android.R.string.cancel, (d, w) -> cancel(req))
                .setOnCancelListener(d -> cancel(req)).show();
        new Thread(() -> {
            try {
                int result = copy(req, uri, name, series);
                String status = result == 'D' ? "Copied to " + APPS[req.app] + ": " + path : DocumentTransfer.resultMessage(result);
                runOnUiThread(() -> complete(req, status));
            } catch (IOException | RuntimeException e) { failed(req, e); }
        }, "document-import").start();
    }

    private int copy(Request req, Uri uri, String name, String series) throws IOException {
        try (AssetFileDescriptor fd = getContentResolver().openAssetFileDescriptor(uri, "r", req.cancellation)) {
            if (fd == null) throw new DocumentTransfer.Failure("Document provider returned no file.");
            long declared = fd.getDeclaredLength();
            DocumentTransfer.checkSize(declared);
            try (InputStream source = fd.createInputStream()) {
                synchronized (req) {
                    if (req.cancelled) throw new DocumentTransfer.Failure("Import cancelled.");
                    req.source = source;
                }
                byte[] leaf = DocumentTransfer.leaf(name);
                if (series == null) return transfer(req, leaf, null, fd, source, declared);
                File stage = File.createTempFile("aidoku-", ".zip", getCacheDir());
                try (RandomAccessFile tmp = new RandomAccessFile(stage, "rw");
                     ParcelFileDescriptor pin = ParcelFileDescriptor.dup(tmp.getFD())) {
                    Files.delete(stage.toPath());
                    String fdPath = "/proc/self/fd/" + pin.getFd();
                    long size = DocumentTransfer.stageBook(tmp, fdPath, source, declared);
                    try (InputStream book = new FileInputStream(fdPath)) {
                        return transfer(req, leaf, DocumentTransfer.leaf(series), fd, book, size);
                    }
                } finally { Files.deleteIfExists(stage.toPath()); }
            }
        }
    }

    private Process startSu(String uid, String command) throws IOException {
        // Only trusted OS locations and PackageManager's extracted native lib
        // directory are executable. Never include the provider name/URI in argv.
        ProcessBuilder b = new ProcessBuilder("su", uid, "-c", command);
        b.directory(new File("/"));
        b.environment().clear();
        b.environment().put("PATH", "/system/bin:/system/xbin:/sbin:/debug_ramdisk:/su/bin:/vendor/bin");
        b.redirectError(ProcessBuilder.Redirect.to(new File("/dev/null")));
        for (String dir : b.environment().get("PATH").split(":")) {
            File su = new File(dir, "su");
            if (su.canExecute()) {
                b.command().set(0, su.getPath());
                return b.start();
            }
        }
        throw new DocumentTransfer.Failure("Root manager (su) unavailable.");
    }

    private int transfer(Request req, byte[] name, byte[] series, AssetFileDescriptor fd, InputStream source, long size) throws IOException {
        int result = transferAs(req, name, series, fd, source, size, false);
        return result == 'P' ? transferAs(req, name, series, fd, source, size, true) : result;
    }

    private int transferAs(Request req, byte[] name, byte[] series, AssetFileDescriptor fd, InputStream source, long size, boolean root) throws IOException {
        req.cancellation.throwIfCanceled();
        String path = new File(getApplicationInfo().nativeLibraryDir, "libioswine-document-copy.so").getPath();
        String command = "exec '" + path.replace("'", "'\\''") + "' " + (root ? "root-owned" : "shell");
        Process helper = startSu(root ? "0" : "2000", command);
        try {
            synchronized (req) {
                if (req.cancelled) throw new DocumentTransfer.Failure("Import cancelled.");
                req.helper = helper;
            }
            return DocumentTransfer.send(helper, req.app, name, series, source, size, () -> {
                if (fd.getParcelFileDescriptor().canDetectErrors()) fd.getParcelFileDescriptor().checkError();
                if (!loaderStopped()) throw new DocumentTransfer.Failure("Cannot confirm stopped guest. Stop and retry.");
                synchronized (req) {
                    if (req.cancelled || !importValid(req.ticket)) return false;
                    req.committing = true;
                    return true;
                }
            });
        } finally {
            helper.destroy();
        }
    }

    // A renderer need not have connected yet (e.g. launch.sh from a shell).
    // Distinguish pidof's no-match from su refusal or a missing command.
    private boolean loaderStopped() throws IOException {
        Process probe = startSu("0", "/system/bin/pidof ioswine-loader >/dev/null; [ $? = 1 ] && echo stopped");
        try {
            probe.getOutputStream().close();
            if (!probe.waitFor(5, TimeUnit.SECONDS) || probe.exitValue() != 0) return false;
            try (InputStream reply = probe.getInputStream()) {
                for (char c : "stopped\n".toCharArray()) if (reply.read() != c) return false;
                return reply.read() == -1;
            }
        } catch (InterruptedException e) {
            Thread.currentThread().interrupt();
            return false;
        } finally {
            probe.destroy();
        }
    }

    private void startGuestCopy(Request req, Uri uri, String name) {
        progress.dismiss();
        progress = new AlertDialog.Builder(this, dialogTheme()).setTitle("Import into " + APPS[req.app])
                .setMessage("Copying " + name + " (1 GiB limit)…")
                .setNegativeButton(android.R.string.cancel, (d, w) -> cancel(req))
                .setOnCancelListener(d -> cancel(req)).show();
        new Thread(() -> {
            try {
                String subdir = DocumentTransfer.inboxSubdir(req.requestId);
                int result = copyInbox(req, uri, subdir, name);
                if (result == 'D') {
                    runOnUiThread(() -> completeGuest(req, PICK_OK, subdir, name, "Imported " + name));
                } else {
                    String status = DocumentTransfer.resultMessage(result);
                    runOnUiThread(() -> completeGuest(req, PICK_ERROR, null, null, status));
                }
            } catch (IOException | RuntimeException e) { failed(req, e); }
        }, "document-guest-import").start();
    }

    private int copyInbox(Request req, Uri uri, String subdir, String name) throws IOException {
        try (AssetFileDescriptor fd = getContentResolver().openAssetFileDescriptor(uri, "r", req.cancellation)) {
            if (fd == null) throw new DocumentTransfer.Failure("Document provider returned no file.");
            long declared = fd.getDeclaredLength();
            DocumentTransfer.checkSize(declared);
            try (InputStream source = fd.createInputStream()) {
                synchronized (req) {
                    if (req.cancelled) throw new DocumentTransfer.Failure("Import cancelled.");
                    req.source = source;
                }
                byte[] leaf = DocumentTransfer.leaf(name);
                int result = transferInboxAs(req, subdir, leaf, fd, source, declared, false);
                return result == 'P' ? transferInboxAs(req, subdir, leaf, fd, source, declared, true) : result;
            }
        }
    }

    private int transferInboxAs(Request req, String subdir, byte[] name, AssetFileDescriptor fd, InputStream source, long size, boolean root) throws IOException {
        req.cancellation.throwIfCanceled();
        String path = new File(getApplicationInfo().nativeLibraryDir, "libioswine-document-copy.so").getPath();
        String command = "exec '" + path.replace("'", "'\\''") + "' " + (root ? "root-owned-inbox" : "shell-inbox");
        Process helper = startSu(root ? "0" : "2000", command);
        try {
            synchronized (req) {
                if (req.cancelled) throw new DocumentTransfer.Failure("Import cancelled.");
                req.helper = helper;
            }
            return DocumentTransfer.sendInbox(helper, req.app, subdir, name, source, size, () -> {
                if (fd.getParcelFileDescriptor().canDetectErrors()) fd.getParcelFileDescriptor().checkError();
                synchronized (req) {
                    if (req.cancelled || !guestImportValid(req.ticket)) return false;
                    req.committing = true;
                    return true;
                }
            });
        } finally {
            helper.destroy();
        }
    }

    private void cancel(Request req) {
        Process helper;
        InputStream source;
        synchronized (req) {
            if (req.committing) return; // publication already authorized; await its result
            req.cancelled = true;
            helper = req.helper;
            source = req.source;
        }
        if (req.guestMode) completeGuest(req, PICK_CANCELLED, null, null, "Import cancelled.");
        else complete(req, "Import cancelled.");
        new Thread(() -> {
            if (helper != null) helper.destroy();
            try { if (source != null) source.close(); } catch (IOException ignored) { }
            req.cancellation.cancel();
        }, "document-cancel").start();
    }

    private void completeGuest(Request req, int status, String subdir, String leaf, String message) {
        if (current != req) return;
        current = null;
        pendingDialog = null;
        if (progress != null) { progress.dismiss(); progress = null; }
        if (finishGuestImport(req.ticket, status, subdir, leaf, message) && status == PICK_ERROR &&
                !isFinishing() && !isDestroyed() && !destroying && message != null && !message.isEmpty()) {
            Toast.makeText(this, message, Toast.LENGTH_LONG).show();
        }
    }

    private void complete(Request req, String status) {
        if (req.guestMode) {
            completeGuest(req, PICK_ERROR, null, null, status);
            return;
        }
        if (current != req) return;
        current = null;
        pendingDialog = null;
        if (progress != null) { progress.dismiss(); progress = null; }
        if (finishImport(req.ticket, status) && !isFinishing() && !isDestroyed() && !destroying) {
            Toast.makeText(this, status, Toast.LENGTH_LONG).show();
        }
        importFinished(req.app);
    }

    @Override protected void onDestroy() {
        destroying = true; // a recreation explains itself on the next result; no "cancelled" toast now
        if (timingManager != null) {
            timingDisplay(-1, 0, 0, false);
            timingManager.unregisterDisplayListener(timingListener);
            timingManager = null;
        }
        if (current != null) cancel(current);
        if (safariRequest != null) completeSafari(safariRequest, SAFARI_ERROR, null);
        if (authRequest != null) completeAuth(authRequest, AUTH_ERROR, null);
        if (media != null) media.onDestroy();
        pendingDialog = null;
        current = null; // an already-committing worker must not call into a recreated native launcher
        safariRequest = null;
        authRequest = null;
        if (progress != null) { progress.dismiss(); progress = null; }
        if (clipboardBridge != null) { clipboardBridge.close(); clipboardBridge = null; }
        MAIN.removeCallbacks(poll);
        if (icons != null) icons.detach(); // null when onCreate never ran
        if (attached) {
            attached = false;
            nativeDetach(); // joins the native workers before the Activity reference is dropped
        }
        if (live.get() == this) live = new WeakReference<>(null);
        super.onDestroy();
    }
}
