package org.ioswine.surface;

import android.app.Activity;
import android.content.ClipData;
import android.content.ComponentName;
import android.content.ContentProvider;
import android.content.ContentValues;
import android.content.Intent;
import android.content.IntentFilter;
import android.content.pm.PackageManager;
import android.content.pm.ResolveInfo;
import android.content.res.AssetFileDescriptor;
import android.content.res.Configuration;
import android.database.Cursor;
import android.database.MatrixCursor;
import android.net.Uri;
import android.os.Bundle;
import android.os.Looper;
import android.os.ParcelFileDescriptor;
import android.provider.OpenableColumns;
import android.view.WindowManager;
import java.io.File;
import java.io.FileNotFoundException;
import java.io.IOException;
import java.lang.reflect.Constructor;
import java.lang.reflect.Field;
import java.lang.reflect.InvocationTargetException;
import java.lang.reflect.Method;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.ArrayList;
import java.util.List;
import java.util.concurrent.atomic.AtomicInteger;
import org.junit.Before;
import org.junit.Rule;
import org.junit.Test;
import org.junit.rules.TemporaryFolder;
import org.junit.runner.RunWith;
import org.robolectric.Robolectric;
import org.robolectric.RobolectricTestRunner;
import org.robolectric.annotation.Config;
import org.robolectric.annotation.Implementation;
import org.robolectric.annotation.Implements;
import org.robolectric.fakes.BaseCursor;
import org.robolectric.shadows.ShadowActivity;
import org.robolectric.shadows.ShadowApplicationPackageManager;
import org.robolectric.shadows.ShadowPackageManager;
import org.robolectric.shadows.ShadowToast;
import static org.junit.Assert.*;
import static org.robolectric.Shadows.shadowOf;

/** Android callback tests; only the native launcher ticket is simulated. */
@RunWith(RobolectricTestRunner.class)
@Config(sdk = 35, manifest = Config.NONE, shadows = PresenterPickerTest.Tickets.class)
// The NDK library is loaded only by onCreate (PresenterActivity.Library); these tests never create one.
public class PresenterPickerTest {
    @Rule public TemporaryFolder temp = new TemporaryFolder();

    @Implements(value = PresenterActivity.class, isInAndroidSdk = false)
    public static class Tickets extends ShadowActivity {
        static int lastSafariStatus = -1;
        static int safariFinishCalls = 0;
        static boolean safariTicketValid = true;
        static int lastAuthStatus = -1;
        static String lastAuthUrl = null;
        static int authFinishCalls = 0;
        static boolean authTicketValid = true;
        static final List<String> finished = new ArrayList<>();
        static final List<Integer> guestFinished = new ArrayList<>();
        @Implementation protected static boolean importValid(long ticket) { return ticket == 1; }
        @Implementation protected static boolean finishImport(long ticket, String status) {
            finished.add(ticket + ":" + status);
            return ticket == 1;
        }
        @Implementation protected static boolean guestImportValid(long ticket) { return ticket == 5; }
        @Implementation protected static boolean finishGuestImport(long ticket, int status, String subdir, String leaf,
                                                                   String message) {
            guestFinished.add(ticket == 5 ? status : -1);
            return ticket == 5;
        }
        @Implementation protected static boolean safariValid(long ticket) { return safariTicketValid && ticket == 7; }
        @Implementation protected static boolean finishSafari(long ticket, int status) {
            if (ticket != 7) return false;
            safariFinishCalls++;
            lastSafariStatus = status;
            return true;
        }
        @Implementation protected static boolean authValid(long ticket) { return authTicketValid && ticket == 9; }
        @Implementation protected static boolean finishAuth(long ticket, int status, String url) {
            authFinishCalls++;
            lastAuthStatus = ticket == 9 ? status : -status - 100;
            lastAuthUrl = url;
            return ticket == 9;
        }
    }

    /** Run the actual IWC2/IWC3 helper without Android su or a running loader. */
    @Implements(value = PresenterActivity.class, isInAndroidSdk = false)
    public static class Mirror extends Tickets {
        static File mirror;
        static String delivered;

        @Implementation protected Process startSu(String uid, String command) throws IOException {
            String mode = command.substring(command.lastIndexOf(' ') + 1);
            if (!uid.equals("2000") || !(mode.equals("shell") || mode.equals("shell-inbox")))
                throw new IOException("Unexpected helper: " + command);
            return new ProcessBuilder(System.getProperty("ioswine.test.documentHelper"), mode).directory(mirror).start();
        }
        @Implementation protected boolean loaderStopped() { return true; }
        @Implementation protected static boolean finishGuestImport(long ticket, int status, String subdir, String leaf,
                                                                   String message) {
            delivered = subdir + "/" + leaf;
            return Tickets.finishGuestImport(ticket, status, subdir, leaf, message);
        }
    }

    private static Method method(String name, Class<?>... types) throws Exception {
        Method m = PresenterActivity.class.getDeclaredMethod(name, types);
        m.setAccessible(true);
        return m;
    }

    private static Field field(String name) throws Exception {
        Field f = PresenterActivity.class.getDeclaredField(name);
        f.setAccessible(true);
        return f;
    }

    private static Object request() throws Exception {
        Constructor<?> ctor = field("current").getType().getDeclaredConstructor(long.class, int.class, int.class);
        ctor.setAccessible(true);
        return ctor.newInstance(1L, 0, 1);
    }

    @Test public void resumeOnceCancelBeforeResumeAndRejectBadToken() throws Exception {
        PresenterActivity activity = Robolectric.buildActivity(PresenterActivity.class).get();
        Field current = field("current");
        Class<?> request = current.getType();
        Object req = request();
        current.set(activity, req);
        Method window = method("withPickerWindow", request, Runnable.class);
        AtomicInteger shows = new AtomicInteger();
        window.invoke(activity, req, (Runnable)shows::incrementAndGet);
        assertEquals(0, shows.get());
        activity.onPostResume();
        activity.onPostResume();
        assertEquals(1, shows.get());

        activity.onPause();
        window.invoke(activity, req, (Runnable)shows::incrementAndGet);
        method("complete", request, String.class).invoke(activity, req, "Cancelled");
        activity.onPostResume();
        assertEquals(1, shows.get());

        current.set(activity, req);
        window.invoke(activity, req, (Runnable)() -> { throw new WindowManager.BadTokenException(); });
        assertNull(current.get(activity));
        assertEquals("Import interrupted. Choose the file again.", ShadowToast.getTextOfLatestToast());
    }

