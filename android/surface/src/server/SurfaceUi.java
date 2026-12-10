package org.ioswine.surface;

import android.animation.Animator;
import android.animation.AnimatorListenerAdapter;
import android.content.res.ColorStateList;
import android.graphics.Color;
import android.graphics.Typeface;
import android.os.Handler;
import android.os.Looper;
import android.os.ParcelFileDescriptor;
import android.text.method.ScrollingMovementMethod;
import android.view.Gravity;
import android.view.MotionEvent;
import android.view.SurfaceView;
import android.view.View;
import android.view.ViewGroup;
import android.view.accessibility.AccessibilityEvent;
import android.view.animation.DecelerateInterpolator;
import android.widget.FrameLayout;
import android.widget.LinearLayout;
import android.widget.ProgressBar;
import android.widget.ScrollView;
import android.widget.TextView;
import android.widget.Toast;

import java.io.File;
import java.io.IOException;
import java.io.InputStream;
import java.lang.ref.WeakReference;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.HashMap;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Locale;
import java.util.Map;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;
import java.util.concurrent.atomic.AtomicReference;

import static org.ioswine.surface.IosKit.W_MEDIUM;
import static org.ioswine.surface.IosKit.W_REGULAR;
import static org.ioswine.surface.IosKit.W_SEMIBOLD;
import static org.ioswine.surface.SurfaceModel.Settings;
import static org.ioswine.surface.SurfaceModel.Status;

/**
 * The presenter's views: a viewer (the guest SurfaceView edge to edge, under
 * the translucent Android bars, with a control bar that Back reveals) under a
 * three-tab launcher, and bottom sheets. Every interactive control and
 * status row carries a deterministic contentDescription.
 */
final class SurfaceUi {
    static final int TAB_APPS = 0, TAB_STATUS = 1, TAB_SETTINGS = 2;
    static final String[] TAB_NAMES = {"Apps", "Status", "Settings"};
    private static final int[] TAB_GLYPHS = {IosKit.Glyph.APPS, IosKit.Glyph.STATUS, IosKit.Glyph.SETTINGS};
    private static final int[][] APP_COLORS = {{0xFF8E6CFF, 0xFF5B3FD6}, {0xFFFF5E57, 0xFFD62D24}, {0xFF5AC8FA, 0xFF0A7AFF}};
    private static final int[][] DYNAMIC_COLORS = {
            {0xFF34C759, 0xFF1B8A3A}, {0xFF5E5CE6, 0xFF3634A3}, {0xFFFF9F0A, 0xFFD97706}, {0xFF32ADE6, 0xFF007AFF},
            {0xFFFF375F, 0xFFC81E45}, {0xFF30B0C7, 0xFF0E7490}, {0xFFAF52DE, 0xFF7E22CE}, {0xFFFF6482, 0xFFD6336C}
    };
    /** iOS green darkened until white 12 sp text on it reaches WCAG AA (5.4:1); the same in light and dark. */
    static final int RETURN_GREEN = 0xFF1F7A35;

    private final PresenterActivity a;
    private final IosKit vk; // the viewer is always dark, like a device bezel
    private IosKit k;

    final FrameLayout root;
    /** How long the revealed control bar stays over the guest without a touch on it. */
    static final long CHROME_SHOW_MS = 4000;
    private final FrameLayout viewer;
    private final LinearLayout chrome;
    private boolean chromeShown, chromePinned; // pinned: no guest frame yet, nothing to cover
    private final Runnable hideChrome = () -> showChrome(false);
    final SurfaceView surface;
    private final TextView pill;
    private final IosKit.Glyph pillDot;
    private final TextView appsButton, importButton;
    private LinearLayout frameWait;
    private ProgressBar frameSpinner;
    private View frameIcon;
    private TextView frameTitle, frameDetail, frameStop;
    private final FrameLayout launcher;
    private final FrameLayout sheetLayer;

    private FrameLayout pages;
    private View statusScrim;
    private final ScrollView[] page = new ScrollView[3];
    private LinearLayout tabBar;
    private final List<TextView> tabLabels = new ArrayList<>();
    private final List<IosKit.Glyph> tabIcons = new ArrayList<>();
    private int tab = TAB_APPS;
    private boolean viewerShown;
    private int insetL, insetT, insetR, insetB;

    // Apps tab
    private TextView capsuleTitle, capsuleDetail, banner, bannerStop, statusStop, appsHeader;
    private IosKit.Glyph capsuleGlyph;
    private LinearLayout bannerCard, busyBannerSlot, appsContainer;
    private final Map<String, AppCard> cardMap = new LinkedHashMap<>();
    private TextView appsFooter;
    private String appsOrderKey = "", busyBannerKey = "";
    private long observedLaunchMs = -1, logEpoch;
    private long firstFramePid;
    private static long bundleStartMs, bundleEpoch;
    private static String bundleFailure = "", nativeFailureAtBundleStart = "";
    private static final AtomicReference<Process> activeBundleProcess = new AtomicReference<>();
    private static ParcelFileDescriptor bundleGate;
    private static final long LAUNCH_DEBOUNCE_MS = 500;
    private long lastLaunchTapMs = -LAUNCH_DEBOUNCE_MS;
    private String lastCapsuleDetail;
    private boolean lastCapsuleDark;
    private static String launchingBundle; // main thread; survives Activity recreation
    private static volatile boolean stopRequestedForBundle;
    private static volatile boolean purgingBundle;
    private static WeakReference<SurfaceUi> liveUi = new WeakReference<>(null);

    static String activeBundleName() { return SurfaceModel.bundleStem(launchingBundle); }
    static void markBundleStopRequested() {
        if (launchingBundle == null) return;
        stopRequestedForBundle = true;
        closeBundleGate(); // revoke a launch awaiting su authorization
        Process wrapper = activeBundleProcess.get();
        if (wrapper != null) new Thread(wrapper::destroy, "ioswine-stop-bundle").start();
    }

    private static void closeBundleGate() {
        if (bundleGate == null) return;
        try { bundleGate.close(); } catch (IOException ignored) { }
        bundleGate = null;
    }

    boolean starting(Status s) {
        long pid = s.num("session.pid", 0);
        if (!s.guest()) firstFramePid = 0;
        else if (s.frameShown() || s.num("scanout.lastFrame", 0) > 0) firstFramePid = pid;
        return !(pid > 0 && pid == firstFramePid) && s.starting(launchingBundle);
    }

    void clearBundleFailure() { bundleFailure = nativeFailureAtBundleStart = ""; }

    String failure(Status s) {
        if (!bundleFailure.isEmpty()) return bundleFailure;
        String nativeFailure = s.str("launcher.failure");
        return nativeFailure.equals(nativeFailureAtBundleStart) ? "" : nativeFailure;
    }

    private String currentLog(Status s) {
        long start = launchingBundle != null ? bundleEpoch : s.bool("launcher.launching") ? s.num("launcher.startEpoch", 0) : 0;
        if (start == 0 && s.bool("device.launchShRunning") && s.get("device.sessionAgeS") != null)
            start = System.currentTimeMillis() / 1000 - s.num("device.sessionAgeS", 0) - 1;
        return logEpoch < start ? "" : logTail;
    }

    String launchStage(Status s) {
        long now = android.os.SystemClock.elapsedRealtime();
        long elapsed = launchingBundle != null ? (now - bundleStartMs) / 1000 : s.bool("launcher.launching")
                ? s.num("launcher.elapsedS", 0) : Math.max(s.num("device.sessionAgeS", 0),
                        observedLaunchMs < 0 ? 0 : (now - observedLaunchMs) / 1000);
        return SurfaceModel.launchStage(s, currentLog(s), elapsed);
    }
    private static final ExecutorService DETAILS = Executors.newSingleThreadExecutor(r -> {
        Thread t = new Thread(r, "ioswine-bundle-details");
        t.setDaemon(true);
        return t;
    });
    private final Map<String, SurfaceModel.BundleDetails> bundleDetails = new HashMap<>();
    private LinearLayout returnBar;
    private TextView returnDetail;

    // Status tab
    private IosKit.ValueRow rBackend, rScanout, rCredits, rBuffer, rDisplay, rFps, rTimeline, rViewport;
    private IosKit.ValueRow rApp, rIsws, rSaf, rSafari, rTrust, rGles, rAudio, rClip, rCandidate, rLastLaunch, rDevice;
    private IosKit.Segmented logFilter;
    private TextView logText;
    private String logTail = "";

    // Settings tab
    private IosKit.Segmented sRenderer, sScreen;
    private IosKit.SwitchRow sCredits, sVote, sTiming, sGlass, sCompact, sKeepOn, sStatusBar, sTrust, sPlayback, sClip;
    private TextView rendererFooter, bridgesFooter, aboutBuild;
    private IosKit.ValueRow version;
    private final TextView[] storageValues = new TextView[SurfaceModel.APP_KEYS.length];

    // Sheet
    private Runnable sheetBinder;
    private Runnable sheetClosed;