    @Test public void singleContentUriOnly() throws Exception {
        Method selected = method("selectedDocument", Intent.class);
        Uri uri = Uri.parse("content://provider/123");
        Intent result = new Intent().setData(uri);
        assertEquals(uri, selected.invoke(null, result));
        assertNull(selected.invoke(null, new Intent().setData(Uri.parse("file:///test"))));

        ClipData clip = ClipData.newRawUri("One", uri);
        result.setData(null);
        result.setClipData(clip);
        assertEquals(uri, selected.invoke(null, result));
        result.setData(Uri.parse("content://other/789"));
        assertNull(selected.invoke(null, result));
        result.setData(uri);
        assertEquals(uri, selected.invoke(null, result));
        clip.addItem(new ClipData.Item(uri));
        assertNull(selected.invoke(null, result));
    }

    @Test public void interruptedPickerResultAfterRecreation() throws Exception {
        PresenterActivity fresh = Robolectric.buildActivity(PresenterActivity.class).get();
        field("interruptedPickerCode").setInt(fresh, 37);
        fresh.onActivityResult(37, Activity.RESULT_OK, new Intent().setData(Uri.parse("content://provider/123")));
        assertNull(field("current").get(fresh));
        assertEquals(0, field("interruptedPickerCode").getInt(fresh));
        assertEquals("Launcher restarted. Choose Import file again.", ShadowToast.getTextOfLatestToast());
    }

    @Test public void missingProviderName() throws Exception {
        PresenterActivity activity = Robolectric.buildActivity(PresenterActivity.class).get();
        Uri uri = Uri.parse("content://provider/123");
        Object req = request();
        Method lookup = method("displayName", req.getClass(), Uri.class);
        BaseCursor missingColumn = new BaseCursor() {
            @Override public int getColumnIndex(String name) { return -1; }
        };
        BaseCursor nullValue = new BaseCursor() {
            @Override public int getColumnIndex(String name) { return 0; }
            @Override public boolean moveToFirst() { return true; }
            @Override public boolean isNull(int column) { return true; }
        };
        for (BaseCursor cursor : new BaseCursor[]{null, missingColumn, nullValue}) {
            shadowOf(activity.getContentResolver()).setCursor(uri, cursor);
            InvocationTargetException error = assertThrows(InvocationTargetException.class,
                    () -> lookup.invoke(activity, req, uri));
            assertTrue(error.getCause() instanceof DocumentTransfer.Failure);
            assertEquals("Document name unavailable.", error.getCause().getMessage());
        }
    }

    private static final String GUIDE = "https://aidoku.app/help/guides/getting-started/#installing-a-source";
    private static final String AUTH_URL = "https://idp.example.com/authorize?client_id=demo&state=s1";
    private static final String TABS = "android.support.customtabs.action.CustomTabsService";
    private static final String CAT_AUTH_TAB = "androidx.browser.auth.category.AuthTab";
    private static final String CAT_EPHEMERAL = "androidx.browser.customtabs.category.EphemeralBrowsing";

    private static void webHandler(PackageManager pm, String pkg, String host, boolean customTabs) {
        ShadowPackageManager packages = shadowOf(pm);
        ComponentName activity = new ComponentName(pkg, pkg + ".Viewer");
        packages.addActivityIfNotPresent(activity).exported = true;
        IntentFilter web = new IntentFilter(Intent.ACTION_VIEW);
        web.addCategory(Intent.CATEGORY_DEFAULT);
        web.addCategory(Intent.CATEGORY_BROWSABLE);
        web.addDataScheme("https");
        if (host != null) web.addDataAuthority(host, null);
        packages.addIntentFilterForActivity(activity, web);
        if (customTabs) {
            ComponentName service = new ComponentName(pkg, pkg + ".Tabs");
            packages.addServiceIfNotPresent(service).exported = true;
            packages.addIntentFilterForService(service, new IntentFilter(TABS));
        }
    }

    private static void authHandler(PackageManager pm, String pkg, String host, boolean authTab, boolean ephemeral) {
        ShadowPackageManager packages = shadowOf(pm);
        ComponentName activity = new ComponentName(pkg, pkg + ".Viewer");
        packages.addActivityIfNotPresent(activity).exported = true;
        IntentFilter web = new IntentFilter(Intent.ACTION_VIEW);
        web.addCategory(Intent.CATEGORY_DEFAULT);
        web.addCategory(Intent.CATEGORY_BROWSABLE);
        web.addDataScheme("https");
        if (host != null) web.addDataAuthority(host, null);
        packages.addIntentFilterForActivity(activity, web);
        ComponentName service = new ComponentName(pkg, pkg + ".Tabs");
        packages.addServiceIfNotPresent(service).exported = true;
        IntentFilter svc = new IntentFilter(TABS);
        if (authTab) svc.addCategory(CAT_AUTH_TAB);
        if (ephemeral) svc.addCategory(CAT_EPHEMERAL);
        packages.addIntentFilterForService(service, svc);
    }

    private static PresenterActivity safariViewer() {
        PresenterActivity a = activity();
        a.icons = new AppIcons(a, bundle -> null);
        a.ui = new SurfaceUi(a, false);
        a.setContentView(a.ui.root);
        a.ui.showViewer(true);
        a.onWindowFocusChanged(true);
        return a;
    }

    @Test public void safariUrlValidationAndCustomTabIntent() {
        String guide = GUIDE;
        assertEquals(guide, PresenterActivity.validateSafariUrl(guide));
        assertEquals("http://127.0.0.1:8080/a", PresenterActivity.validateSafariUrl("http://127.0.0.1:8080/a"));
        assertNull(PresenterActivity.validateSafariUrl("file:///etc/passwd"));
        assertNull(PresenterActivity.validateSafariUrl("content://provider/1"));
        assertNull(PresenterActivity.validateSafariUrl("javascript:alert(1)"));
        assertNull(PresenterActivity.validateSafariUrl("intent://scan/#Intent;scheme=zxing;end"));
        assertNull(PresenterActivity.validateSafariUrl("data:text/html,<h1>x</h1>"));
        assertNull(PresenterActivity.validateSafariUrl("https://example.com/a b"));
        assertNull(PresenterActivity.validateSafariUrl("https://example.com/\r\n"));

        PackageManager pm = activity().getPackageManager();
        webHandler(pm, "fixture.links", "aidoku.app", true);
        webHandler(pm, "fixture.web", null, false);
        assertNull(PresenterActivity.buildCustomTabIntent(pm, guide));
        webHandler(pm, "fixture.browser", null, true);
        Intent tab = PresenterActivity.buildCustomTabIntent(pm, guide);
        assertNotNull(tab);
        assertEquals(Intent.ACTION_VIEW, tab.getAction());
        assertEquals(Uri.parse(guide), tab.getData());
        assertEquals("fixture.browser", tab.getPackage());
        assertTrue(tab.hasCategory(Intent.CATEGORY_BROWSABLE));
        assertTrue(tab.hasExtra("android.support.customtabs.extra.SESSION"));
        assertEquals(0, tab.getFlags() & (Intent.FLAG_ACTIVITY_NO_HISTORY | Intent.FLAG_ACTIVITY_NEW_TASK));
        assertEquals(Uri.parse(guide), PresenterActivity.buildCustomTabIntent(pm, "HTTPS" + guide.substring(5)).getData());
        assertNull(PresenterActivity.buildCustomTabIntent(pm, "file:///etc/passwd"));
    }

    @Test public void safariRequiresForegroundViewerAndTabProvider() throws Exception {
        PresenterActivity activity = safariViewer();
        Method open = method("openSafariUrl", long.class, long.class, String.class);
        open.invoke(activity, 7L, 1L, GUIDE); // not resumed
        assertEquals(1, Tickets.safariFinishCalls);
        assertEquals(1, Tickets.lastSafariStatus);
        activity.onPostResume();
        webHandler(activity.getPackageManager(), "fixture.web", null, false);
        open.invoke(activity, 7L, 2L, GUIDE); // no browser supports tabs
        assertEquals(2, Tickets.safariFinishCalls);
        assertEquals(1, Tickets.lastSafariStatus);
        webHandler(activity.getPackageManager(), "fixture.browser", null, true);
        activity.onWindowFocusChanged(false);
        open.invoke(activity, 7L, 3L, GUIDE);
        activity.onWindowFocusChanged(true);
        activity.ui.showViewer(false); // launcher covers guest
        open.invoke(activity, 7L, 4L, GUIDE);
        assertEquals(4, Tickets.safariFinishCalls);
        assertEquals(1, Tickets.lastSafariStatus);
        assertNull(shadowOf(activity).getNextStartedActivityForResult());
    }

    @Test public void safariBackCloseRotateAndReopenCompleteOnlyTheMatchingTab() throws Exception {
        PresenterActivity activity = safariViewer();
        webHandler(activity.getPackageManager(), "fixture.browser", null, true);
        Method open = method("openSafariUrl", long.class, long.class, String.class);
        activity.onPostResume();
        open.invoke(activity, 7L, 1L, GUIDE);
        ShadowActivity.IntentForResult tab = shadowOf(activity).getNextStartedActivityForResult();
        assertEquals(Uri.parse(GUIDE), tab.intent.getData());
        assertEquals("fixture.browser", tab.intent.getPackage());
        activity.onPause();
        Configuration rotated = new Configuration(activity.getResources().getConfiguration());
        rotated.orientation = Configuration.ORIENTATION_LANDSCAPE;
        activity.onConfigurationChanged(rotated);
        activity.onPostResume();
        assertEquals(0, Tickets.safariFinishCalls); // focus/rotation alone is not Close
        activity.onActivityResult(tab.requestCode, Activity.RESULT_CANCELED, null); // Back
        activity.onActivityResult(tab.requestCode, Activity.RESULT_CANCELED, null);
        assertEquals(1, Tickets.safariFinishCalls);
        assertEquals(0, Tickets.lastSafariStatus);
        open.invoke(activity, 7L, 2L, GUIDE);
        ShadowActivity.IntentForResult next = shadowOf(activity).getNextStartedActivityForResult();
        assertNotEquals(tab.requestCode, next.requestCode);
        activity.onActivityResult(tab.requestCode, Activity.RESULT_CANCELED, null); // late previous tab
        assertEquals(1, Tickets.safariFinishCalls);
        activity.onActivityResult(next.requestCode, Activity.RESULT_OK, new Intent()); // Close
        activity.onPostResume();
        assertEquals(2, Tickets.safariFinishCalls);
        assertEquals(0, Tickets.lastSafariStatus);
        open.invoke(activity, 7L, 3L, GUIDE);
        ShadowActivity.IntentForResult interrupted = shadowOf(activity).getNextStartedActivityForResult();
        activity.onDestroy(); // true recreation: guest must show the local Close fallback
        activity.onActivityResult(interrupted.requestCode, Activity.RESULT_CANCELED, null);
        assertEquals(3, Tickets.safariFinishCalls);
        assertEquals(2, Tickets.lastSafariStatus);
    }