    SurfaceUi(PresenterActivity activity, boolean dark) {
        liveUi = new WeakReference<>(this);
        a = activity;
        vk = new IosKit(activity, true);
        k = new IosKit(activity, dark);
        root = new FrameLayout(activity);
        root.setBackgroundColor(Color.BLACK);
        root.setAccessibilityDelegate(new TextChangeThrottle());

        // The guest fills the screen: its own status strip and home indicator
        // area sit under Android's status and navigation bars.
        viewer = new FrameLayout(activity);
        viewer.setBackgroundColor(Color.BLACK);
        surface = new SurfaceView(activity);
        surface.setContentDescription("iOS guest display");
        surface.setFocusable(true);
        surface.setFocusableInTouchMode(true);
        FrameLayout surfaceBox = new FrameLayout(activity);
        surfaceBox.addView(surface, new FrameLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.MATCH_PARENT));
        FrameLayout.LayoutParams wl = IosKit.frame(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT,
                Gravity.CENTER);
        wl.setMargins(vk.dp(28), 0, vk.dp(28), 0);
        surfaceBox.addView(buildFrameWait(), wl);
        viewer.addView(surfaceBox, new FrameLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.MATCH_PARENT));

        // Over the guest only while revealed (Back, or briefly when the viewer
        // opens); a touch on it keeps it up, a touch on the guest dismisses it.
        chrome = new LinearLayout(activity) {
            @Override public boolean dispatchTouchEvent(MotionEvent e) {
                if (!chromeShown) return false; // fading out: the guest gets the touch
                armChromeTimeout();
                return super.dispatchTouchEvent(e);
            }
        };
        chrome.setOrientation(LinearLayout.VERTICAL);
        chrome.setBackgroundColor(0xF20B0B0C);
        chrome.setClickable(true); // nothing under the bar reaches the guest
        chrome.setVisibility(View.GONE);
        LinearLayout bar = new LinearLayout(activity);
        bar.setGravity(Gravity.CENTER_VERTICAL);
        bar.setPadding(vk.dp(10), vk.dp(5), vk.dp(10), vk.dp(5));
        appsButton = barButton("Apps", IosKit.Glyph.APPS);
        appsButton.setContentDescription("Apps: return to the ioswine launcher, keep the guest running");
        appsButton.setOnClickListener(v -> a.showLauncher(TAB_APPS));
        bar.addView(appsButton);
        bar.addView(new View(activity), new LinearLayout.LayoutParams(0, 1, 1));
        importButton = barButton("Import", IosKit.Glyph.IMPORT);
        importButton.setOnClickListener(v -> a.importFromViewer());
        bar.addView(importButton);
        chrome.addView(bar, new LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, vk.dp(52)));
        viewer.addView(chrome, new FrameLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.WRAP_CONTENT, Gravity.BOTTOM));

        // The live status pill stays on screen while the guest runs: a small
        // button in the top-right corner of the guest's status strip, below
        // Android's status bar and above the app's own top bar, clear of the
        // navigation gesture area at the bottom.
        pill = vk.numbers("", 10, W_SEMIBOLD, 0xF2FFFFFF);
        pill.setGravity(Gravity.CENTER);
        pill.setMaxLines(1);
        pill.setEllipsize(android.text.TextUtils.TruncateAt.END); // narrow phones: show that text was cut
        pill.setPadding(vk.dp(9), vk.dp(3), vk.dp(10), vk.dp(3));
        pill.setBackground(vk.rounded(0xD91C1C1E, 100));
        pillDot = new IosKit.Glyph(IosKit.Glyph.DOT, vk.p.gray);
        pillDot.setBounds(0, 0, vk.dp(7), vk.dp(7));
        pill.setCompoundDrawablesRelative(pillDot, null, null, null);
        pill.setCompoundDrawablePadding(vk.dp(5));
        pill.setClickable(true);
        pill.setFocusable(true);
        pill.setOnTouchListener(IosKit.PRESS);
        pill.setOnClickListener(v -> openQuickSheet());
        FrameLayout.LayoutParams pp = new FrameLayout.LayoutParams(ViewGroup.LayoutParams.WRAP_CONTENT,
                ViewGroup.LayoutParams.WRAP_CONTENT, Gravity.TOP | Gravity.END);
        pp.setMarginEnd(vk.dp(16));
        viewer.addView(pill, pp);
        pill.addOnLayoutChangeListener((v, l, t, r, b, ol, ot, or, ob) -> {
            if (b - t != ob - ot) placePill();
        });
        root.addView(viewer, new FrameLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.MATCH_PARENT));

        launcher = new FrameLayout(activity);
        launcher.setClickable(true); // nothing reaches the covered guest view
        root.addView(launcher, new FrameLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.MATCH_PARENT));
        sheetLayer = new FrameLayout(activity);
        sheetLayer.setVisibility(View.GONE);
        root.addView(sheetLayer, new FrameLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.MATCH_PARENT));
        buildLauncher();
    }

    private TextView barButton(String label, int glyph) {
        TextView b = vk.text(label, 11, W_MEDIUM, 0xD9FFFFFF);
        b.setGravity(Gravity.CENTER);
        IosKit.Glyph g = new IosKit.Glyph(glyph, 0xD9FFFFFF);
        g.setBounds(0, 0, vk.dp(22), vk.dp(22));
        b.setCompoundDrawablesRelative(null, g, null, null);
        b.setCompoundDrawablePadding(vk.dp(2));
        b.setMinWidth(vk.dp(64));
        b.setPadding(vk.dp(6), vk.dp(2), vk.dp(6), vk.dp(2));
        b.setClickable(true);
        b.setFocusable(true);
        b.setOnTouchListener(IosKit.PRESS);
        return b;
    }

    /** Over the guest surface until a real frame arrives: what the viewer waits for, and ways out. */
    private View buildFrameWait() {
        frameWait = new LinearLayout(a);
        frameWait.setOrientation(LinearLayout.VERTICAL);
        frameWait.setGravity(Gravity.CENTER_HORIZONTAL);
        frameWait.setBackground(vk.rounded(0xF21C1C1E, 18));
        frameWait.setPadding(vk.dp(20), vk.dp(18), vk.dp(20), vk.dp(16));
        frameWait.setClickable(true); // taps on the card never reach the guest
        frameWait.setFocusable(true);
        frameWait.setAccessibilityLiveRegion(View.ACCESSIBILITY_LIVE_REGION_POLITE);
        frameWait.setVisibility(View.GONE);
        frameSpinner = new ProgressBar(a, null, android.R.attr.progressBarStyleSmall);
        frameSpinner.setIndeterminate(true);
        frameSpinner.setIndeterminateTintList(ColorStateList.valueOf(0xD9FFFFFF));
        frameSpinner.setImportantForAccessibility(View.IMPORTANT_FOR_ACCESSIBILITY_NO);
        frameWait.addView(frameSpinner, new LinearLayout.LayoutParams(vk.dp(24), vk.dp(24)));
        frameIcon = vk.glyphView(IosKit.Glyph.INFO, vk.p.orange, 26);
        frameWait.addView(frameIcon);
        frameTitle = vk.text("Waiting for first frame", 17, W_SEMIBOLD, Color.WHITE);
        frameTitle.setGravity(Gravity.CENTER);
        frameTitle.setPadding(0, vk.dp(10), 0, 0);
        frameWait.addView(frameTitle);
        frameDetail = vk.text("", 13, W_REGULAR, 0xB3FFFFFF);
        frameDetail.setGravity(Gravity.CENTER);
        frameDetail.setPadding(0, vk.dp(6), 0, 0);
        frameWait.addView(frameDetail);
        // Two equal buttons, Stop full width below: fits a 320 dp phone without clipping a label.
        LinearLayout actions = new LinearLayout(a);
        actions.setPadding(0, vk.dp(14), 0, 0);
        // Text-only, like iOS alert buttons: a glyph would sit at the far edge of a stretched button.
        TextView status = vk.button("Status", IosKit.BTN_TINTED, 0);
        status.setContentDescription("Open Status: renderer, scanout and logs");
        status.setOnClickListener(v -> a.showLauncher(TAB_STATUS));
        TextView apps = vk.button("Apps", IosKit.BTN_GRAY, 0);
        apps.setContentDescription("Back to Apps, the guest keeps running");
        apps.setOnClickListener(v -> a.showLauncher(TAB_APPS));
        frameStop = vk.button("Force Stop", IosKit.BTN_DESTRUCTIVE, 0);
        frameStop.setContentDescription("Stop the guest that shows no frames");
        frameStop.setOnClickListener(v -> a.stopGuest());
        for (TextView b : new TextView[]{status, apps, frameStop}) b.setMinHeight(vk.dp(44));
        LinearLayout.LayoutParams sl = new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1);
        LinearLayout.LayoutParams al = new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1);
        al.setMarginStart(vk.dp(8));
        actions.addView(status, sl);
        actions.addView(apps, al);
        frameWait.addView(actions, new LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.WRAP_CONTENT));
        LinearLayout.LayoutParams stop = new LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.WRAP_CONTENT);
        stop.topMargin = vk.dp(8);
        frameWait.addView(frameStop, stop);
        return frameWait;
    }

    private void bindFrameWait(Status s, int phase, long waitedMs, int context) {
        boolean show = SurfaceModel.frameWaitVisible(phase, context, waitedMs);
        frameWait.setVisibility(show ? View.VISIBLE : View.GONE);
        if (!show) return;
        boolean waiting = phase == SurfaceModel.VIEW_WAITING;
        frameSpinner.setVisibility(waiting ? View.VISIBLE : View.GONE);
        frameIcon.setVisibility(waiting ? View.GONE : View.VISIBLE);
        String title = SurfaceModel.frameWaitTitle(phase, context);
        String detail = SurfaceModel.frameWaitDetail(s, phase, waitedMs);
        if (!title.contentEquals(frameTitle.getText())) frameTitle.setText(title);
        if (!detail.contentEquals(frameDetail.getText())) frameDetail.setText(detail);
        frameStop.setVisibility(s.guestConnected() ? View.VISIBLE : View.GONE);
        String description = title + ". " + detail;
        // A polite live region: only a real change of phase or reason is announced.
        if (!description.contentEquals(String.valueOf(frameWait.getContentDescription())))
            frameWait.setContentDescription(description);
    }

    IosKit kit() { return k; }
    int tab() { return tab; }
    boolean viewerShown() { return viewerShown; }
    boolean chromeShown() { return chromeShown; }

    // ------------------------------------------------------------------
    // Viewer control bar
    // ------------------------------------------------------------------

    void toggleChrome() { showChrome(!chromeShown); }

    void showChrome(boolean show) {
        chrome.removeCallbacks(hideChrome);
        if (show && !viewerShown) show = false;
        if (show == chromeShown) {
            if (show) armChromeTimeout();
            return;
        }
        chromeShown = show;
        chrome.animate().cancel();
        if (show) {
            chrome.setVisibility(View.VISIBLE);
            chrome.setAlpha(0f);
            chrome.setTranslationY(vk.dp(24));
            chrome.animate().alpha(1f).translationY(0).setDuration(180).setListener(null).start();
            armChromeTimeout();
        } else if (viewerShown && chrome.isShown()) {
            chrome.animate().alpha(0f).translationY(vk.dp(24)).setDuration(160).setListener(new AnimatorListenerAdapter() {
                @Override public void onAnimationEnd(Animator animation) {
                    if (!chromeShown) chrome.setVisibility(View.GONE);
                }
            }).start();
        } else {
            chrome.setVisibility(View.GONE);
        }
    }

    private Status lastStatus; // the guest mapping places the floating pill

    /** Pill top edge: centred in the guest's 59 pt top safe area (393 pt wide screen) below Android's
     *  status bar, or just below the status bar when that strip is too short. */
    static int pillFloatTop(Status s, int insetTop, int pillH, int gap) {
        long mw = s.num("presenter.mapping.w", 0), my = s.num("presenter.mapping.y", 0);
        if (!s.bool("presenter.mapping.valid") || mw <= 0) return insetTop + gap;
        long safeBottom = my + Math.round(mw * 59.0 / 393.0);
        long room = safeBottom - insetTop;
        return room >= pillH ? (int) (insetTop + (room - pillH) / 2) : insetTop + gap;
    }

    private void placePill() {
        int pillH = pill.getHeight() > 0 ? pill.getHeight() : vk.dp(18);
        int top = lastStatus != null ? pillFloatTop(lastStatus, insetT, pillH, vk.dp(4)) : insetT + vk.dp(4);
        FrameLayout.LayoutParams lp = (FrameLayout.LayoutParams) pill.getLayoutParams();
        if (lp.topMargin == top) return;
        lp.topMargin = top;
        pill.setLayoutParams(lp);
    }

    private void armChromeTimeout() {
        chrome.removeCallbacks(hideChrome);
        if (!chromePinned) chrome.postDelayed(hideChrome, CHROME_SHOW_MS);
    }

    /** Until the guest's first frame the bar stays up; afterwards it hides on its own. */
    private void pinChrome(boolean pin) {
        if (pin == chromePinned) return;
        chromePinned = pin;
        if (!viewerShown) return;
        if (pin) showChrome(true);
        else if (chromeShown) armChromeTimeout();
    }

    // ------------------------------------------------------------------
    // Insets, theme, mode switching
    // ------------------------------------------------------------------

    void applyInsets(int left, int top, int right, int bottom) {
        insetL = left; insetT = top; insetR = right; insetB = bottom;
        viewer.setPadding(left, 0, right, 0);
        chrome.setPadding(0, 0, 0, bottom);
        placePill();
        applyLauncherInsets();
        if (sheetBinder != null) sheetLayer.setPadding(left, top, right, 0);
    }

    private void applyLauncherInsets() {
        if (pages == null) return;
        launcher.setPadding(insetL, 0, insetR, 0);
        for (ScrollView s : page) if (s != null) s.setPadding(0, insetT, 0, k.dp(12));
        statusScrim.getLayoutParams().height = insetT;
        statusScrim.requestLayout();
        tabBar.setPadding(0, k.dp(6), 0, insetB + k.dp(4));
    }

    void rebuildLauncher(boolean dark) {
        if (k.p.dark == dark) return;
        k = new IosKit(a, dark);
        lastCapsuleDetail = null;
        cardMap.clear();
        appsOrderKey = "";
        busyBannerKey = "";
        launcher.removeAllViews();
        tabLabels.clear();
        tabIcons.clear();
        buildLauncher();
        applyLauncherInsets();
        closeSheet(false);
    }

    void showViewer(boolean show) {
        if (show == viewerShown) return;
        viewerShown = show;
        if (show) {
            launcher.animate().alpha(0f).setDuration(180).setListener(new AnimatorListenerAdapter() {
                @Override public void onAnimationEnd(Animator animation) {
                    if (viewerShown) launcher.setVisibility(View.GONE);
                }
            }).start();
            surface.requestFocus();
            showChrome(true); // shows where Apps, Import and the live status went
        } else {
            showChrome(false);
            launcher.animate().cancel();
            launcher.setAlpha(1f);
            launcher.setVisibility(View.VISIBLE);
        }
    }

    void selectTab(int t) {
        if (t < 0 || t > 2) return;
        tab = t;
        for (int i = 0; i < 3; i++) {
            page[i].setVisibility(i == t ? View.VISIBLE : View.GONE);
            int c = i == t ? k.p.blue : k.p.gray;
            tabLabels.get(i).setTextColor(c);
            tabIcons.get(i).setColor(c);
            tabLabels.get(i).setSelected(i == t);
            tabLabels.get(i).setContentDescription(TAB_NAMES[i] + " tab" + (i == t ? ", selected" : ""));
        }
    }

    // ------------------------------------------------------------------
    // Launcher
    // ------------------------------------------------------------------

    private void buildLauncher() {
        launcher.setBackgroundColor(k.p.bg);
        pages = new FrameLayout(a);
        LinearLayout column = new LinearLayout(a);
        column.setOrientation(LinearLayout.VERTICAL);
        column.addView(pages, new LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, 0, 1));
        page[TAB_APPS] = scroll(buildApps());
        page[TAB_STATUS] = scroll(buildStatus());
        page[TAB_SETTINGS] = scroll(buildSettings());
        for (ScrollView s : page) pages.addView(s);

        tabBar = new LinearLayout(a);
        tabBar.setOrientation(LinearLayout.VERTICAL);
        tabBar.setBackgroundColor(k.p.bar);
        View top = new View(a);
        top.setBackgroundColor(k.p.dark ? 0xFF2C2C2E : 0xFFD1D1D6);
        LinearLayout items = new LinearLayout(a);
        for (int i = 0; i < 3; i++) {
            final int index = i;
            IosKit.Glyph g = new IosKit.Glyph(TAB_GLYPHS[i], k.p.gray);
            g.setBounds(0, 0, k.dp(24), k.dp(24));
            TextView t = k.text(TAB_NAMES[i], 10, W_MEDIUM, k.p.gray);
            t.setGravity(Gravity.CENTER);
            t.setCompoundDrawablesRelative(null, g, null, null);
            t.setCompoundDrawablePadding(k.dp(3));
            t.setPadding(0, k.dp(2), 0, k.dp(2));
            t.setClickable(true);
            t.setFocusable(true);
            t.setOnClickListener(v -> a.selectTab(index));
            tabLabels.add(t);
            tabIcons.add(g);
            items.addView(t, new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1));
        }
        LinearLayout barColumn = tabBar;
        barColumn.addView(items);
        column.addView(buildReturnBar());
        FrameLayout barFrame = new FrameLayout(a);
        barFrame.addView(tabBar);
        barFrame.addView(top, new FrameLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, 1, Gravity.TOP));
        column.addView(barFrame);
        launcher.addView(column);
        // Scrolled content never runs under the Android clock and icons.
        statusScrim = new View(a);
        statusScrim.setBackgroundColor(IosKit.alpha(k.p.bg, 0xF5));
        statusScrim.setImportantForAccessibility(View.IMPORTANT_FOR_ACCESSIBILITY_NO);
        launcher.addView(statusScrim, new FrameLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, insetT, Gravity.TOP));
        selectTab(tab);
        applyLauncherInsets();
    }

    /** Above the tab bar on every launcher tab while any guest is connected, known or not. */
    private View buildReturnBar() {
        returnBar = new LinearLayout(a);
        returnBar.setGravity(Gravity.CENTER_VERTICAL);
        returnBar.setPadding(k.dp(14), k.dp(9), k.dp(12), k.dp(9));
        returnBar.setBackground(k.rounded(RETURN_GREEN, 14));
        returnBar.setMinimumHeight(k.dp(52));
        returnBar.setClickable(true);
        returnBar.setFocusable(true);
        returnBar.setOnTouchListener(IosKit.PRESS);
        returnBar.setOnClickListener(v -> a.returnToViewer());
        returnBar.setAccessibilityDelegate(new View.AccessibilityDelegate() {
            @Override public void onInitializeAccessibilityNodeInfo(View host,
                                                                    android.view.accessibility.AccessibilityNodeInfo info) {
                super.onInitializeAccessibilityNodeInfo(host, info);
                info.setClassName(android.widget.Button.class.getName());
            }
        });
        returnBar.addView(k.glyphView(IosKit.Glyph.PLAY, Color.WHITE, 18));
        LinearLayout texts = new LinearLayout(a);
        texts.setOrientation(LinearLayout.VERTICAL);
        texts.setPadding(k.dp(10), 0, k.dp(8), 0);
        texts.addView(k.text("Return to Viewer", 15, W_SEMIBOLD, Color.WHITE));
        returnDetail = k.numbers("", 12, W_MEDIUM, Color.WHITE);
        returnDetail.setMaxLines(1);
        returnDetail.setEllipsize(android.text.TextUtils.TruncateAt.END);
        texts.addView(returnDetail);
        returnBar.addView(texts, IosKit.weight(1));
        returnBar.addView(k.glyphView(IosKit.Glyph.CHEVRON, Color.WHITE, 14));
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.WRAP_CONTENT);
        lp.setMargins(k.dp(12), k.dp(6), k.dp(12), k.dp(8));
        returnBar.setLayoutParams(lp);
        returnBar.setVisibility(View.GONE);
        return returnBar;
    }

    private void bindReturnBar(Status s) {
        boolean show = s.guestConnected();
        returnBar.setVisibility(show ? View.VISIBLE : View.GONE);
        if (!show) return;
        String detail = SurfaceModel.guestLabel(s) + " · " + SurfaceModel.frameState(s);
        if (!detail.contentEquals(returnDetail.getText())) returnDetail.setText(detail);
        String description = "Return to viewer: " + detail;
        if (!description.contentEquals(String.valueOf(returnBar.getContentDescription())))
            returnBar.setContentDescription(description);
    }

    private ScrollView scroll(View content) {
        ScrollView s = new ScrollView(a);
        s.setClipToPadding(false);
        s.setFillViewport(true);
        s.setVerticalScrollBarEnabled(false);
        s.addView(content);
        return s;
    }

    private LinearLayout column() {
        LinearLayout c = new LinearLayout(a);
        c.setOrientation(LinearLayout.VERTICAL);
        c.setPadding(0, 0, 0, k.dp(24));
        return c;
    }

    private static LinearLayout.LayoutParams wrap() {
        return new LinearLayout.LayoutParams(ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT);
    }

    /** Live text (fps, uptimes, elapsed counters, the log) changes on every poll, and uiautomator
     *  dumps only after 1 s without accessibility events. Pass at most one text-only content
     *  change per 3 s; structure, visibility and every other event type pass unchanged. */
    static final class TextChangeThrottle extends View.AccessibilityDelegate {
        static final long INTERVAL_MS = 3000;
        private static final int TEXT_ONLY = AccessibilityEvent.CONTENT_CHANGE_TYPE_TEXT |
                AccessibilityEvent.CONTENT_CHANGE_TYPE_CONTENT_DESCRIPTION;
        private long lastPassedMs = -INTERVAL_MS;

        boolean pass(AccessibilityEvent e) {
            if (e.getEventType() != AccessibilityEvent.TYPE_WINDOW_CONTENT_CHANGED) return true;
            int types = e.getContentChangeTypes();
            if (types == 0 || (types & ~TEXT_ONLY) != 0) return true;
            long now = android.os.SystemClock.uptimeMillis();
            if (now - lastPassedMs < INTERVAL_MS) return false;
            lastPassedMs = now;
            return true;
        }

        @Override public boolean onRequestSendAccessibilityEvent(ViewGroup host, View child, AccessibilityEvent e) {
            return pass(e) && super.onRequestSendAccessibilityEvent(host, child, e);
        }

        @Override public void sendAccessibilityEventUnchecked(View host, AccessibilityEvent e) {
            if (pass(e)) super.sendAccessibilityEventUnchecked(host, e);
        }
    }

    private static void setTextIfChanged(TextView tv, CharSequence text) {
        if (tv != null && !text.toString().contentEquals(tv.getText())) tv.setText(text);
    }

    private static void setDescIfChanged(View v, String desc) {
        if (v != null && !desc.contentEquals(String.valueOf(v.getContentDescription()))) v.setContentDescription(desc);
    }

    private boolean allowLaunchTap() {
        long now = android.os.SystemClock.uptimeMillis();
        if (now - lastLaunchTapMs < LAUNCH_DEBOUNCE_MS) return false;
        lastLaunchTapMs = now;
        return true;
    }

    // ---------------- Apps ----------------

    private static int[] bundleColors(String bundle, int builtInIndex) {
        if (builtInIndex >= 0 && builtInIndex < APP_COLORS.length) return APP_COLORS[builtInIndex];
        return DYNAMIC_COLORS[Math.floorMod(bundle.hashCode(), DYNAMIC_COLORS.length)];
    }

    private final class AppCard {
        final String bundle;
        final int builtInIndex;
        final String key;
        final LinearLayout card;
        final TextView titleView, bundleIdView, subtitle, live, state, primary, importer, storage, stop;
        private int lastState = -1;

        AppCard(String bundle) {
            this.bundle = bundle;
            this.builtInIndex = SurfaceModel.builtInIndexForBundle(bundle);
            this.key = builtInIndex >= 0 ? SurfaceModel.APP_KEYS[builtInIndex] : "";
            String initialName = SurfaceModel.displayNameForBundle(bundle, bundleDetails);
            int[] colors = bundleColors(bundle, builtInIndex);
            card = k.card();
            LinearLayout head = k.row();
            head.setPadding(k.dp(14), k.dp(12), k.dp(14), k.dp(12));
            head.addView(a.icons.view(k, bundle, initialName, colors[0], colors[1], 52));
            LinearLayout texts = new LinearLayout(a);
            texts.setOrientation(LinearLayout.VERTICAL);
            texts.setPadding(k.dp(12), 0, k.dp(10), 0);
            LinearLayout title = new LinearLayout(a);
            title.setGravity(android.view.Gravity.CENTER_VERTICAL);
            titleView = k.text(initialName, 17, W_SEMIBOLD, k.p.label);
            titleView.setMaxLines(1);
            titleView.setEllipsize(android.text.TextUtils.TruncateAt.END);
            title.addView(titleView, new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1));
            state = k.pill("Ready", k.p.blue);
            LinearLayout.LayoutParams sp = wrap();
            sp.setMarginStart(k.dp(8));
            title.addView(state, sp);
            texts.addView(title);
            bundleIdView = k.text("", 12, W_REGULAR, k.p.secondary);
            bundleIdView.setPadding(0, k.dp(2), 0, 0);
            bundleIdView.setMaxLines(1);
            bundleIdView.setEllipsize(android.text.TextUtils.TruncateAt.END);
            bundleIdView.setVisibility(View.GONE);
            texts.addView(bundleIdView);
            subtitle = k.numbers("Measuring storage…", 13, W_REGULAR, k.p.secondary);
            subtitle.setPadding(0, k.dp(4), 0, 0);
            texts.addView(subtitle);
            live = k.numbers("", 13, W_MEDIUM, k.p.green);
            live.setPadding(0, k.dp(2), 0, 0);
            live.setVisibility(View.GONE);
            texts.addView(live);
            head.addView(texts, IosKit.weight(1));
            primary = k.button("Launch", IosKit.BTN_FILLED, IosKit.Glyph.PLAY);
            primary.setMinWidth(k.dp(96));
            head.addView(primary, wrap());
            head.setFocusable(true);
            card.addView(head);
            card.addView(k.hairline(14));
            LinearLayout actions = new LinearLayout(a);
            actions.setPadding(k.dp(12), k.dp(10), k.dp(12), k.dp(12));
            if (builtInIndex >= 0) {
                importer = k.button("Import", IosKit.BTN_TINTED, IosKit.Glyph.IMPORT);
                importer.setOnClickListener(v -> a.importToApp(builtInIndex));
                importer.setContentDescription("Import file to " + initialName + " Documents");
            } else {
                importer = null;
            }
            storage = k.button("Storage", IosKit.BTN_TINTED, IosKit.Glyph.STORAGE);
            stop = k.button("Stop", IosKit.BTN_DESTRUCTIVE, IosKit.Glyph.STOP);
            TextView[] all = importer != null ? new TextView[]{importer, storage, stop} : new TextView[]{storage, stop};
            for (int i = 0; i < all.length; i++) {
                LinearLayout.LayoutParams lp = IosKit.weight(1);
                if (i > 0) lp.setMarginStart(k.dp(8));
                actions.addView(all[i], lp);
            }
            primary.setOnClickListener(v -> {
                int state = SurfaceModel.bundleState(a.status, bundle, launchingBundle);
                if (state == SurfaceModel.STATE_LAUNCHING) a.selectTab(TAB_STATUS);
                else if (state == SurfaceModel.STATE_RUNNING) a.showViewerNow();
                else if (a.status.guestConnected()) a.showViewerNow(); // never a second guest
                else if (builtInIndex >= 0) {
                    if (launchingBundle == null && !a.status.bool("launcher.launching") && allowLaunchTap())
                        a.launchApp(builtInIndex);
                } else {
                    launchBundle(bundle);
                }
            });
            storage.setOnClickListener(v -> {
                if (builtInIndex >= 0) openStorageSheet(builtInIndex);
                else openBundleStorageSheet(bundle);
            });
            stop.setOnClickListener(v -> a.confirmStop());
            storage.setContentDescription(initialName + " storage");
            stop.setContentDescription("Stop " + initialName);
            card.addView(actions);
        }

        void bind(Status s, String busyReason, boolean canStop) {
            if (builtInIndex < 0 && !bundleDetails.containsKey(bundle)) requestBundleDetails(bundle);
            SurfaceModel.BundleDetails info = builtInIndex < 0 ? bundleDetails.get(bundle) : null;
            String name = SurfaceModel.displayNameForBundle(bundle, bundleDetails);
            setTextIfChanged(titleView, name);
            int st = SurfaceModel.bundleState(s, bundle, launchingBundle);
            if (st != lastState) {
                lastState = st;
                int color = st == SurfaceModel.STATE_RUNNING ? k.p.green
                        : st == SurfaceModel.STATE_LAUNCHING || st == SurfaceModel.STATE_STOPPING ? k.p.orange
                        : st == SurfaceModel.STATE_MISSING ? k.p.red
                        : st == SurfaceModel.STATE_READY ? k.p.blue : k.p.gray;
                k.setPill(state, SurfaceModel.STATE_LABELS[st], color);
            }
            boolean running = st == SurfaceModel.STATE_RUNNING;
            boolean launching = st == SurfaceModel.STATE_LAUNCHING;
            String primaryLabel = running ? "Resume" : launching ? "Log"
                    : st == SurfaceModel.STATE_STOPPING ? "Stopping…" : "Launch";
            setTextIfChanged(primary, primaryLabel);
            setDescIfChanged(primary, launching ? "Open " + name + " launch log" : (running ? "Resume " : "Launch ") + name);
            boolean idle = s.bool("launcher.idle") && launchingBundle == null && !purgingBundle;
            IosKit.enable(primary, launching || running || (idle && st != SurfaceModel.STATE_MISSING && !s.guestConnected()));
            if (importer != null) {
                IosKit.enable(importer, running || (idle && s.bool("device.root") && st != SurfaceModel.STATE_MISSING));
                setDescIfChanged(importer, "Import file to " + name + " Documents");
            }
            IosKit.enable(storage, true);
            setDescIfChanged(storage, name + " storage");
            boolean force = starting(s) && (running || st == SurfaceModel.STATE_LAUNCHING);
            setTextIfChanged(stop, force ? "Force Stop" : "Stop");
            setDescIfChanged(stop, (force ? "Force Stop " : "Stop ") + name);
            boolean unknownLoader = st == SurfaceModel.STATE_BUSY && canStop && s.guestApp().isEmpty() && launchingBundle == null && !s.bool("launcher.launching");
            IosKit.enable(stop, st == SurfaceModel.STATE_RUNNING || st == SurfaceModel.STATE_LAUNCHING || unknownLoader);

            if (info != null && !info.id.isEmpty()) {
                setTextIfChanged(bundleIdView, info.id);
                bundleIdView.setVisibility(View.VISIBLE);
            } else {
                bundleIdView.setVisibility(View.GONE);
            }

            String sub;
            if (builtInIndex >= 0) {
                Map<String, Object> storageInfo = s.appStorage(key);
                if (Boolean.TRUE.equals(storageInfo.get("measured"))) {
                    sub = "Documents " + SurfaceModel.kb(num(storageInfo.get("privateKb"))) + " · Caches " +
                            SurfaceModel.kb(num(storageInfo.get("purgeableKb"))) + " · App " +
                            SurfaceModel.kb(num(storageInfo.get("bundleKb")));
                } else if (st == SurfaceModel.STATE_MISSING) {
                    sub = name + ".app is not staged in the runtime";
                } else {
                    sub = s.bool("device.probed") && !s.bool("device.root") ? "Root access needed for storage" : "Measuring storage…";
                }
            } else {
                if (info != null && info.measured()) {
                    sub = info.storage();
                } else {
                    sub = s.bool("device.probed") && !s.bool("device.root") ? "Root access needed for storage" : "Measuring storage…";
                }
            }
            setTextIfChanged(subtitle, sub);
            if (force) {
                setTextIfChanged(live, launchStage(s));
                live.setTextColor(k.p.orange);
                live.setVisibility(View.VISIBLE);
            } else if (running) {
                String line = s.guest()
                        ? SurfaceModel.frameState(s) + " · up " + SurfaceModel.duration(s.num("session.uptimeS", 0))
                        : "Running";
                setTextIfChanged(live, line);
                live.setTextColor(s.frameShown() ? k.p.green : k.p.orange);
                live.setVisibility(View.VISIBLE);
            } else if (st == SurfaceModel.STATE_LAUNCHING || st == SurfaceModel.STATE_STOPPING) {
                setTextIfChanged(live, st == SurfaceModel.STATE_STOPPING ? "Stopping…" : launchStage(s));
                live.setTextColor(k.p.orange);
                live.setVisibility(View.VISIBLE);
            } else if (st == SurfaceModel.STATE_BUSY && s.guestConnected()) {
                setTextIfChanged(live, "Guest running: " + SurfaceModel.guestLabel(s));
                live.setTextColor(k.p.secondary);
                live.setVisibility(View.VISIBLE);
            } else if (st == SurfaceModel.STATE_BUSY && !busyReason.isEmpty()) {
                setTextIfChanged(live, "Busy · " + busyReason);
                live.setTextColor(k.p.secondary);
                live.setVisibility(View.VISIBLE);
            } else if (st == SurfaceModel.STATE_STOPPED && builtInIndex >= 0) {
                setTextIfChanged(live, String.format(Locale.ROOT, "Exited %d · ran %s", s.num("lastRun.exit", -1),
                        SurfaceModel.duration(s.num("lastRun.durationS", -1))));
                live.setTextColor(k.p.secondary);
                live.setVisibility(View.VISIBLE);
            } else {
                live.setVisibility(View.GONE);
            }
            setDescIfChanged(card.getChildAt(0), name + ": " + SurfaceModel.STATE_LABELS[st] + ". " + sub +
                    (live.getVisibility() == View.VISIBLE ? ". " + live.getText() : ""));
        }
    }

    private static long num(Object o) { return o instanceof Number ? ((Number) o).longValue() : -1; }

    private View buildApps() {
        LinearLayout c = column();
        TextView title = k.largeTitle("ioswine");
        c.addView(title);

        LinearLayout capsule = k.card();
        LinearLayout cap = k.row();
        cap.setPadding(k.dp(14), k.dp(11), k.dp(14), k.dp(11));
        capsuleGlyph = new IosKit.Glyph(IosKit.Glyph.BOLT, k.p.green);
        View glyph = new View(a);
        glyph.setBackground(capsuleGlyph);
        cap.addView(glyph, new LinearLayout.LayoutParams(k.dp(22), k.dp(22)));
        LinearLayout capTexts = new LinearLayout(a);
        capTexts.setOrientation(LinearLayout.VERTICAL);
        capTexts.setPadding(k.dp(10), 0, 0, 0);
        capsuleTitle = k.text("Presenter starting", 15, W_SEMIBOLD, k.p.label);
        capsuleDetail = k.numbers("", 12, W_REGULAR, k.p.secondary);
        capsuleDetail.setPadding(0, k.dp(3), 0, 0);
        capTexts.addView(capsuleTitle);
        capTexts.addView(capsuleDetail);
        cap.addView(capTexts, IosKit.weight(1));
        cap.addView(k.glyphView(IosKit.Glyph.CHEVRON, k.p.tertiary, 14));
        k.tappable(cap, v -> a.selectTab(TAB_STATUS));
        capsule.addView(cap);
        c.addView(capsule);

        bannerCard = k.card();
        LinearLayout b = k.row();
        b.addView(k.glyphView(IosKit.Glyph.INFO, k.p.blue, 18));
        banner = k.text("", 14, W_REGULAR, k.p.label);
        banner.setPadding(k.dp(10), 0, 0, 0);
        b.addView(banner, IosKit.weight(1));
        bannerStop = k.button("Force Stop", IosKit.BTN_DESTRUCTIVE, 0);
        bannerStop.setContentDescription("Force Stop launch");
        bannerStop.setOnClickListener(v -> a.stopGuest());
        b.addView(bannerStop, wrap());
        banner.setOnClickListener(v -> a.selectTab(TAB_STATUS));
        bannerCard.addView(b);
        LinearLayout.LayoutParams bl = (LinearLayout.LayoutParams) bannerCard.getLayoutParams();
        bl.topMargin = k.dp(12);
        bannerCard.setVisibility(View.GONE);
        c.addView(bannerCard);

        appsHeader = k.sectionHeader("Installed Apps");
        c.addView(appsHeader);
        busyBannerSlot = new LinearLayout(a);
        busyBannerSlot.setOrientation(LinearLayout.VERTICAL);
        c.addView(busyBannerSlot);
        appsContainer = new LinearLayout(a);
        appsContainer.setOrientation(LinearLayout.VERTICAL);
        c.addView(appsContainer);
        appsOrderKey = "";
        busyBannerKey = "";
        appsFooter = k.footer("");
        appsFooter.setPadding(k.dp(36), k.dp(12), k.dp(36), 0);
        c.addView(appsFooter);
        return c;
    }

    private void bindApps(Status s, Settings settings) {
        boolean gpuSelected = !s.str("device.gpuSelected").isEmpty();
        String title, detail;
        int glyphColor;
        if (!s.valid()) {
            title = "Presenter starting";
            detail = "";
            glyphColor = k.p.gray;
        } else if (s.guestConnected()) {
            title = s.gpuLive() ? "GPU Turnip · " + (s.num("scanout.credits", 1) == 2 ? "2-Credit" : "1-Credit")
                    : s.gpuSession() ? "GPU requested" : "CPU Classic";
            int app = SurfaceModel.appIndex(s.guestApp());
            String guestTitle;
            if (app >= 0) {
                guestTitle = SurfaceModel.APP_NAMES[app] + (s.frameShown() ? " running" : "");
            } else if (launchingBundle != null) {
                String bn = SurfaceModel.displayNameForBundle(launchingBundle, bundleDetails);
                guestTitle = bn + (s.frameShown() ? " running" : "");
            } else {
                guestTitle = "unknown guest";
            }
            title += " · " + guestTitle;
            glyphColor = s.frameShown() ? k.p.green : k.p.orange;
            detail = indicators(s);
        } else {
            if (settings.gpu() && s.bool("build.scanout")) {
                title = gpuSelected ? "GPU Turnip · " + (settings.credits(s.bool("build.twoCredits")) == 2 ? "2-Credit" : "1-Credit")
                        : "CPU Classic · no GPU candidate selected";
                glyphColor = gpuSelected ? k.p.blue : k.p.orange;
            } else {
                title = "CPU Classic";
                glyphColor = k.p.blue;
            }
            detail = indicators(s);
        }
        setTextIfChanged(capsuleTitle, title);
        if (!detail.equals(lastCapsuleDetail) || lastCapsuleDark != k.p.dark) {
            lastCapsuleDetail = detail;
            lastCapsuleDark = k.p.dark;
            capsuleDetail.setText(dots(detail));
        }
        capsuleGlyph.setColor(glyphColor);
        setDescIfChanged((View) capsuleTitle.getParent().getParent(), "Runtime: " + title + ". " + detail +
                ". Opens the Status tab");

        boolean starting = starting(s);
        String msg = starting ? launchStage(s) : failure(s);
        if (s.str("launcher.status").startsWith("Session cleanup failed")) msg = s.str("launcher.status");
        if (msg.isEmpty() || s.bool("launcher.stopping")) msg = s.str("launcher.status");
        bannerStop.setVisibility(starting ? View.VISIBLE : View.GONE);
        IosKit.enable(bannerStop, !s.bool("launcher.stopping"));
        bannerCard.setVisibility(msg.isEmpty() ? View.GONE : View.VISIBLE);
        setTextIfChanged(banner, msg);
        setDescIfChanged(bannerCard, "Status message: " + msg);

        if (s.bool("device.root")) a.icons.retry();

        List<String> ordered = SurfaceModel.sortedApps(s, launchingBundle, bundleDetails);
        setTextIfChanged(appsHeader, ("Installed Apps (" + ordered.size() + ")").toUpperCase(Locale.ROOT));

        boolean available = s.bool("launcher.idle") && !s.guestConnected() && launchingBundle == null && !purgingBundle;
        boolean canStop = starting || s.guestConnected() || s.sessionProcess();
        boolean stopping = s.bool("launcher.stopping");
        boolean guestConnected = s.guestConnected();
        String busyReason = available ? "" : (purgingBundle ? "Clearing caches…" : SurfaceModel.stagedBusyReason(s, launchingBundle));
        String bKey = available + ":" + canStop + ":" + starting + ":" + stopping + ":" + guestConnected + ":" + busyReason;
        if (!bKey.equals(busyBannerKey)) {
            busyBannerKey = bKey;
            busyBannerSlot.removeAllViews();
            if (!available && !starting && !busyReason.isEmpty()) {
                busyBannerSlot.addView(appsBusyBanner(busyReason, canStop, stopping, guestConnected));
            }
        }

        String orderKey = String.join("/", ordered);
        if (!orderKey.equals(appsOrderKey)) {
            appsOrderKey = orderKey;
            appsContainer.removeAllViews();
            Map<String, AppCard> nextMap = new LinkedHashMap<>();
            for (int i = 0; i < ordered.size(); i++) {
                String bundle = ordered.get(i);
                AppCard c = cardMap.get(bundle);
                if (c == null) c = new AppCard(bundle);
                nextMap.put(bundle, c);
                LinearLayout.LayoutParams lp = (LinearLayout.LayoutParams) c.card.getLayoutParams();
                lp.topMargin = i > 0 ? k.dp(12) : 0;
                appsContainer.addView(c.card);
            }
            cardMap.clear();
            cardMap.putAll(nextMap);
        }
        for (String bundle : ordered) {
            AppCard c = cardMap.get(bundle);
            if (c != null) c.bind(s, busyReason, canStop);
        }

        StringBuilder f = new StringBuilder();
        if (s.bool("device.probed")) {
            f.append("SELinux ").append(s.str("device.selinux"));
            f.append(" · ").append(s.bool("device.root") ? "root" : "no root");
            if (s.num("device.dataAvailKb", -1) >= 0) f.append(" · /data ").append(SurfaceModel.kb(s.num("device.dataAvailKb", -1))).append(" free");
            if (s.num("storage.sharedKb", -1) >= 0) f.append(" · shared runtime ").append(SurfaceModel.kb(s.num("storage.sharedKb", -1)));
        } else {
            f.append("Checking root, SELinux and staged runtime…");
        }
        setTextIfChanged(appsFooter, f);
    }

    private View appsBusyBanner(String busyReason, boolean canStop, boolean stopping, boolean guestConnected) {
        LinearLayout card = k.card();
        LinearLayout.LayoutParams clp = (LinearLayout.LayoutParams) card.getLayoutParams();
        clp.bottomMargin = k.dp(12);
        LinearLayout row = k.row();
        row.setPadding(k.dp(14), k.dp(10), k.dp(14), k.dp(10));
        row.addView(k.glyphView(IosKit.Glyph.INFO, k.p.orange, 18));
        TextView msg = k.text("Busy · " + busyReason, 13, W_MEDIUM, k.p.label);
        msg.setPadding(k.dp(10), 0, k.dp(8), 0);
        row.addView(msg, IosKit.weight(1));
        if (canStop && !stopping) {
            if (guestConnected) {
                TextView ret = k.button("Return", IosKit.BTN_TINTED, 0);
                ret.setContentDescription("Return to running guest");
                ret.setOnClickListener(v -> a.returnToViewer());
                row.addView(ret, wrap());
            }
            TextView stopBtn = k.button("Stop", IosKit.BTN_DESTRUCTIVE, IosKit.Glyph.STOP);
            stopBtn.setContentDescription("Stop running guest");
            stopBtn.setOnClickListener(v -> a.confirmStop());
            LinearLayout.LayoutParams slp = wrap();
            if (guestConnected) slp.setMarginStart(k.dp(6));
            row.addView(stopBtn, slp);
        }
        card.addView(row);
        card.setContentDescription("Apps busy: " + busyReason);
        return card;
    }

    private static String output(Process process) throws IOException {
        return output(process, false);
    }

    private static String output(Process process, boolean keepTail) throws IOException {
        byte[] bytes = new byte[4096];
        int used = 0;
        try (InputStream stream = process.getInputStream()) {
            byte[] chunk = new byte[512];
            int n;
            while ((n = stream.read(chunk)) != -1) {
                if (keepTail && used + n > bytes.length) {
                    int drop = used + n - bytes.length;
                    System.arraycopy(bytes, drop, bytes, 0, used - drop);
                    used -= drop;
                }
                int count = Math.min(n, bytes.length - used);
                System.arraycopy(chunk, 0, bytes, used, count);
                used += count;
            }
        }
        return new String(bytes, 0, used, StandardCharsets.UTF_8).trim();
    }

    private void requestBundleDetails(String bundle) {
        SurfaceModel.BundleDetails pending = new SurfaceModel.BundleDetails(bundle, "");
        bundleDetails.put(bundle, pending);
        String nativeLibDir = a.getApplicationInfo().nativeLibraryDir;
        if (nativeLibDir == null || nativeLibDir.contains("'")) return;
        DETAILS.execute(() -> {
            File helper = new File(nativeLibDir, "libioswine-storage.so");
            if (!helper.canExecute() || helper.getPath().contains("'")) return;
            try {
                Process p = new ProcessBuilder("/system/bin/timeout", "6", "su", "-c",
                        "exec '" + helper + "' " + bundle).redirectErrorStream(true).start();
                String text = output(p);
                p.waitFor();
                a.runOnUiThread(() -> {
                    if (a.isDestroyed() || text.isEmpty() || bundleDetails.get(bundle) != pending) return;
                    bundleDetails.put(bundle, new SurfaceModel.BundleDetails(bundle, text));
                    if (!viewerShown && tab == TAB_APPS) bindApps(a.status, a.settings);
                    if (sheetBinder != null) sheetBinder.run();
                });
            } catch (IOException ignored) { /* retain the bundle stem */ }
            catch (InterruptedException e) { Thread.currentThread().interrupt(); }
        });
    }

    private void launchBundle(String bundle) { launchBundle(bundle, a.settings, true); }

    /** The automation API's path into the Launch tile's bundle launch. */
    boolean automationLaunchBundle(String bundle, Settings settings) { return launchBundle(bundle, settings, false); }

    static boolean purging() { return purgingBundle; }
    static String launchingBundle() { return launchingBundle; }

    private boolean launchBundle(String bundle, Settings settings, boolean tap) {
        if (launchingBundle != null || purgingBundle || !a.status.bool("launcher.idle") || a.status.guestConnected() ||
                !SurfaceModel.otherBundles(a.status).contains(bundle) || (tap && !allowLaunchTap())) return false;
        String command = SurfaceModel.bundleLaunchCommand(bundle, settings, a.status.bool("build.twoCredits"), a.gpuCandidate());
        try {
            ParcelFileDescriptor[] pipe = ParcelFileDescriptor.createPipe();
            bundleGate = pipe[1];
            pipe[0].close();
            long inode = android.system.Os.fstat(bundleGate.getFileDescriptor()).st_ino;
            command = "[ \"$(readlink /proc/" + android.os.Process.myPid() + "/fd/" + bundleGate.getFd() +
                    ")\" = 'pipe:[" + inode + "]' ] || exit 143; " + command;
        } catch (IOException | android.system.ErrnoException e) {
            closeBundleGate();
            bundleFailure = "Cannot start " + bundle + ": " + e.getMessage();
            bindApps(a.status, a.settings);
            return false;
        }
        launchingBundle = bundle;
        stopRequestedForBundle = false;
        bundleFailure = "";
        nativeFailureAtBundleStart = a.status.str("launcher.failure");
        bundleStartMs = android.os.SystemClock.elapsedRealtime();
        bundleEpoch = System.currentTimeMillis() / 1000;
        bindApps(a.status, a.settings);
        runBundle(command, bundle);
        return true;
    }

    private static void runBundle(String command, String bundle) {
        new Thread(() -> {
            String error = "";
            int exit = -1;
            try {
                if (!stopRequestedForBundle) {
                    Process p = PresenterActivity.startBundleProcess(command);
                    activeBundleProcess.set(p);
                    if (stopRequestedForBundle) p.destroy(); // stop raced ProcessBuilder.start()
                    error = output(p, true);
                    exit = p.waitFor();
                }
            } catch (IOException e) { error = e.toString(); }
            catch (InterruptedException e) { Thread.currentThread().interrupt(); }
            finally {
                Process p = activeBundleProcess.getAndSet(null);
                if (p != null && p.isAlive()) p.destroy();
            }
            int rc = exit;
            String result = error;
            new Handler(Looper.getMainLooper()).post(() -> {
                SurfaceUi ui = liveUi.get();
                if (rc != 0 && !stopRequestedForBundle) {
                    long elapsed = (android.os.SystemClock.elapsedRealtime() - bundleStartMs) / 1000;
                    bundleFailure = SurfaceModel.bundleStem(bundle) + ": " + SurfaceModel.launchFailure(rc, elapsed, result,
                            ui == null ? "" : ui.currentLog(ui.a.status));
                }
                closeBundleGate();
                launchingBundle = null;
                stopRequestedForBundle = false;
                if (ui == null || ui.a.isDestroyed()) return;
                ui.bundleDetails.remove(bundle);
                ui.a.refreshDevice(0);
                ui.bind(ui.a.status, ui.a.settings);
            });
        }, "ioswine-bundle-launch").start();
    }

    private void confirmPurgeBundle(String bundle, String displayName) {
        k.alert(a, "Clear " + displayName + " Caches?",
                "Removes Library/Caches and tmp. Documents and preferences stay.",
                new String[]{"Cancel", "Clear"}, 1, i -> {
                    if (i == 1) purgeBundle(bundle, displayName);
                });
    }

    private void purgeBundle(String bundle, String displayName) {
        if (purgingBundle || launchingBundle != null || !a.status.bool("launcher.idle") || !a.status.bool("device.root")) {
            Toast.makeText(a, "Stop the guest and wait for the device check.", Toast.LENGTH_LONG).show();
            return;
        }
        String nativeLibDir = a.getApplicationInfo().nativeLibraryDir;
        if (nativeLibDir == null || nativeLibDir.contains("'")) return;
        File helper = new File(nativeLibDir, "libioswine-storage.so");
        if (!helper.canExecute() || helper.getPath().contains("'")) {
            Toast.makeText(a, "Storage helper unavailable.", Toast.LENGTH_LONG).show();
            return;
        }
        String cmd = SurfaceModel.bundlePurgeCommand(helper.getPath(), bundle);
        purgingBundle = true;
        if (sheetBinder != null) sheetBinder.run();
        if (!viewerShown && tab == TAB_APPS) bindApps(a.status, a.settings);
        DETAILS.execute(() -> {
            long freedKb = -1;
            boolean ok = false;
            try {
                Process p = new ProcessBuilder("/system/bin/timeout", "25", "su", "-c", cmd)
                        .redirectErrorStream(true).start();
                String text = output(p);
                int rc = p.waitFor();
                ok = rc == 0;
                freedKb = SurfaceModel.parsePurgedKb(text);
            } catch (IOException ignored) { /* reported below */ }
            catch (InterruptedException e) { Thread.currentThread().interrupt(); }
            boolean success = ok;
            long freed = freedKb;
            new Handler(Looper.getMainLooper()).post(() -> {
                purgingBundle = false;
                SurfaceUi ui = liveUi.get();
                if (ui == null || ui.a.isDestroyed()) return;
                String toastMsg = !success ? "Could not clear " + displayName + " caches."
                        : freed > 0 ? "Cleared " + SurfaceModel.kb(freed) + " from " + displayName + " caches."
                        : displayName + " caches are already empty.";
                Toast.makeText(ui.a, toastMsg, Toast.LENGTH_LONG).show();
                ui.bundleDetails.remove(bundle);
                ui.requestBundleDetails(bundle);
                if (!ui.viewerShown && ui.tab == TAB_APPS) ui.bindApps(ui.a.status, ui.a.settings);
                if (ui.sheetBinder != null) ui.sheetBinder.run();
            });
        });
    }

    /** Colors the indicator dots: ● live, ○ idle, × unavailable. */
    private CharSequence dots(String detail) {
        android.text.SpannableStringBuilder b = new android.text.SpannableStringBuilder(detail);
        for (int i = 0; i < detail.length(); i++) {
            char c = detail.charAt(i);
            int color = c == '●' ? k.p.green : c == '○' ? k.p.tertiary : c == '×' ? k.p.red : 0;
            if (color != 0) b.setSpan(new android.text.style.ForegroundColorSpan(color), i, i + 1, 0);
        }
        return b;
    }

    private String indicators(Status s) {
        StringBuilder b = new StringBuilder();
        b.append("ISWS ").append(s.guest() ? "●" : s.bool("presenter.listening") ? "○" : "×");
        if (s.bool("build.scanout")) b.append("  IWC1 ").append(s.bool("scanout.active") ? "●" : "○");
        b.append("  SAF ●");
        b.append("  Safari ").append("open".equals(s.str("bridges.safari")) ? "●" : "○");
        b.append("  trustd ").append(s.bool("lastRun.trustdActive") && s.guest() ? "●" : "○");
        return b.toString();
    }

    // ---------------- Status ----------------

    private View buildStatus() {
        LinearLayout c = column();
        c.addView(k.largeTitle("Status"));
        c.addView(k.sectionHeader("Graphics & Pacing"));
        LinearLayout g = k.card();
        rBackend = k.new ValueRow("Backend");
        rScanout = k.new ValueRow("AHB Scanout");
        rCredits = k.new ValueRow("Credits");
        rBuffer = k.new ValueRow("AHB Buffer");
        rDisplay = k.new ValueRow("Display");
        rFps = k.new ValueRow("Live FPS");
        rTimeline = k.new ValueRow("FrameTimeline").stacked();
        rViewport = k.new ValueRow("Viewport");
        k.addRows(g, 16, rBackend.view, rScanout.view, rCredits.view, rBuffer.view, rDisplay.view, rFps.view,
                rTimeline.view, rViewport.view);
        c.addView(g);

        c.addView(k.sectionHeader("Guest & Bridges"));
        LinearLayout b = k.card();
        rApp = k.new ValueRow("Active App").stacked();
        rIsws = k.new ValueRow("ISWS v1");
        rSaf = k.new ValueRow("SAF Document Picker");
        rSafari = k.new ValueRow("Safari Custom Tabs");
        rTrust = k.new ValueRow("trustd HTTPS");
        rGles = k.new ValueRow("GLES2 Video Plugin");
        rAudio = k.new ValueRow("Audio Bridge");
        rClip = k.new ValueRow("Clipboard Sync");
        rCandidate = k.new ValueRow("Runtime Candidate").stacked();
        rLastLaunch = k.new ValueRow("Last Launch").stacked();
        rDevice = k.new ValueRow("Device").stacked();
        k.addRows(b, 16, rApp.view, rIsws.view, rSaf.view, rSafari.view, rTrust.view, rGles.view, rAudio.view,
                rClip.view, rCandidate.view, rLastLaunch.view, rDevice.view);
        statusStop = k.button("Force Stop session", IosKit.BTN_DESTRUCTIVE, 0);
        statusStop.setContentDescription("Force Stop ioswine session");
        statusStop.setOnClickListener(v -> a.confirmStop());
        b.addView(statusStop);
        c.addView(b);

        c.addView(k.sectionHeader("Live Logs"));
        LinearLayout l = k.card();
        LinearLayout filterRow = k.row();
        logFilter = new IosKit.Segmented(a, k, "Log filter", SurfaceModel.LOG_FILTERS, SurfaceModel.LOG_ALL,
                (sg, i) -> renderLog());
        filterRow.addView(logFilter, new LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.WRAP_CONTENT));
        l.addView(filterRow);
        l.addView(k.hairline(0));
        logText = k.text("", 11, W_REGULAR, k.p.label);
        logText.setTypeface(Typeface.MONOSPACE);
        logText.setTextIsSelectable(false);
        logText.setPadding(k.dp(12), k.dp(10), k.dp(12), k.dp(10));
        logText.setHorizontallyScrolling(true);
        logText.setMovementMethod(new ScrollingMovementMethod());
        logText.setOnTouchListener((v, e) -> {
            v.getParent().requestDisallowInterceptTouchEvent(e.getActionMasked() != MotionEvent.ACTION_UP &&
                    e.getActionMasked() != MotionEvent.ACTION_CANCEL);
            return false;
        });
        logText.setContentDescription("Log tail");
        l.addView(logText, new LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, k.dp(300)));
        l.addView(k.hairline(0));
        LinearLayout actions = new LinearLayout(a);
        actions.setPadding(k.dp(12), k.dp(10), k.dp(12), k.dp(12));
        TextView copy = k.button("Copy", IosKit.BTN_TINTED, IosKit.Glyph.COPY);
        copy.setContentDescription("Copy visible log lines");
        copy.setOnClickListener(v -> a.copyText("ioswine log", logText.getText().toString()));
        TextView refresh = k.button("Refresh", IosKit.BTN_TINTED, IosKit.Glyph.REFRESH);
        refresh.setContentDescription("Refresh status and logs");
        refresh.setOnClickListener(v -> {
            bundleDetails.clear();
            appsOrderKey = "";
            busyBannerKey = "";
            a.refreshDevice(0);
        });
        actions.addView(copy, IosKit.weight(1));
        LinearLayout.LayoutParams rp = IosKit.weight(1);
        rp.setMarginStart(k.dp(8));
        actions.addView(refresh, rp);
        l.addView(actions);
        c.addView(l);
        c.addView(k.footer("Tail of /data/local/tmp/ioswine/last-run.log (guest, GPU helper and trustd output). "
                + "The presenter never logs clipboard text or typed input."));
        return c;
    }

    private void bindStatus(Status s, Settings settings) {
        boolean scanoutBuild = s.bool("build.scanout");
        boolean active = s.bool("scanout.active");
        rBackend.set(SurfaceModel.backend(s), s.guestConnected() ? (s.frameShown() ? "Live" : "Waiting") : null,
                s.frameShown() ? k.p.green : k.p.orange);
        if (!scanoutBuild) {
            rScanout.set("Not in this APK (CPU presenter build)", "Off", k.p.gray);
        } else if (active) {
            rScanout.set("Active · IWC1 " + SurfaceModel.shortHex(s.str("scanout.generation")), "Active", k.p.green);
        } else {
            rScanout.set(s.guest() && !s.bool("presenter.viewerVisible") ? "Standby (viewer covered)"
                    : s.bool("scanout.listening") ? "Listening on @ioswine-scanout" : "Unavailable",
                    s.bool("scanout.listening") ? "Ready" : "Off", s.bool("scanout.listening") ? k.p.blue : k.p.gray);
        }
        long credits = s.num("scanout.credits", 0);
        rCredits.set(active ? SurfaceModel.credits(credits) : "Next launch: " +
                SurfaceModel.credits(settings.credits(s.bool("build.twoCredits"))));
        long w = s.num("scanout.ahbW", 0);
        rBuffer.set(w > 0 ? String.format(Locale.ROOT, "%d×%d · stride %d", w, s.num("scanout.ahbH", 0),
                s.num("scanout.ahbStride", 0)) : "—");
        rDisplay.set(a.displaySummary());
        double fps = s.fps();
        rFps.set(String.format(Locale.ROOT, "%.1f fps · %s frames", fps,
                SurfaceModel.count(active ? s.num("scanout.submitted", 0) : s.num("session.frames", 0))),
                s.guest() ? (fps >= 0.5 ? "Live" : "Idle") : null, fps >= 0.5 ? k.p.green : k.p.gray);
        if (s.bool("scanout.timing.build")) {
            rTimeline.set(String.format(Locale.ROOT, "tagged %s · inflight %s · prefetched %s · late %s",
                    SurfaceModel.count(s.num("scanout.timing.tagged", 0)), SurfaceModel.count(s.num("scanout.timing.inflight", 0)),
                    SurfaceModel.count(s.num("scanout.timing.prefetched", 0)), SurfaceModel.count(s.num("scanout.timing.late", 0))),
                    a.timingEnabled() ? "On" : "Off", a.timingEnabled() ? k.p.green : k.p.gray);
        } else {
            rTimeline.set("Not in this APK", "Off", k.p.gray);
        }
        if (s.bool("presenter.mapping.valid")) {
            rViewport.set(String.format(Locale.ROOT, "%d×%d @ %.2f× in %d×%d", s.num("presenter.mapping.w", 0),
                    s.num("presenter.mapping.h", 0), s.dbl("presenter.mapping.scale"), s.num("presenter.window.w", 0),
                    s.num("presenter.window.h", 0)));
        } else {
            rViewport.set(s.num("presenter.window.w", 0) > 0 ? String.format(Locale.ROOT, "%d×%d surface, no guest",
                    s.num("presenter.window.w", 0), s.num("presenter.window.h", 0)) : "No surface");
        }

        if (starting(s)) {
            rApp.set(launchStage(s), "Launching", k.p.orange);
        } else if (s.guestConnected()) {
            rApp.set(String.format(Locale.ROOT, "%s · %d×%d · up %s", SurfaceModel.guestLabel(s),
                    s.num("session.clientW", 0), s.num("session.clientH", 0),
                    SurfaceModel.duration(s.num("session.uptimeS", 0))), "Running", k.p.green);
        } else if (!failure(s).isEmpty()) {
            rApp.set(failure(s), "Failed", k.p.red);
        } else {
            rApp.set("None", null, 0);
        }
        rIsws.set("@ioswine-surface",
                s.guest() ? "Connected" : s.bool("presenter.listening") ? "Listening" : "Off",
                s.guest() ? k.p.green : s.bool("presenter.listening") ? k.p.blue : k.p.red);
        String dp = s.str("bridges.docPicker");
        rSaf.set("guest-picking".equals(dp) ? "Guest picker open" : "importing".equals(dp) ? "Copying" : "Inbox & Documents",
                "ready".equals(dp) ? "Ready" : "Busy", "ready".equals(dp) ? k.p.blue : k.p.orange);
        boolean safariOpen = "open".equals(s.str("bridges.safari"));
        rSafari.set(safariOpen ? "Custom Tab open" : "Custom Tabs",
                safariOpen ? "Open" : "Ready", safariOpen ? k.p.green : k.p.blue);
        boolean launchKnown = s.bool("launch.known");
        boolean trustReq = launchKnown ? s.bool("launch.trustd") : settings.trustd;
        boolean trustActive = s.bool("lastRun.trustdActive") && (s.guest() || s.bool("launcher.launching"));
        rTrust.set(trustActive ? "Broker active" : trustReq ? "IOSWINE_TRUSTD=1" : "",
                trustActive ? "Active" : trustReq ? "Requested" : "Off",
                trustActive ? k.p.green : trustReq ? k.p.orange : k.p.gray);
        // Yattee playback runs the GLES2 engine and the AAudio helper together.
        boolean playReq = (launchKnown ? s.bool("launch.yatteePlayback") : settings.playback) &&
                ("yattee".equals(s.guestApp()) || !s.guest());
        boolean live = s.guest() && "yattee".equals(s.guestApp());
        boolean ready = s.bool("lastRun.playbackReady"), failed = s.bool("lastRun.playbackFailed");
        String playValue = !playReq ? "" : failed ? "Helper failed, see logs" : ready && live ? "Helper ready" : "Next Yattee launch";
        String playPill = !playReq ? "Off" : failed ? "Failed" : ready && live ? "Active" : "Requested";
        int playColor = !playReq ? k.p.gray : failed ? k.p.red : ready && live ? k.p.green : k.p.orange;
        rGles.set(playValue.isEmpty() ? "" : "IOSwineGLEngine · " + playValue, playPill, playColor);
        rAudio.set(playValue.isEmpty() ? "" : "AURemoteIO → AAudio · " + playValue, playPill, playColor);
        boolean clip = a.clipboardRunning();
        boolean clipReq = settings.clipboard && (s.guest() ? s.bool("launch.clipboard") : settings.effectiveClipboard(a.gpuCandidate()));
        if (clip) {
            boolean clipboardReady = s.bool("bridges.clipboardEligible") && s.bool("lastRun.clipboardReady");
            rClip.set("@ioswine-clipboard", clipboardReady ? "Guest ready" : "Listening", k.p.green);
        } else if (clipReq && s.bool("bridges.clipboardEligible")) {
            rClip.set("Android socket unavailable", "Unavailable", k.p.red);
        } else {
            rClip.set(clipReq ? "Waiting for verified guest" : "", clipReq ? "Requested" : "Off", clipReq ? k.p.orange : k.p.gray);
        }
        String cand = s.str("device.gpuSelected");
        rCandidate.set(cand.isEmpty() ? "Classic runtime, no GPU candidate selected" : "classic-gpu/" + cand,
                cand.isEmpty() ? "Classic" : "Selected", cand.isEmpty() ? k.p.gray : k.p.blue);
        String settingsLine = s.str("lastRun.settings");
        rLastLaunch.set(settingsLine.isEmpty() ? (s.bool("lastRun.known") ? "exit " + s.num("lastRun.exit", -1) : "—")
                : settingsLine);
        String device = s.bool("device.probed") ? String.format(Locale.ROOT, "SELinux %s · %s · loader %s",
                s.str("device.selinux"), s.bool("device.root") ? "root" : "no root",
                s.bool("device.loaderRunning") ? "PID " + s.num("device.loaderPid", 0) : "stopped") : "Probing…";
        if (starting(s)) device += "\nlaunch.sh " + (s.bool("device.launchShRunning") ? "PID " + s.num("device.launchShPid", 0) : "pending") +
                " · GPU helper " + (s.bool("device.metalHelperRunning") ? "running" : "off") +
                " · trustd " + (s.bool("device.trustdRunning") ? "PID " + s.num("device.trustdPid", 0) : "off");
        rDevice.set(device);
        IosKit.enable(statusStop, !s.bool("launcher.stopping"));
    }

    void bindLog(String tail, long epoch) {
        logEpoch = epoch;
        String next = tail == null ? "" : tail;
        if (next.equals(logTail) && logText != null && logText.length() > 0) return;
        logTail = next;
        renderLog();
    }

    private void renderLog() {
        if (logText == null) return;
        List<String> lines = SurfaceModel.filterLog(logTail, logFilter.selected());
        String text = lines.isEmpty() ? "(no matching lines)" : String.join("\n", lines);
        if (!text.contentEquals(logText.getText())) {
            logText.setText(text);
            logText.post(() -> {
                if (logText.getLayout() == null) return;
                int scroll = logText.getLayout().getHeight() - logText.getHeight() + logText.getPaddingTop() +
                        logText.getPaddingBottom();
                logText.scrollTo(0, Math.max(0, scroll));
            });
        }
        logText.setContentDescription("Log tail, " + SurfaceModel.LOG_FILTERS[logFilter.selected()] + " filter, " +
                lines.size() + " lines");
    }

    // ---------------- Settings ----------------

    private View buildSettings() {
        LinearLayout c = column();
        c.addView(k.largeTitle("Settings"));

        c.addView(k.sectionHeader("Renderer Mode"));
        LinearLayout rc = k.card();
        LinearLayout rr = k.row();
        sRenderer = new IosKit.Segmented(a, k, "Renderer Mode", new String[]{"GPU Classic", "CPU Classic"},
                a.settings.renderer, (sg, i) -> a.editSettings(st -> st.renderer = i));
        rr.addView(sRenderer, new LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT));
        rc.addView(rr);
        c.addView(rc);
        rendererFooter = k.footer("");
        c.addView(rendererFooter);

        c.addView(k.sectionHeader("Guest Resolution"));
        LinearLayout sc = k.card();
        LinearLayout sr = k.row();
        sScreen = new IosKit.Segmented(a, k, "Guest Resolution", new String[]{"1080×2400 @3x", "1440×3200 @4x"},
                a.settings.screen == Settings.SCREEN_1080 ? 0 : 1,
                (sg, i) -> a.editSettings(st -> st.screen = i == 0 ? Settings.SCREEN_1080 : Settings.SCREEN_1440));
        sr.addView(sScreen, new LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT));
        sc.addView(sr);
        c.addView(sc);
        c.addView(k.footer("IOSWINE_SCREEN for the guest. 1440×3200 @4x matches this phone; 1080×2400 @3x renders fewer pixels."));

        c.addView(k.sectionHeader("GPU Pipeline"));
        LinearLayout gp = k.card();
        sCredits = k.new SwitchRow("Two-Credit Pipelining", null, 0, "3 AHBs · IOSWINE_SCANOUT_CREDITS=2",
                (sw, on) -> a.editSettings(st -> st.twoCredits = on));
        sVote = k.new SwitchRow("60 Hz Seamless Vote", null, 0, "ioswine.scanoutVote60",
                (sw, on) -> a.editSettings(st -> st.vote60 = on));
        sTiming = k.new SwitchRow("FrameTimeline Markers", null, 0, "ioswine.scanoutTiming",
                (sw, on) -> a.editSettings(st -> st.timing = on));
        k.addRows(gp, 16, sCredits.view, sVote.view, sTiming.view);
        c.addView(gp);
        c.addView(k.footer("Two credits apply at the next GPU launch. The vote and markers apply live to the scanout layer."));

        c.addView(k.sectionHeader("Appearance"));
        LinearLayout ap = k.card();
        sGlass = k.new SwitchRow("Liquid Glass", "EXPERIMENTAL", k.p.orange, "SwiftUI/Solarium · CPU renderer only",
                (sw, on) -> a.editSettings(st -> st.liquidGlass = on));
        ap.addView(sGlass.view);
        c.addView(ap);

        c.addView(k.sectionHeader("Viewer"));
        LinearLayout vw = k.card();
        sCompact = k.new SwitchRow("Compact Live Telemetry Pill", null, 0, null,
                (sw, on) -> a.editSettings(st -> st.compactPill = on));
        sKeepOn = k.new SwitchRow("Keep Screen On", null, 0, "While a guest is in front",
                (sw, on) -> a.editSettings(st -> st.keepScreenOn = on));
        sStatusBar = k.new SwitchRow("Status Bar Always Visible", null, 0, "Android clock, battery and notifications",
                (sw, on) -> a.editSettings(st -> st.statusBar = on));
        k.addRows(vw, 16, sCompact.view, sKeepOn.view, sStatusBar.view);
        c.addView(vw);

        c.addView(k.sectionHeader("Latest Runtime Bridges"));
        LinearLayout br = k.card();
        sTrust = k.new SwitchRow("Apple trustd HTTPS", null, 0, "IOSWINE_TRUSTD", (sw, on) -> a.editSettings(st -> st.trustd = on));
        sPlayback = k.new SwitchRow("Yattee Video Playback", null, 0,
                "GLES2 video plugin + AAudio bridge · IOSWINE_YATTEE_PLAYBACK", (sw, on) -> a.editSettings(st -> st.playback = on));
        sClip = k.new SwitchRow("Clipboard Sync", "BETA", k.p.indigo, "Android clipboard ↔ guest (IWPB v1)",
                (sw, on) -> a.editSettings(st -> st.clipboard = on));
        k.addRows(br, 16, sTrust.view, sPlayback.view, sClip.view);
        c.addView(br);
        bridgesFooter = k.footer("");
        c.addView(bridgesFooter);

        c.addView(k.sectionHeader("Storage & Recovery"));
        LinearLayout rec = k.card();
        List<View> rows = new ArrayList<>();
        for (int i = 0; i < SurfaceModel.APP_NAMES.length; i++) {
            final int index = i;
            LinearLayout r = k.linkRow(SurfaceModel.APP_NAMES[i], "—", k.p.label, v -> openStorageSheet(index));
            storageValues[i] = (TextView) r.findViewWithTag("value");
            rows.add(r);
        }
        LinearLayout safe = k.actionRow("Rollback to Safe CPU Mode", k.p.blue, v -> a.confirmSafeMode());
        LinearLayout reset = k.actionRow("Reset All Settings", k.p.red, v -> a.confirmReset());
        rows.add(safe);
        rows.add(reset);
        k.addRows(rec, 16, rows.toArray(new View[0]));
        c.addView(rec);
        c.addView(k.footer("Safe CPU Mode switches to the classic CPU renderer, default resolution and no experimental "
                + "bridges. The operator's GPU candidate stays installed and selected."));

        c.addView(k.sectionHeader("About"));
        LinearLayout ab = k.card();
        version = k.new ValueRow("Version");
        IosKit.ValueRow pkg = k.new ValueRow("Package");
        pkg.set("org.ioswine.surface");
        IosKit.ValueRow proto = k.new ValueRow("Protocols");
        proto.set("ISWS v1 · IWC1 · IWPB v1");
        k.addRows(ab, 16, version.view, pkg.view, proto.view);
        c.addView(ab);
        aboutBuild = k.footer("");
        c.addView(aboutBuild);
        return c;
    }

    private void bindSettings(Status s, Settings st) {
        boolean scanoutBuild = s.bool("build.scanout");
        boolean twoBuild = s.bool("build.twoCredits");
        boolean timingBuild = s.bool("build.timing");
        if (sRenderer.selected() != st.renderer) sRenderer.select(st.renderer, false);
        int screenIndex = st.screen == Settings.SCREEN_1080 ? 0 : 1;
        if (sScreen.selected() != screenIndex) sScreen.select(screenIndex, false);
        sRenderer.setEnabled(scanoutBuild || st.renderer != Settings.RENDERER_CPU);
        String cand = s.str("device.gpuSelected");
        String rf;
        if (!scanoutBuild) rf = "This APK is the classic CPU presenter (no AHB scanout). Install the GPU beta APK for GPU Classic.";
        else if (!st.gpu()) rf = "CPU Classic draws guest frames on the CPU, even when a GPU candidate is selected.";
        else if (cand.isEmpty()) rf = "No GPU candidate is selected on this device, so launches use CPU Classic.";
        else rf = "GPU Classic uses the Vulkan Turnip helper and AHB scanout. Candidate " + SurfaceModel.shortHex(cand) + ".";
        setTextIfChanged(rendererFooter, rf);
        syncSwitch(sCredits, st.twoCredits, scanoutBuild && twoBuild && st.gpu());
        syncSwitch(sVote, st.vote60, scanoutBuild && timingBuild);
        syncSwitch(sTiming, st.timing, scanoutBuild && timingBuild);
        syncSwitch(sGlass, st.liquidGlass, !st.gpu());
        syncSwitch(sCompact, st.compactPill, true);
        syncSwitch(sKeepOn, st.keepScreenOn, true);
        syncSwitch(sStatusBar, st.statusBar, true);
        syncSwitch(sTrust, st.trustd, true);
        syncSwitch(sPlayback, st.playback, scanoutBuild && st.gpu());
        syncSwitch(sClip, st.clipboard, scanoutBuild && st.gpu() && a.gpuCandidate());
        String env = st.launchEnv(twoBuild, a.gpuCandidate());
        setTextIfChanged(bridgesFooter, "Applied at the next launch. Yattee playback needs GPU Classic and a selected candidate "
                + "that packages the GLES and AAudio helpers. Clipboard Sync needs a GPU candidate with the pasteboard runtime; "
                + "it is off on CPU Classic. launch.sh environment: " + env);
        setDescIfChanged(bridgesFooter, "Next launch environment: " + env);
        for (int i = 0; i < storageValues.length; i++) {
            Map<String, Object> info = s.appStorage(SurfaceModel.APP_KEYS[i]);
            String v = Boolean.TRUE.equals(info.get("measured"))
                    ? SurfaceModel.kb(Math.max(0, num(info.get("bundleKb"))) + Math.max(0, num(info.get("privateKb"))) +
                    Math.max(0, num(info.get("purgeableKb")))) : "—";
            if (storageValues[i] != null) {
                setTextIfChanged(storageValues[i], v);
                setDescIfChanged((View) storageValues[i].getParent(), SurfaceModel.APP_NAMES[i] + " storage: " + v);
            }
        }
        version.set(a.versionName());
        setTextIfChanged(aboutBuild, String.format(Locale.ROOT, "%s presenter · min API %d · built %s",
                scanoutBuild ? (twoBuild && timingBuild ? "GPU beta" : "GPU") : "Classic",
                s.num("build.minApi", 0), s.str("build.built")));
    }

    private static void syncSwitch(IosKit.SwitchRow row, boolean on, boolean enabled) {
        if (row.toggle.isChecked() != on) row.toggle.set(on, false);
        row.setEnabled(enabled);
    }

    // ------------------------------------------------------------------
    // Binding
    // ------------------------------------------------------------------

    void bind(Status s, Settings settings) {
        if (!starting(s)) observedLaunchMs = -1;
        else if (observedLaunchMs < 0) observedLaunchMs = android.os.SystemClock.elapsedRealtime();
        long waited = a.frameWaitMs();
        int phase = SurfaceModel.viewerPhase(s, waited);
        String text = SurfaceModel.pill(s, settings.compactPill, phase);
        if (!text.contentEquals(pill.getText())) pill.setText(text);
        pill.setContentDescription(SurfaceModel.pillDescription(s, phase) + ". Opens live status sheet");
        pillDot.setColor(phase == SurfaceModel.VIEW_NO_GUEST ? vk.p.gray : phase == SurfaceModel.VIEW_STALLED ? vk.p.red
                : phase == SurfaceModel.VIEW_WAITING ? vk.p.orange : s.fps() >= 0.5 ? vk.p.green : vk.p.teal);
        bindFrameWait(s, phase, waited, a.frameWaitContext());
        pinChrome(phase != SurfaceModel.VIEW_LIVE);
        lastStatus = s;
        placePill();
        // Per-app imports need the core's own record of which app is running.
        int app = SurfaceModel.appIndex(s.guestApp());
        IosKit.enable(importButton, app >= 0);
        importButton.setContentDescription(app >= 0 ? "Import file to " + SurfaceModel.APP_NAMES[app]
                : "Import unavailable: the running guest's app is unknown");
        surface.setContentDescription(s.guestConnected() ? "iOS guest display: " + SurfaceModel.guestLabel(s)
                : "iOS guest display, no guest");
        if (!viewerShown) {
            bindReturnBar(s);
            if (tab == TAB_APPS) bindApps(s, settings);
            else if (tab == TAB_STATUS) bindStatus(s, settings);
            else if (tab == TAB_SETTINGS) bindSettings(s, settings);
        }
        if (sheetBinder != null) sheetBinder.run();
    }

    /** Status tab rows are bound even while hidden, for an immediate first frame. */
    void bindAll(Status s, Settings settings) {
        bindReturnBar(s);
        bindApps(s, settings);
        bindStatus(s, settings);
        bindSettings(s, settings);
    }

    // ------------------------------------------------------------------
    // Sheets
    // ------------------------------------------------------------------

    boolean sheetOpen() { return sheetBinder != null; }

    private IosKit sheetKit() { return (viewerShown ? vk : k).elevated(); }

    private LinearLayout openSheet(String title, String description, Runnable onClosed) {
        closeSheet(false);
        IosKit sk = sheetKit();
        sheetLayer.removeAllViews();
        sheetLayer.setPadding(insetL, insetT, insetR, 0);
        View scrim = new View(a);
        scrim.setBackgroundColor(0x66000000);
        scrim.setAlpha(0f);
        scrim.setContentDescription("Close " + title);
        scrim.setOnClickListener(v -> closeSheet(true));
        sheetLayer.addView(scrim, new FrameLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.MATCH_PARENT));
        LinearLayout sheet = new LinearLayout(a);
        sheet.setOrientation(LinearLayout.VERTICAL);
        android.graphics.drawable.GradientDrawable bg = new android.graphics.drawable.GradientDrawable();
        bg.setColor(sk.p.dark ? 0xFF1C1C1E : 0xFFF2F2F7); // elevated grouped background
        float r = sk.dp(14);
        bg.setCornerRadii(new float[]{r, r, r, r, 0, 0, 0, 0});
        sheet.setBackground(bg);
        sheet.setClipToOutline(true);
        sheet.setClickable(true);
        sheet.setContentDescription(description);
        sheet.setPadding(0, 0, 0, insetB + sk.dp(12));
        View grabber = new View(a);
        grabber.setBackground(sk.rounded(sk.p.tertiary, 3));
        LinearLayout.LayoutParams gl = new LinearLayout.LayoutParams(sk.dp(36), sk.dp(5));
        gl.gravity = Gravity.CENTER_HORIZONTAL;
        gl.topMargin = sk.dp(6);
        sheet.addView(grabber, gl);
        LinearLayout head = new LinearLayout(a);
        head.setGravity(Gravity.CENTER_VERTICAL);
        head.setPadding(sk.dp(20), sk.dp(10), sk.dp(12), sk.dp(6));
        TextView t = sk.text(title, 20, IosKit.W_BOLD, sk.p.label);
        t.setAccessibilityHeading(true);
        head.addView(t, IosKit.weight(1));
        TextView done = sk.text("Done", 17, W_SEMIBOLD, sk.p.blue);
        done.setPadding(sk.dp(10), sk.dp(6), sk.dp(10), sk.dp(6));
        done.setClickable(true);
        done.setFocusable(true);
        done.setOnTouchListener(IosKit.PRESS);
        done.setContentDescription("Done: close " + title);
        done.setOnClickListener(v -> closeSheet(true));
        head.addView(done);
        sheet.addView(head);
        ScrollView body = new ScrollView(a);
        body.setVerticalScrollBarEnabled(false);
        LinearLayout content = new LinearLayout(a);
        content.setOrientation(LinearLayout.VERTICAL);
        body.addView(content);
        sheet.addView(body, new LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT));
        FrameLayout.LayoutParams sl = new FrameLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.WRAP_CONTENT, Gravity.BOTTOM);
        sheetLayer.addView(sheet, sl);
        sheet.post(() -> {
            int max = (int) (root.getHeight() * 0.85f);
            if (sheet.getHeight() > max) {
                body.getLayoutParams().height = max - (sheet.getHeight() - body.getHeight());
                body.requestLayout();
            }
        });
        sheetLayer.setVisibility(View.VISIBLE);
        sheet.setTranslationY(root.getHeight());
        sheet.animate().translationY(0).setDuration(300).setInterpolator(new DecelerateInterpolator(2f)).start();
        scrim.animate().alpha(1f).setDuration(250).start();
        sheetClosed = onClosed;
        return content;
    }

    boolean closeSheet(boolean animate) {
        if (sheetBinder == null) return false;
        sheetBinder = null;
        Runnable closed = sheetClosed;
        sheetClosed = null;
        if (animate && sheetLayer.getChildCount() == 2) {
            View scrim = sheetLayer.getChildAt(0), sheet = sheetLayer.getChildAt(1);
            scrim.animate().alpha(0f).setDuration(200).start();
            sheet.animate().translationY(sheet.getHeight()).setDuration(220).setListener(new AnimatorListenerAdapter() {
                @Override public void onAnimationEnd(Animator animation) {
                    if (sheetBinder == null) {
                        sheetLayer.setVisibility(View.GONE);
                        sheetLayer.removeAllViews();
                    }
                }
            }).start();
        } else {
            sheetLayer.setVisibility(View.GONE);
            sheetLayer.removeAllViews();
        }
        if (closed != null) closed.run();
        return true;
    }

    /** The viewer's live status sheet: metrics, quick toggles, Import, Logs, Stop. */
    void openQuickSheet() {
        IosKit sk = sheetKit();
        Status s0 = a.status;
        String app = s0.str("session.appName");
        LinearLayout content = openSheet(app.isEmpty() ? "Live Status" : app, "Live status sheet", null);

        LinearLayout grid = new LinearLayout(a);
        grid.setOrientation(LinearLayout.VERTICAL);
        grid.setPadding(sk.dp(16), sk.dp(4), sk.dp(16), 0);
        final TextView[] tiles = new TextView[6];
        final String[] names = {"FPS", "Frames", "Backend", "Credits", "Guest", "Display"};
        for (int r = 0; r < 3; r++) {
            LinearLayout row = new LinearLayout(a);
            row.setBaselineAligned(false);
            for (int col = 0; col < 2; col++) {
                int i = r * 2 + col;
                LinearLayout tile = new LinearLayout(a);
                tile.setOrientation(LinearLayout.VERTICAL);
                tile.setBackground(sk.rounded(sk.p.card, 12));
                tile.setPadding(sk.dp(14), sk.dp(10), sk.dp(14), sk.dp(12));
                tile.addView(sk.text(names[i].toUpperCase(Locale.ROOT), 11, W_SEMIBOLD, sk.p.secondary));
                tiles[i] = sk.numbers("—", i == 0 ? 26 : 17, i == 0 ? IosKit.W_BOLD : W_SEMIBOLD, sk.p.label);
                tiles[i].setPadding(0, sk.dp(4), 0, 0);
                tiles[i].setMaxLines(1);
                tile.addView(tiles[i]);
                tile.setFocusable(true);
                LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.MATCH_PARENT, 1);
                if (col == 1) lp.setMarginStart(sk.dp(10));
                row.addView(tile, lp);
            }
            LinearLayout.LayoutParams rp = new LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT,
                    ViewGroup.LayoutParams.WRAP_CONTENT);
            if (r > 0) rp.topMargin = sk.dp(10);
            grid.addView(row, rp);
        }
        content.addView(grid);

        content.addView(sk.sectionHeader("Quick Toggles"));
        LinearLayout toggles = sk.card();
        IosKit.SwitchRow compact = sk.new SwitchRow("Compact Pill", null, 0, null,
                (sw, on) -> a.editSettings(st -> st.compactPill = on));
        IosKit.SwitchRow keep = sk.new SwitchRow("Keep Screen On", null, 0, null,
                (sw, on) -> a.editSettings(st -> st.keepScreenOn = on));
        IosKit.SwitchRow vote = sk.new SwitchRow("60 Hz Seamless Vote", null, 0, null,
                (sw, on) -> a.editSettings(st -> st.vote60 = on));
        IosKit.SwitchRow marks = sk.new SwitchRow("FrameTimeline Markers", null, 0, null,
                (sw, on) -> a.editSettings(st -> st.timing = on));
        sk.addRows(toggles, 16, compact.view, keep.view, vote.view, marks.view);
        content.addView(toggles);

        LinearLayout actions = new LinearLayout(a);
        actions.setPadding(sk.dp(16), sk.dp(18), sk.dp(16), sk.dp(4));
        TextView imp = sk.button("Import", IosKit.BTN_TINTED, IosKit.Glyph.IMPORT);
        imp.setOnClickListener(v -> { closeSheet(true); a.importFromViewer(); });
        TextView logs = sk.button("Logs", IosKit.BTN_TINTED, IosKit.Glyph.LOGS);
        logs.setContentDescription("Open logs in the Status tab");
        logs.setOnClickListener(v -> { closeSheet(false); a.showLauncher(TAB_STATUS); });
        TextView stop = sk.button("Stop", IosKit.BTN_DESTRUCTIVE, IosKit.Glyph.STOP);
        stop.setContentDescription("Stop guest");
        stop.setOnClickListener(v -> { closeSheet(true); a.confirmStop(); });
        TextView[] all = {imp, logs, stop};
        for (int i = 0; i < all.length; i++) {
            LinearLayout.LayoutParams lp = IosKit.weight(1);
            if (i > 0) lp.setMarginStart(sk.dp(8));
            actions.addView(all[i], lp);
        }
        content.addView(actions);

        sheetBinder = () -> {
            Status s = a.status;
            Settings st = a.settings;
            boolean gpu = s.gpuLive();
            tiles[0].setText(s.guest() ? String.format(Locale.ROOT, "%.0f", s.fps()) : "—");
            tiles[1].setText(SurfaceModel.count(gpu ? s.num("scanout.submitted", 0) : s.num("session.frames", 0)));
            tiles[2].setText(s.guest() ? (gpu ? "GPU Turnip" : s.gpuSession() ? "GPU pending" : "CPU Classic") : "—");
            tiles[3].setText(gpu ? SurfaceModel.credits(s.num("scanout.credits", 0)) : "—");
            tiles[4].setText(s.guest() ? s.num("session.clientW", 0) + "×" + s.num("session.clientH", 0) : "—");
            tiles[5].setText(a.refreshRateLabel());
            for (int i = 0; i < tiles.length; i++)
                ((View) tiles[i].getParent()).setContentDescription(names[i] + ": " + tiles[i].getText());
            boolean timingBuild = s.bool("build.timing");
            syncSwitch(compact, st.compactPill, true);
            syncSwitch(keep, st.keepScreenOn, true);
            syncSwitch(vote, st.vote60, timingBuild);
            syncSwitch(marks, st.timing, timingBuild);
            IosKit.enable(imp, SurfaceModel.appIndex(s.guestApp()) >= 0);
            IosKit.enable(stop, s.guest() || s.bool("launcher.launching") || s.bool("device.loaderRunning"));
        };
        sheetBinder.run();
    }

    /** Per-app storage breakdown with cache clearing. */
    void openStorageSheet(int index) {
        IosKit sk = sheetKit();
        String name = SurfaceModel.APP_NAMES[index];
        String key = SurfaceModel.APP_KEYS[index];
        LinearLayout content = openSheet(name + " Storage", name + " storage sheet", null);
        LinearLayout card = sk.card();
        IosKit.ValueRow bundle = sk.new ValueRow("App Bundle");
        IosKit.ValueRow docs = sk.new ValueRow("Documents & Data");
        IosKit.ValueRow caches = sk.new ValueRow("Caches & Temporary");
        IosKit.ValueRow shared = sk.new ValueRow("Shared Runtime");
        sk.addRows(card, 16, bundle.view, docs.view, caches.view, shared.view);
        content.addView(card);
        content.addView(sk.footer("Measured by libioswine-storage.so in /data/local/tmp/ioswine. Shared runtime "
                + "(dyld cache, sysroot, loader) serves every app."));
        LinearLayout actions = new LinearLayout(a);
        actions.setPadding(sk.dp(16), sk.dp(16), sk.dp(16), sk.dp(4));
        TextView clear = sk.button("Clear Caches", IosKit.BTN_DESTRUCTIVE, IosKit.Glyph.CLOSE);
        clear.setContentDescription("Clear " + name + " caches");
        clear.setOnClickListener(v -> a.confirmPurge(index));
        TextView measure = sk.button("Measure", IosKit.BTN_TINTED, IosKit.Glyph.REFRESH);
        measure.setContentDescription("Measure " + name + " storage again");
        measure.setOnClickListener(v -> a.refreshDevice(1 << index));
        actions.addView(clear, IosKit.weight(1));
        LinearLayout.LayoutParams mp = IosKit.weight(1);
        mp.setMarginStart(sk.dp(8));
        actions.addView(measure, mp);
        content.addView(actions);
        final TextView note = sk.footer("");
        content.addView(note);
        sheetBinder = () -> {
            Status s = a.status;
            Map<String, Object> info = s.appStorage(key);
            boolean measured = Boolean.TRUE.equals(info.get("measured"));
            bundle.set(measured ? SurfaceModel.kb(num(info.get("bundleKb"))) : "—");
            docs.set(measured ? SurfaceModel.kb(num(info.get("privateKb"))) : "—");
            caches.set(measured ? SurfaceModel.kb(num(info.get("purgeableKb"))) : "—");
            shared.set(SurfaceModel.kb(s.num("storage.sharedKb", -1)));
            boolean idle = s.bool("launcher.idle") && s.bool("device.root");
            IosKit.enable(clear, idle && measured);
            boolean pending = Boolean.TRUE.equals(info.get("pending"));
            note.setText(s.bool("launcher.purging") ? "Clearing caches…" : pending ? "Measuring…"
                    : !idle ? "Stop the guest to clear caches." : "Clearing keeps Documents and Preferences.");
        };
        sheetBinder.run();
    }

    /** Per-app storage breakdown with cache clearing for any discovered .app bundle. */
    void openBundleStorageSheet(String bundleName) {
        if (!bundleDetails.containsKey(bundleName)) requestBundleDetails(bundleName);
        IosKit sk = sheetKit();
        String name = SurfaceModel.displayNameForBundle(bundleName, bundleDetails);
        LinearLayout content = openSheet(name + " Storage", name + " storage sheet", null);
        LinearLayout card = sk.card();
        IosKit.ValueRow bundleRow = sk.new ValueRow("App Bundle");
        IosKit.ValueRow docs = sk.new ValueRow("Documents & Data");
        IosKit.ValueRow caches = sk.new ValueRow("Caches & Temporary");
        IosKit.ValueRow shared = sk.new ValueRow("Shared Runtime");
        sk.addRows(card, 16, bundleRow.view, docs.view, caches.view, shared.view);
        content.addView(card);
        content.addView(sk.footer("Measured by libioswine-storage.so in /data/local/tmp/ioswine. Shared runtime "
                + "(dyld cache, sysroot, loader) serves every app."));
        LinearLayout actions = new LinearLayout(a);
        actions.setPadding(sk.dp(16), sk.dp(16), sk.dp(16), sk.dp(4));
        TextView clear = sk.button("Clear Caches", IosKit.BTN_DESTRUCTIVE, IosKit.Glyph.CLOSE);
        clear.setContentDescription("Clear " + name + " caches");
        clear.setOnClickListener(v -> confirmPurgeBundle(bundleName, name));
        TextView measure = sk.button("Measure", IosKit.BTN_TINTED, IosKit.Glyph.REFRESH);
        measure.setContentDescription("Measure " + name + " storage again");
        measure.setOnClickListener(v -> {
            bundleDetails.remove(bundleName);
            requestBundleDetails(bundleName);
            if (sheetBinder != null) sheetBinder.run();
        });
        actions.addView(clear, IosKit.weight(1));
        LinearLayout.LayoutParams mp = IosKit.weight(1);
        mp.setMarginStart(sk.dp(8));
        actions.addView(measure, mp);
        content.addView(actions);
        final TextView note = sk.footer("");
        content.addView(note);
        sheetBinder = () -> {
            Status s = a.status;
            SurfaceModel.BundleDetails info = bundleDetails.get(bundleName);
            boolean measured = info != null && info.measured();
            bundleRow.set(measured ? SurfaceModel.kb(info.appKb) : "—");
            docs.set(measured ? SurfaceModel.kb(info.privateKb) : "—");
            caches.set(measured ? SurfaceModel.kb(info.cacheKb) : "—");
            shared.set(SurfaceModel.kb(s.num("storage.sharedKb", -1)));
            boolean idle = s.bool("launcher.idle") && s.bool("device.root") && launchingBundle == null && !purgingBundle;
            IosKit.enable(clear, idle);
            note.setText(purgingBundle ? "Clearing caches…" : !measured ? "Measuring…"
                    : !idle ? "Stop the guest to clear caches." : "Clearing keeps Documents and Preferences.");
        };
        sheetBinder.run();
    }
}