    @Test public void authTabIntentAndCallbackValidation() {
        PackageManager pm = activity().getPackageManager();
        // Plain Custom Tabs and site-specific Auth Tab handlers are rejected.
        authHandler(pm, "fixture.links", "idp.example.com", true, true);
        webHandler(pm, "fixture.cct", null, true);
        assertNull(PresenterActivity.buildAuthTabIntent(pm, 0, 0, AUTH_URL, "myapp", null));

        // AuthTab-only provider works for non-ephemeral, rejected for ephemeral (never share cookies silently).
        authHandler(pm, "fixture.auth", null, true, false);
        Intent tab = PresenterActivity.buildAuthTabIntent(pm, 0, 0, AUTH_URL, "MyApp", null);
        assertNotNull(tab);
        assertEquals(Intent.ACTION_VIEW, tab.getAction());
        assertEquals(Uri.parse(AUTH_URL), tab.getData());
        assertEquals("fixture.auth", tab.getPackage());
        assertTrue(tab.getBooleanExtra("androidx.browser.auth.extra.LAUNCH_AUTH_TAB", false));
        assertTrue(tab.hasExtra("android.support.customtabs.extra.SESSION"));
        assertEquals("myapp", tab.getStringExtra("androidx.browser.auth.extra.REDIRECT_SCHEME"));
        assertFalse(tab.hasExtra("androidx.browser.customtabs.extra.ENABLE_EPHEMERAL_BROWSING"));
        assertNull(PresenterActivity.buildAuthTabIntent(pm, 1, 0, AUTH_URL, "myapp", null));

        // HTTPS callback extras + ephemeral-capable provider sets ENABLE_EPHEMERAL_BROWSING.
        authHandler(pm, "com.android.chrome", null, true, true);
        Intent shared = PresenterActivity.buildAuthTabIntent(pm, 0, 0, AUTH_URL, "myapp", null);
        assertNotNull(shared);
        assertEquals("com.android.chrome", shared.getPackage());
        assertFalse(shared.hasExtra("androidx.browser.customtabs.extra.ENABLE_EPHEMERAL_BROWSING"));
        Intent eph = PresenterActivity.buildAuthTabIntent(pm, 1, 1, AUTH_URL, "Auth.Example.com", "/oauth/cb");
        assertNotNull(eph);
        assertEquals("com.android.chrome", eph.getPackage());
        assertTrue(eph.getBooleanExtra("androidx.browser.auth.extra.LAUNCH_AUTH_TAB", false));
        assertTrue(eph.getBooleanExtra("androidx.browser.customtabs.extra.ENABLE_EPHEMERAL_BROWSING", false));
        assertEquals("auth.example.com", eph.getStringExtra("androidx.browser.auth.extra.HTTPS_REDIRECT_HOST"));
        assertEquals("/oauth/cb", eph.getStringExtra("androidx.browser.auth.extra.HTTPS_REDIRECT_PATH"));
        assertNull(eph.getStringExtra("androidx.browser.auth.extra.REDIRECT_SCHEME"));

        // Invalid schemes/URLs rejected.
        assertNull(PresenterActivity.buildAuthTabIntent(pm, 0, 0, AUTH_URL, "javascript", null));
        assertNull(PresenterActivity.buildAuthTabIntent(pm, 0, 0, "file:///etc/passwd", "myapp", null));

        // Callback matcher checks.
        assertTrue(PresenterActivity.authUrlMatchesCallback(0, "myapp", null, "MYAPP://cb?code=123"));
        assertFalse(PresenterActivity.authUrlMatchesCallback(0, "myapp", null, "other://cb?code=123"));
        assertTrue(PresenterActivity.authUrlMatchesCallback(1, "auth.example.com", "/oauth/cb",
                "https://AUTH.EXAMPLE.COM/oauth/cb/?code=ok"));
        assertFalse(PresenterActivity.authUrlMatchesCallback(1, "auth.example.com", "/oauth/cb",
                "https://evil.example.com/oauth/cb?code=ok"));
        assertFalse(PresenterActivity.authUrlMatchesCallback(1, "auth.example.com", "/oauth/cb",
                "https://auth.example.com:8443/oauth/cb?code=ok"));
    }

    // Claude 1.261204.19 Info.plist CFBundleURLSchemes[0] (73 bytes).
    private static final String CLAUDE_GOOGLE_SCHEME =
            "com.googleusercontent.apps.1062961139910-tjdcpu6g9ocbglsuhqdn3qdlo0d382id";

    private static String googleCallback(String scheme, int minLen) {
        StringBuilder b = new StringBuilder(scheme)
                .append(":/oauth2redirect/google?state=").append("S".repeat(43))
                .append("&code=4%2F0AVG7fiQ").append("x".repeat(60))
                .append("&scope=email%20profile%20openid");
        while (b.length() < minLen) b.append("%20https%3A%2F%2Fwww.googleapis.com%2Fauth%2Fuserinfo.email");
        return b.append("&authuser=0&hd=example.com&prompt=consent").toString();
    }

    @Test public void authTabClaudeGoogleLongCallbackAndChromeOverFirefox() {
        PackageManager pm = activity().getPackageManager();
        // zeus: Firefox (no Auth Tab) is the default web handler, Chrome 158 is also installed.
        webHandler(pm, "org.mozilla.firefox", null, true);
        assertNull(PresenterActivity.buildAuthTabIntent(pm, 0, 0, AUTH_URL, CLAUDE_GOOGLE_SCHEME, null));
        authHandler(pm, "com.android.chrome", null, true, true);
        Intent tab = PresenterActivity.buildAuthTabIntent(pm, 0, 0, AUTH_URL, CLAUDE_GOOGLE_SCHEME, null);
        assertNotNull(tab);
        assertEquals("com.android.chrome", tab.getPackage());
        assertEquals(CLAUDE_GOOGLE_SCHEME, tab.getStringExtra("androidx.browser.auth.extra.REDIRECT_SCHEME"));
        // Persistent Chrome profile cookies unless the app asked for ephemeral.
        assertFalse(tab.hasExtra("androidx.browser.customtabs.extra.ENABLE_EPHEMERAL_BROWSING"));
        Intent eph = PresenterActivity.buildAuthTabIntent(pm, 1, 0, AUTH_URL, CLAUDE_GOOGLE_SCHEME, null);
        assertTrue(eph.getBooleanExtra("androidx.browser.customtabs.extra.ENABLE_EPHEMERAL_BROWSING", false));

        // Initial authorize URLs (PKCE + long scope/state/nonce/login_hint) up to 8192 B.
        StringBuilder au = new StringBuilder(AUTH_URL).append("&scope=");
        while (au.length() < 8192) au.append('s');
        assertNotNull(PresenterActivity.buildAuthTabIntent(pm, 0, 0, au.toString(), CLAUDE_GOOGLE_SCHEME, null));
        assertNull(PresenterActivity.buildAuthTabIntent(pm, 0, 0, au.append('s').toString(), CLAUDE_GOOGLE_SCHEME, null));
        assertNull(PresenterActivity.validateSafariUrl(au.substring(0, 2049)));

        String longCb = googleCallback(CLAUDE_GOOGLE_SCHEME, 3000);
        assertTrue(longCb.length() > 2048);
        assertTrue(PresenterActivity.authUrlMatchesCallback(0, CLAUDE_GOOGLE_SCHEME, null, longCb));
        String httpsCb = "https://claude.ai/auth/cb" + longCb.substring(longCb.indexOf('?'));
        assertTrue(PresenterActivity.authUrlMatchesCallback(1, "claude.ai", "/auth/cb", httpsCb));
        String maxCb = googleCallback(CLAUDE_GOOGLE_SCHEME, 0);
        maxCb = maxCb + "&p=" + "a".repeat(PresenterActivity.AUTH_MAX_URL - maxCb.length() - 3);
        assertEquals(PresenterActivity.AUTH_MAX_URL, maxCb.length());
        assertTrue(PresenterActivity.authUrlMatchesCallback(0, CLAUDE_GOOGLE_SCHEME, null, maxCb));
        assertFalse(PresenterActivity.authUrlMatchesCallback(0, CLAUDE_GOOGLE_SCHEME, null, maxCb + "a"));
        // The initial authorize URL may exceed the 2048-byte Safari bound.
        assertNotNull(PresenterActivity.buildAuthTabIntent(pm, 0, 0,
                AUTH_URL + "&x=" + "a".repeat(2048), CLAUDE_GOOGLE_SCHEME, null));
    }

    @Test public void authTabOkMatchedMismatchedCanceledAndDestroy() throws Exception {
        PresenterActivity activity = safariViewer();
        authHandler(activity.getPackageManager(), "com.android.chrome", null, true, true);
        Method open = method("openAuthTab", long.class, long.class, int.class, int.class,
                String.class, String.class, String.class);
        activity.onPostResume();

        // 1. OK with matched custom scheme callback -> status 0 + URL, duplicate ignored.
        String scheme = "com.googleusercontent.apps.123456789012-abcdefghijklmnopqrstuvwxyz0123456";
        String redirect = scheme + ":/oauthredirect?code=abc%2F123";
        assertEquals(73, scheme.length());
        open.invoke(activity, 9L, 1L, 0, 0, AUTH_URL, scheme, null);
        ShadowActivity.IntentForResult started = shadowOf(activity).getNextStartedActivityForResult();
        assertNotNull(started);
        assertEquals("com.android.chrome", started.intent.getPackage());
        assertEquals(scheme, started.intent.getStringExtra("androidx.browser.auth.extra.REDIRECT_SCHEME"));
        activity.onActivityResult(started.requestCode, Activity.RESULT_OK,
                new Intent().setData(Uri.parse(redirect)));
        activity.onActivityResult(started.requestCode, Activity.RESULT_OK,
                new Intent().setData(Uri.parse("MYAPP://callback?code=dup")));
        assertEquals(1, Tickets.authFinishCalls);
        assertEquals(0, Tickets.lastAuthStatus);
        assertEquals(redirect, Tickets.lastAuthUrl);

        // 2. OK with mismatched scheme -> rejected as UNAVAILABLE (2) with null URL.
        open.invoke(activity, 9L, 2L, 0, 0, AUTH_URL, "myapp", null);
        ShadowActivity.IntentForResult mismatch = shadowOf(activity).getNextStartedActivityForResult();
        assertNotNull(mismatch);
        assertNotEquals(started.requestCode, mismatch.requestCode);
        activity.onActivityResult(mismatch.requestCode, Activity.RESULT_OK,
                new Intent().setData(Uri.parse("otherapp://callback?code=evil")));
        assertEquals(2, Tickets.authFinishCalls);
        assertEquals(2, Tickets.lastAuthStatus);
        assertNull(Tickets.lastAuthUrl);

        // 3. CANCELED (0) -> status 1 (CANCELED) with null URL.
        open.invoke(activity, 9L, 3L, 0, 0, AUTH_URL, "myapp", null);
        ShadowActivity.IntentForResult canceled = shadowOf(activity).getNextStartedActivityForResult();
        activity.onActivityResult(canceled.requestCode, Activity.RESULT_CANCELED, null);
        assertEquals(3, Tickets.authFinishCalls);
        assertEquals(1, Tickets.lastAuthStatus);
        assertNull(Tickets.lastAuthUrl);

        // 4. RESULT_VERIFICATION_FAILED (2) and RESULT_VERIFICATION_TIMED_OUT (3) -> UNAVAILABLE (2).
        for (int rc : new int[]{2, 3}) {
            open.invoke(activity, 9L, 4L + rc, 0, 1, AUTH_URL, "auth.example.com", "/oauth/cb");
            ShadowActivity.IntentForResult ver = shadowOf(activity).getNextStartedActivityForResult();
            activity.onActivityResult(ver.requestCode, rc, null);
            assertEquals(2, Tickets.lastAuthStatus);
            assertNull(Tickets.lastAuthUrl);
        }
        assertEquals(5, Tickets.authFinishCalls);

        // 5. HTTPS callback OK -> status 0 + URL.
        open.invoke(activity, 9L, 10L, 1, 1, AUTH_URL, "auth.example.com", "/oauth/cb");
        ShadowActivity.IntentForResult httpsReq = shadowOf(activity).getNextStartedActivityForResult();
        assertTrue(httpsReq.intent.getBooleanExtra("androidx.browser.customtabs.extra.ENABLE_EPHEMERAL_BROWSING", false));
        activity.onActivityResult(httpsReq.requestCode, Activity.RESULT_OK,
                new Intent().setData(Uri.parse("https://auth.example.com/oauth/cb?code=xyz")));
        assertEquals(6, Tickets.authFinishCalls);
        assertEquals(0, Tickets.lastAuthStatus);
        assertEquals("https://auth.example.com/oauth/cb?code=xyz", Tickets.lastAuthUrl);

        // 6. onDestroy cleans up in-flight request with ERROR (3); late result ignored.
        open.invoke(activity, 9L, 11L, 0, 0, AUTH_URL, "myapp", null);
        ShadowActivity.IntentForResult destroyed = shadowOf(activity).getNextStartedActivityForResult();
        activity.onDestroy();
        activity.onActivityResult(destroyed.requestCode, Activity.RESULT_OK,
                new Intent().setData(Uri.parse("myapp://late")));
        assertEquals(7, Tickets.authFinishCalls);
        assertEquals(3, Tickets.lastAuthStatus);
        assertNull(Tickets.lastAuthUrl);
    }

    @Implements(className = "android.app.ApplicationPackageManager")
    public static class FailingProviderLookup extends ShadowApplicationPackageManager {
        static int denied;
        @Override @Implementation protected ResolveInfo resolveActivity(Intent intent, int flags) {
            if ("com.android.chrome".equals(intent.getPackage())) {
                denied++;
                throw new SecurityException("provider lookup denied");
            }
            return super.resolveActivity(intent, flags);
        }
    }

    @Test @Config(shadows = { Tickets.class, FailingProviderLookup.class })
    public void authProviderLookupFailureCompletesTicket() throws Exception {
        PresenterActivity activity = safariViewer();
        activity.onPostResume();
        FailingProviderLookup.denied = 0;
        method("openAuthTab", long.class, long.class, int.class, int.class, String.class, String.class, String.class)
                .invoke(activity, 9L, 1L, 0, 0, AUTH_URL, "myapp", null);
        assertEquals(1, FailingProviderLookup.denied);
        assertEquals(1, Tickets.authFinishCalls);
        assertEquals(2, Tickets.lastAuthStatus);
        assertNull(Tickets.lastAuthUrl);
        assertNull(field("authRequest").get(activity));
        assertNull(shadowOf(activity).getNextStartedActivityForResult());
    }

    @Test public void authTabUnavailableWithoutProviderOrEphemeralOrForeground() throws Exception {
        PresenterActivity activity = safariViewer();
        Method open = method("openAuthTab", long.class, long.class, int.class, int.class,
                String.class, String.class, String.class);

        // Not resumed -> UNAVAILABLE.
        open.invoke(activity, 9L, 1L, 0, 0, AUTH_URL, "myapp", null);
        assertEquals(1, Tickets.authFinishCalls);
        assertEquals(2, Tickets.lastAuthStatus);

        activity.onPostResume();
        // Plain Custom Tabs provider (no AuthTab category) -> UNAVAILABLE.
        webHandler(activity.getPackageManager(), "fixture.cct", null, true);
        open.invoke(activity, 9L, 2L, 0, 0, AUTH_URL, "myapp", null);
        assertEquals(2, Tickets.authFinishCalls);
        assertEquals(2, Tickets.lastAuthStatus);
        assertNull(shadowOf(activity).getNextStartedActivityForResult());

        // AuthTab provider WITHOUT EphemeralBrowsing + ephemeral flag -> UNAVAILABLE (no silent cookie sharing).
        authHandler(activity.getPackageManager(), "fixture.auth", null, true, false);
        open.invoke(activity, 9L, 3L, 1, 0, AUTH_URL, "myapp", null);
        assertEquals(3, Tickets.authFinishCalls);
        assertEquals(2, Tickets.lastAuthStatus);
        assertNull(Tickets.lastAuthUrl);
        assertNull(shadowOf(activity).getNextStartedActivityForResult());

        // Unfocused / launcher covering viewer -> UNAVAILABLE.
        activity.onWindowFocusChanged(false);
        open.invoke(activity, 9L, 4L, 0, 0, AUTH_URL, "myapp", null);
        assertEquals(4, Tickets.authFinishCalls);
        assertEquals(2, Tickets.lastAuthStatus);
        activity.onWindowFocusChanged(true);
        activity.ui.showViewer(false);
        open.invoke(activity, 9L, 5L, 0, 0, AUTH_URL, "myapp", null);
        assertEquals(5, Tickets.authFinishCalls);
        assertEquals(2, Tickets.lastAuthStatus);
        assertNull(shadowOf(activity).getNextStartedActivityForResult());
    }

    @Before public void reset() {
        Tickets.finished.clear();
        Tickets.guestFinished.clear();
        Tickets.safariTicketValid = true;
        Tickets.safariFinishCalls = 0;
        Tickets.lastSafariStatus = -1;
        Tickets.authTicketValid = true;
        Tickets.authFinishCalls = 0;
        Tickets.lastAuthStatus = -1;
        Tickets.lastAuthUrl = null;
    }

    private static PresenterActivity activity() {
        return Robolectric.buildActivity(PresenterActivity.class).get();
    }

    private static int openPicker(PresenterActivity a, long ticket, int app) throws Exception {
        method("requestDocument", long.class, int.class).invoke(a, ticket, app);
        org.robolectric.shadows.ShadowActivity.IntentForResult started = shadowOf(a).getNextStartedActivityForResult();
        assertNotNull("picker not started", started);
        assertEquals(Intent.ACTION_OPEN_DOCUMENT, started.intent.getAction());
        assertTrue(started.intent.hasCategory(Intent.CATEGORY_OPENABLE));
        assertNotNull(field("current").get(a));
        return started.requestCode;
    }

    /** Waits for a provider worker thread to post its completion to the UI thread. */
    private static void awaitFinished(int count) throws InterruptedException {
        for (int i = 0; i < 400 && Tickets.finished.size() + Tickets.guestFinished.size() < count; i++) {
            Thread.sleep(10);
            shadowOf(Looper.getMainLooper()).idle();
        }
    }

    @Test public void userCancellationFinishesTheTicketOnce() throws Exception {
        PresenterActivity a = activity();
        int code = openPicker(a, 1, 0);
        a.onActivityResult(code, Activity.RESULT_CANCELED, null);
        assertNull(field("current").get(a));
        assertEquals(List.of("1:Import cancelled."), Tickets.finished);
        // A duplicate or late result for the same request changes nothing.
        a.onActivityResult(code, Activity.RESULT_CANCELED, null);
        a.onActivityResult(code, Activity.RESULT_OK, new Intent().setData(Uri.parse("content://provider/1")));
        assertEquals(1, Tickets.finished.size());

        // A guest picker reports a cancellation, not an error, to the guest.
        method("requestGuestDocument", long.class, int.class, long.class, String.class).invoke(a, 5L, 1, 9L, "application/zip");
        org.robolectric.shadows.ShadowActivity.IntentForResult started = shadowOf(a).getNextStartedActivityForResult();
        assertEquals("application/zip", started.intent.getType());
        a.onActivityResult(started.requestCode, Activity.RESULT_CANCELED, null);
        assertEquals(List.of(1), Tickets.guestFinished); // PICK_CANCELLED
        assertNull(field("current").get(a));

        // A result without a single content URI is an error, not a silent drop.
        code = openPicker(a, 1, 1);
        a.onActivityResult(code, Activity.RESULT_OK, new Intent());
        assertEquals("1:Choose one file from a document provider.", Tickets.finished.get(1));
    }

    @Test public void invalidAppTargetIsRefusedWithoutAPicker() throws Exception {
        PresenterActivity a = activity();
        for (int app : new int[]{-1, 3, 255, Integer.MIN_VALUE}) {
            method("requestDocument", long.class, int.class).invoke(a, 1L, app);
            assertNull(shadowOf(a).getNextStartedActivityForResult());
            assertNull(field("current").get(a));
        }
        assertEquals(4, Tickets.finished.size());
        for (String f : Tickets.finished) assertEquals("1:Import unavailable for this app.", f);
        Method guest = method("requestGuestDocument", long.class, int.class, long.class, String.class);
        guest.invoke(a, 5L, 3, 9L, "*/*");
        guest.invoke(a, 5L, -1, 9L, "*/*");
        guest.invoke(a, 5L, 0, 0L, "*/*"); // no guest request id
        guest.invoke(a, 6L, 0, 9L, "*/*"); // stale guest ticket
        assertNull(shadowOf(a).getNextStartedActivityForResult());
        assertEquals(List.of(2, 2, 2, -1), Tickets.guestFinished); // PICK_ERROR; the stale ticket is refused natively

        // A second request while one is open is refused; the first one keeps its picker.
        int code = openPicker(a, 1, 0);
        method("requestDocument", long.class, int.class).invoke(a, 1L, 1);
        assertNull(shadowOf(a).getNextStartedActivityForResult());
        assertEquals("1:Import interrupted. Choose the file again.", Tickets.finished.get(4));
        assertEquals(code, requestCode(field("current").get(a)));
        // Unsafe MIME types from a guest become */*.
        field("current").set(a, null);
        guest.invoke(a, 5L, 2, 10L, "application/x-itunes-ipa; q=\"1\"");
        assertEquals("*/*", shadowOf(a).getNextStartedActivityForResult().intent.getType());
    }

    private static int requestCode(Object req) throws Exception {
        Field f = req.getClass().getDeclaredField("code");
        f.setAccessible(true);
        return f.getInt(req);
    }

    @Test public void recreationWhileThePickerIsOpen() throws Exception {
        PresenterActivity a = activity();
        int code = openPicker(a, 1, 0);
        Bundle saved = new Bundle();
        a.onSaveInstanceState(saved);
        assertEquals(code, saved.getInt("pendingPickerCode"));
        assertEquals(code, saved.getInt("lastPickerCode"));
        assertFalse(saved.toString(), saved.toString().contains("content://"));
        int toasts = ShadowToast.shownToastCount();
        a.onDestroy();
        assertNull(field("current").get(a));
        assertEquals(List.of("1:Import cancelled."), Tickets.finished);
        assertEquals("teardown shows no cancellation toast", toasts, ShadowToast.shownToastCount());

        // The new Activity reads the saved code: an accepted result asks to choose again, a cancel is silent.
        PresenterActivity fresh = activity();
        field("interruptedPickerCode").setInt(fresh, saved.getInt("pendingPickerCode"));
        field("lastCode").setInt(fresh, saved.getInt("lastPickerCode"));
        fresh.onActivityResult(code, Activity.RESULT_CANCELED, null);
        assertEquals(toasts, ShadowToast.shownToastCount());
        assertEquals(1, Tickets.finished.size());
        // The next request never reuses the interrupted request code.
        assertNotEquals(code, openPicker(fresh, 1, 0));

        // A copy in progress is not offered again after recreation.
        Object req = field("current").get(fresh);
        Field copying = req.getClass().getDeclaredField("copying");
        copying.setAccessible(true);
        copying.setBoolean(req, true);
        Bundle saved2 = new Bundle();
        fresh.onSaveInstanceState(saved2);
        assertEquals(0, saved2.getInt("pendingPickerCode"));
    }

    /** A provider whose grant was revoked, or whose document disappeared. */
    public static class RevokedProvider extends ContentProvider {
        @Override public boolean onCreate() { return true; }
        @Override public Cursor query(Uri uri, String[] p, String s, String[] a, String o) {
            if (uri.getPath().startsWith("/gone")) {
                MatrixCursor c = new MatrixCursor(new String[]{OpenableColumns.DISPLAY_NAME});
                c.addRow(new Object[]{"gone.txt"});
                return c;
            }
            throw new SecurityException("Permission Denial: reading provider uri " + uri + " requires grant");
        }
        @Override public AssetFileDescriptor openAssetFile(Uri uri, String mode) throws FileNotFoundException {
            if (uri.getPath().startsWith("/gone")) throw new FileNotFoundException("deleted " + uri);
            throw new SecurityException("Permission Denial: opening " + uri);
        }
        @Override public String getType(Uri uri) { return null; }
        @Override public Uri insert(Uri uri, ContentValues v) { return null; }
        @Override public int delete(Uri uri, String s, String[] a) { return 0; }
        @Override public int update(Uri uri, ContentValues v, String s, String[] a) { return 0; }
    }

    /** Declares a size: one byte over the limit, or unknown. */
    public static class SizedProvider extends ContentProvider {
        static File backing;
        @Override public boolean onCreate() { return true; }
        @Override public Cursor query(Uri uri, String[] p, String s, String[] a, String o) {
            MatrixCursor c = new MatrixCursor(new String[]{OpenableColumns.DISPLAY_NAME});
            c.addRow(new Object[]{uri.getLastPathSegment()});
            return c;
        }
        @Override public AssetFileDescriptor openAssetFile(Uri uri, String mode) throws FileNotFoundException {
            ParcelFileDescriptor pfd = ParcelFileDescriptor.open(backing, ParcelFileDescriptor.MODE_READ_ONLY);
            long length = uri.getPath().startsWith("/big") ? DocumentTransfer.LIMIT + 1 : AssetFileDescriptor.UNKNOWN_LENGTH;
            return new AssetFileDescriptor(pfd, 0, length);
        }
        @Override public String getType(Uri uri) { return null; }
        @Override public Uri insert(Uri uri, ContentValues v) { return null; }
        @Override public int delete(Uri uri, String s, String[] a) { return 0; }
        @Override public int update(Uri uri, ContentValues v, String s, String[] a) { return 0; }
    }

    @Test @Config(shadows = Mirror.class)
    public void openDocumentResultCopiesToDocumentsAndGuestInbox() throws Exception {
        Mirror.mirror = temp.newFolder("mirror");
        Path home = Mirror.mirror.toPath().resolve("ioswine/home/aidoku");
        Files.createDirectories(home.resolve("Documents"));
        Files.createDirectories(home.resolve("tmp"));
        byte[] bytes = { 'i','o','s','w','i','n','e',' ','p','i','c','k','e','r',0,(byte) 0xff,'\n' };
        SizedProvider.backing = temp.newFile("source");
        Files.write(SizedProvider.backing.toPath(), bytes);
        Robolectric.setupContentProvider(SizedProvider.class, "sized");
        Uri uri = Uri.parse("content://sized/file/picker.txt");
        PresenterActivity a = activity();
        a.onPostResume();
        int code = openPicker(a, 1, 0);
        a.onActivityResult(code, Activity.RESULT_OK, new Intent().setData(uri));
        awaitFinished(1);
        assertEquals(List.of("1:Copied to Aidoku: Documents/picker.txt"), Tickets.finished);
        assertArrayEquals(bytes, Files.readAllBytes(home.resolve("Documents/picker.txt")));

        method("requestGuestDocument", long.class, int.class, long.class, String.class).invoke(a, 5L, 0, 9L, "text/plain");
        ShadowActivity.IntentForResult pick = shadowOf(a).getNextStartedActivityForResult();
        assertEquals(Intent.ACTION_OPEN_DOCUMENT, pick.intent.getAction());
        assertEquals("text/plain", pick.intent.getType());
        Intent data = new Intent();
        data.setClipData(ClipData.newRawUri("", uri));
        a.onActivityResult(pick.requestCode, Activity.RESULT_OK, data);
        awaitFinished(2);
        assertEquals(List.of(0), Tickets.guestFinished);
        assertEquals("r0000000000000009/picker.txt", Mirror.delivered);
        assertArrayEquals(bytes, Files.readAllBytes(home.resolve("tmp/Inbox").resolve(Mirror.delivered)));
    }

    @Test public void revokedGrantAndDeletedDocumentGiveAnActionableMessage() throws Exception {
        Robolectric.setupContentProvider(RevokedProvider.class, "revoked");
        PresenterActivity a = activity();
        Object req = request();
        Uri revoked = Uri.parse("content://revoked/doc/7");
        InvocationTargetException error = assertThrows(InvocationTargetException.class,
                () -> method("displayName", req.getClass(), Uri.class).invoke(a, req, revoked));
        assertTrue(error.getCause() instanceof SecurityException);
        assertEquals("Access to this file was withdrawn. Choose it again.",
                PresenterActivity.failureMessage((Exception) error.getCause()));
        assertEquals("The file is no longer available. Choose it again.",
                PresenterActivity.failureMessage(new FileNotFoundException("/secret/provider/path")));
        assertEquals("Import cancelled.", PresenterActivity.failureMessage(new android.os.OperationCanceledException()));
        assertEquals("Cannot read or copy file. Check access and retry.",
                PresenterActivity.failureMessage(new IllegalStateException("provider text")));
        assertEquals("File exceeds the 64 MiB import limit.",
                PresenterActivity.failureMessage(new DocumentTransfer.Failure("File exceeds the 64 MiB import limit.")));

        // End to end: the picker returns the URI, the provider refuses, the ticket ends with that message.
        a.onPostResume();
        int code = openPicker(a, 1, 0);
        a.onActivityResult(code, Activity.RESULT_OK, new Intent().setData(revoked));
        awaitFinished(1);
        assertEquals(List.of("1:Access to this file was withdrawn. Choose it again."), Tickets.finished);
        assertNull(field("current").get(a));
        assertEquals("Access to this file was withdrawn. Choose it again.", ShadowToast.getTextOfLatestToast());

        // The name was readable but the document was deleted before the copy.
        InvocationTargetException gone = assertThrows(InvocationTargetException.class,
                () -> method("copy", req.getClass(), Uri.class, String.class, String.class)
                        .invoke(a, req, Uri.parse("content://revoked/gone/1"), "gone.txt", null));
        assertTrue(gone.getCause() instanceof FileNotFoundException);
        assertFalse(PresenterActivity.failureMessage((Exception) gone.getCause()).contains("/gone"));

        // A guest picker gets the same failure as an error with the same message.
        method("requestGuestDocument", long.class, int.class, long.class, String.class).invoke(a, 5L, 0, 9L, "*/*");
        org.robolectric.shadows.ShadowActivity.IntentForResult started = shadowOf(a).getNextStartedActivityForResult();
        a.onActivityResult(started.requestCode, Activity.RESULT_OK, new Intent().setData(revoked));
        awaitFinished(2);
        assertEquals(List.of(2), Tickets.guestFinished);
    }

    @Test public void oversizedDocumentIsRefusedBeforeAnyHelper() throws Exception {
        SizedProvider.backing = File.createTempFile("picker", ".bin");
        SizedProvider.backing.deleteOnExit();
        Files.write(SizedProvider.backing.toPath(), new byte[]{1, 2, 3});
        Robolectric.setupContentProvider(SizedProvider.class, "sized");
        PresenterActivity a = activity();
        Object req = request();
        Method copy = method("copy", req.getClass(), Uri.class, String.class, String.class);
        for (String name : new String[]{"big.txt", "big.cbz"}) { // flat file and Aidoku chapter staging
            InvocationTargetException error = assertThrows(InvocationTargetException.class,
                    () -> copy.invoke(a, req, Uri.parse("content://sized/big/" + name), name, name.endsWith(".cbz") ? "S" : null));
            assertTrue(String.valueOf(error.getCause()), error.getCause() instanceof DocumentTransfer.Failure);
            assertEquals("File exceeds the 1 GiB import limit.", error.getCause().getMessage());
        }
        // Unknown length is not a refusal; DocumentCopyTest streams such sources to the 1 GiB cap.
        DocumentTransfer.checkSize(AssetFileDescriptor.UNKNOWN_LENGTH);
        DocumentTransfer.checkSize(DocumentTransfer.LIMIT);
        // The same limit from the guest-picker path.
        Method inbox = method("copyInbox", req.getClass(), Uri.class, String.class, String.class);
        InvocationTargetException error = assertThrows(InvocationTargetException.class,
                () -> inbox.invoke(a, req, Uri.parse("content://sized/big/App.ipa"), "r0000000000000009", "App.ipa"));
        assertEquals("File exceeds the 1 GiB import limit.", error.getCause().getMessage());
    }
}
