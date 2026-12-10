package org.ioswine.surface;

import java.util.ArrayList;
import java.util.Collections;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Locale;
import java.util.Map;

/**
 * Presenter Settings, the native state snapshot and the labels derived from
 * them. Plain Java (no android.* imports) so the host JDK can test it.
 */
final class SurfaceModel {
    private SurfaceModel() { }

    static final String[] APP_KEYS = {"aidoku", "yattee", "feather"};
    static final String[] APP_NAMES = {"Aidoku", "Yattee", "Feather"};

    static int appIndex(String key) {
        for (int i = 0; i < APP_KEYS.length; i++) if (APP_KEYS[i].equals(key)) return i;
        return -1;
    }

    // ------------------------------------------------------------------
    // Settings
    // ------------------------------------------------------------------

    /** Persisted presenter Settings. Every value is validated on load. */
    static final class Settings {
        static final int RENDERER_GPU = 0, RENDERER_CPU = 1;
        static final int SCREEN_1440 = 0, SCREEN_1080 = 1;
        static final String[] RENDERERS = {"gpu", "cpu"};
        static final String[] SCREENS = {"1440x3200@4", "1080x2400@3"};

        int renderer = RENDERER_GPU;
        int screen = SCREEN_1440;
        boolean twoCredits = true;
        boolean vote60;
        boolean timing;
        boolean liquidGlass;
        boolean compactPill;
        boolean keepScreenOn = true;
        boolean statusBar = true;
        boolean trustd;
        boolean playback;
        boolean clipboard;

        /** GPU classic is the default only where this APK can scan out. */
        static Settings defaults(boolean scanoutBuild) {
            Settings s = new Settings();
            s.renderer = scanoutBuild ? RENDERER_GPU : RENDERER_CPU;
            s.twoCredits = scanoutBuild;
            s.trustd = scanoutBuild;
            return s;
        }

        Settings copy() {
            Settings s = new Settings();
            s.renderer = renderer; s.screen = screen; s.twoCredits = twoCredits; s.vote60 = vote60;
            s.timing = timing; s.liquidGlass = liquidGlass; s.compactPill = compactPill;
            s.keepScreenOn = keepScreenOn; s.statusBar = statusBar; s.trustd = trustd; s.playback = playback;
            s.clipboard = clipboard;
            return s;
        }

        /** The known-good fallback: classic CPU, default geometry, every bridge off. */
        Settings safeMode() {
            Settings s = copy();
            s.renderer = RENDERER_CPU;
            s.screen = SCREEN_1440;
            s.twoCredits = false;
            s.vote60 = false;
            s.timing = false;
            s.liquidGlass = false;
            s.trustd = false;
            s.playback = false;
            s.clipboard = false;
            return s;
        }

        static Settings fromMap(Map<String, ?> m, boolean scanoutBuild) {
            Settings s = defaults(scanoutBuild);
            if (m == null) return s;
            s.renderer = choice(m.get("renderer"), RENDERERS, s.renderer);
            s.screen = choice(m.get("screen"), SCREENS, s.screen);
            s.twoCredits = flag(m.get("twoCredits"), s.twoCredits);
            s.vote60 = flag(m.get("vote60"), s.vote60);
            s.timing = flag(m.get("timing"), s.timing);
            s.liquidGlass = flag(m.get("liquidGlass"), s.liquidGlass);
            s.compactPill = flag(m.get("compactPill"), s.compactPill);
            s.keepScreenOn = flag(m.get("keepScreenOn"), s.keepScreenOn);
            s.statusBar = flag(m.get("statusBar"), s.statusBar);
            s.trustd = flag(m.get("trustd"), s.trustd);
            s.playback = flag(m.get("playback"), s.playback);
            s.clipboard = flag(m.get("clipboard"), s.clipboard);
            if (!scanoutBuild) s.renderer = RENDERER_CPU;
            return s;
        }

        Map<String, Object> toMap() {
            Map<String, Object> m = new LinkedHashMap<>();
            m.put("renderer", RENDERERS[renderer]);
            m.put("screen", SCREENS[screen]);
            m.put("twoCredits", twoCredits);
            m.put("vote60", vote60);
            m.put("timing", timing);
            m.put("liquidGlass", liquidGlass);
            m.put("compactPill", compactPill);
            m.put("keepScreenOn", keepScreenOn);
            m.put("statusBar", statusBar);
            m.put("trustd", trustd);
            m.put("playback", playback);
            m.put("clipboard", clipboard);
            return m;
        }

        boolean gpu() { return renderer == RENDERER_GPU; }

        /** Scanout credits passed to launch.sh: 2 only for a GPU launch with a 2-credit APK. */
        int credits(boolean twoCreditBuild) { return gpu() && twoCredits && twoCreditBuild ? 2 : 1; }

        /** Liquid Glass is a CPU-renderer experiment; launch.sh keeps it off for GPU. */
        boolean effectiveGlass() { return liquidGlass && !gpu(); }

        /** Yattee's GLES2 video + AAudio helpers ship in the selected GPU candidate;
         *  launch.sh refuses the request without one, so only a GPU launch asks. */
        boolean effectivePlayback(boolean gpuCandidate) { return playback && gpu() && gpuCandidate; }

        boolean effectiveClipboard(boolean gpuCandidate) { return clipboard && gpu() && gpuCandidate; }

        /** nativeLaunch arguments: renderer, screen, credits, glass, trustd, playback, clipboard. */
        int[] launchArgs(boolean twoCreditBuild, boolean gpuCandidate) {
            return new int[]{renderer, screen, credits(twoCreditBuild), effectiveGlass() ? 1 : 0,
                    trustd ? 1 : 0, effectivePlayback(gpuCandidate) ? 1 : 0, effectiveClipboard(gpuCandidate) ? 1 : 0};
        }

        /** The exact exports the native launcher sends to launch.sh. */
        String launchEnv(boolean twoCreditBuild, boolean gpuCandidate) {
            return "IOSWINE_RENDERER=" + RENDERERS[renderer] + " IOSWINE_SCREEN=" + SCREENS[screen] +
                    " IOSWINE_SCANOUT_CREDITS=" + credits(twoCreditBuild) +
                    " IOSWINE_LIQUID_GLASS=" + (effectiveGlass() ? 1 : 0) + " IOSWINE_TRUSTD=" + (trustd ? 1 : 0) +
                    " IOSWINE_YATTEE_PLAYBACK=" + (effectivePlayback(gpuCandidate) ? 1 : 0) +
                    " IOSWINE_CLIPBOARD_BRIDGE=" + (effectiveClipboard(gpuCandidate) ? 1 : 0);
        }

        String toJson() { return Json.write(toMap()); }

        private static int choice(Object value, String[] allowed, int fallback) {
            if (value instanceof String) {
                for (int i = 0; i < allowed.length; i++) if (allowed[i].equals(value)) return i;
            }
            return fallback;
        }

        private static boolean flag(Object value, boolean fallback) {
            return value instanceof Boolean ? (Boolean) value : fallback;
        }
    }

    // ------------------------------------------------------------------
    // JSON (the native snapshot is ASCII; non-ASCII arrives as \\u escapes)
    // ------------------------------------------------------------------

    static final class Json {
        private final String s;
        private int i;

        private Json(String s) { this.s = s; }

        /** Map, List, String, Double, Long, Boolean or null. */
        static Object parse(String text) {
            if (text == null) throw new IllegalArgumentException("null JSON");
            Json p = new Json(text);
            p.space();
            Object v = p.value(0);
            p.space();
            if (p.i != p.s.length()) throw new IllegalArgumentException("trailing data at " + p.i);
            return v;
        }

        private Object value(int depth) {
            if (depth > 32) throw new IllegalArgumentException("nested too deeply");
            if (i >= s.length()) throw new IllegalArgumentException("unexpected end");
            char c = s.charAt(i);
            switch (c) {
                case '{': return object(depth);
                case '[': return array(depth);
                case '"': return string();
                case 't': literal("true"); return Boolean.TRUE;
                case 'f': literal("false"); return Boolean.FALSE;
                case 'n': literal("null"); return null;
                default: return number();
            }
        }

        private Map<String, Object> object(int depth) {
            Map<String, Object> m = new LinkedHashMap<>();
            i++;
            space();
            if (peek('}')) { i++; return m; }
            for (;;) {
                space();
                if (!peek('"')) throw new IllegalArgumentException("expected key at " + i);
                String k = string();
                space();
                expect(':');
                space();
                m.put(k, value(depth + 1));
                space();
                if (peek(',')) { i++; continue; }
                expect('}');
                return m;
            }
        }

        private List<Object> array(int depth) {
            List<Object> l = new ArrayList<>();
            i++;
            space();
            if (peek(']')) { i++; return l; }
            for (;;) {
                space();
                l.add(value(depth + 1));
                space();
                if (peek(',')) { i++; continue; }
                expect(']');
                return l;
            }
        }

        private String string() {
            StringBuilder b = new StringBuilder();
            i++;
            while (i < s.length()) {
                char c = s.charAt(i++);
                if (c == '"') return b.toString();
                if (c < 0x20) throw new IllegalArgumentException("control character in string");
                if (c != '\\') { b.append(c); continue; }
                if (i >= s.length()) break;
                char e = s.charAt(i++);
                switch (e) {
                    case '"': case '\\': case '/': b.append(e); break;
                    case 'b': b.append('\b'); break;
                    case 'f': b.append('\f'); break;
                    case 'n': b.append('\n'); break;
                    case 'r': b.append('\r'); break;
                    case 't': b.append('\t'); break;
                    case 'u':
                        if (i + 4 > s.length()) throw new IllegalArgumentException("short escape");
                        b.append((char) Integer.parseInt(s.substring(i, i + 4), 16));
                        i += 4;
                        break;
                    default: throw new IllegalArgumentException("bad escape");
                }
            }
            throw new IllegalArgumentException("unterminated string");
        }

        private Object number() {
            int start = i;
            if (peek('-')) i++;
            while (i < s.length() && "0123456789.eE+-".indexOf(s.charAt(i)) >= 0) i++;
            String t = s.substring(start, i);
            if (t.isEmpty() || t.equals("-")) throw new IllegalArgumentException("bad value at " + start);
            if (t.indexOf('.') < 0 && t.indexOf('e') < 0 && t.indexOf('E') < 0) return Long.parseLong(t);
            return Double.parseDouble(t);
        }

        private void literal(String word) {
            if (!s.startsWith(word, i)) throw new IllegalArgumentException("bad literal at " + i);
            i += word.length();
        }

        private boolean peek(char c) { return i < s.length() && s.charAt(i) == c; }

        private void expect(char c) {
            if (!peek(c)) throw new IllegalArgumentException("expected " + c + " at " + i);
            i++;
        }

        private void space() {
            while (i < s.length() && " \t\r\n".indexOf(s.charAt(i)) >= 0) i++;
        }

        static String quote(String v) {
            if (v == null) return "null";
            StringBuilder b = new StringBuilder("\"");
            for (int k = 0; k < v.length(); k++) {
                char c = v.charAt(k);
                if (c == '"' || c == '\\') b.append('\\').append(c);
                else if (c < 0x20 || c > 0x7e) b.append(String.format(Locale.ROOT, "\\u%04x", (int) c));
                else b.append(c);
            }
            return b.append('"').toString();
        }

        @SuppressWarnings("unchecked")
        static String write(Object v) {
            if (v == null) return "null";
            if (v instanceof String) return quote((String) v);
            if (v instanceof Boolean || v instanceof Long || v instanceof Integer) return v.toString();
            if (v instanceof Number) {
                double d = ((Number) v).doubleValue();
                return Double.isFinite(d) ? String.format(Locale.ROOT, "%.2f", d) : "null";
            }
            StringBuilder b = new StringBuilder();
            if (v instanceof Map) {
                b.append('{');
                boolean first = true;
                for (Map.Entry<String, Object> e : ((Map<String, Object>) v).entrySet()) {
                    if (!first) b.append(',');
                    first = false;
                    b.append(quote(e.getKey())).append(':').append(write(e.getValue()));
                }
                return b.append('}').toString();
            }
            if (v instanceof List) {
                b.append('[');
                boolean first = true;
                for (Object o : (List<Object>) v) {
                    if (!first) b.append(',');
                    first = false;
                    b.append(write(o));
                }
                return b.append(']').toString();
            }
            throw new IllegalArgumentException("unsupported JSON value");
        }
    }

    // ------------------------------------------------------------------
    // Native state snapshot (presenter_state_json)
    // ------------------------------------------------------------------

    static final class Status {
        static final Status EMPTY = new Status(Collections.<String, Object>emptyMap(), "{}");
        final Map<String, Object> root;
        final String json;

        private Status(Map<String, Object> root, String json) {
            this.root = root;
            this.json = json;
        }

        @SuppressWarnings("unchecked")
        static Status parse(String json) {
            if (json == null || json.isEmpty()) return EMPTY;
            try {
                Object v = Json.parse(json);
                return v instanceof Map ? new Status((Map<String, Object>) v, json) : EMPTY;
            } catch (RuntimeException e) {
                return EMPTY;
            }
        }

        @SuppressWarnings("unchecked")
        Object get(String path) {
            if (path == null || path.isEmpty()) return null;
            Object cur = root;
            int start = 0;
            int len = path.length();
            while (start <= len) {
                if (!(cur instanceof Map)) return null;
                int dot = path.indexOf('.', start);
                String part = dot < 0 ? (start == 0 ? path : path.substring(start)) : path.substring(start, dot);
                cur = ((Map<String, Object>) cur).get(part);
                if (dot < 0) return cur;
                start = dot + 1;
            }
            return cur;
        }

        String str(String path) {
            Object v = get(path);
            return v instanceof String ? (String) v : "";
        }

        long num(String path, long fallback) {
            Object v = get(path);
            return v instanceof Number ? ((Number) v).longValue() : fallback;
        }

        double dbl(String path) {
            Object v = get(path);
            return v instanceof Number ? ((Number) v).doubleValue() : 0.0;
        }

        boolean bool(String path) { return Boolean.TRUE.equals(get(path)); }

        @SuppressWarnings("unchecked")
        List<Object> list(String path) {
            Object v = get(path);
            return v instanceof List ? (List<Object>) v : Collections.emptyList();
        }

        @SuppressWarnings("unchecked")
        Map<String, Object> appStorage(String key) {
            for (Object o : list("storage.apps")) {
                if (o instanceof Map && key.equals(((Map<String, Object>) o).get("app"))) return (Map<String, Object>) o;
            }
            return Collections.emptyMap();
        }

        boolean valid() { return !root.isEmpty(); }
        boolean guest() { return bool("session.hello"); }
        String guestApp() { return str("session.app"); }

        /** This session uses IWC1 scanout, or its launch requested it. Not proof of a GPU frame: see gpuLive(). */
        boolean gpuSession() {
            return bool("scanout.active") || (guest() && bool("lastRun.gpu") && bool("build.scanout"));
        }

        /** A guest socket is open, with or without HELLO. Its app may be unknown. */
        boolean guestConnected() { return guest() || bool("session.connected"); }

        boolean sessionProcess() {
            return bool("device.launchShRunning") || bool("device.trustdRunning") || bool("device.metalHelperRunning") ||
                    bool("device.avHelperRunning") || bool("device.loaderRunning");
        }

        boolean starting(String bundle) {
            return !frameShown() && (bundle != null || bool("launcher.launching") || sessionProcess() || guestConnected());
        }

        /** GPU frames are on screen: the current IWC1 target has displayed a helper buffer. */
        boolean gpuLive() { return bool("scanout.active") && num("scanout.lastFrame", 0) > 0; }

        /** A real guest buffer reached the viewer: an IWC1 frame on the current scanout target, or a
         *  CPU frame of this session (the core redraws its last one into a new window). Launch
         *  options and Settings never count. */
        boolean frameShown() { return guest() && (num("session.frames", 0) > 0 || gpuLive()); }

        double fps() { return bool("scanout.active") ? dbl("scanout.fps") : dbl("session.fps"); }
    }

    // ------------------------------------------------------------------
    // Labels
    // ------------------------------------------------------------------

    static final int STATE_RUNNING = 0, STATE_LAUNCHING = 1, STATE_STOPPING = 2, STATE_READY = 3,
            STATE_STOPPED = 4, STATE_MISSING = 5, STATE_BUSY = 6;
    static final String[] STATE_LABELS = {"Running", "Launching", "Stopping", "Ready", "Stopped", "Not staged", "Busy"};

    /** Card state of one app key. */
    static int appState(Status s, String key) {
        String running = s.guest() ? s.guestApp() : "";
        String launching = s.bool("launcher.launching") ? s.str("launcher.launchingApp") : "";
        boolean stopping = s.bool("launcher.stopping");
        if (stopping && (key.equals(running) || key.equals(launching))) return STATE_STOPPING;
        if (key.equals(running)) return STATE_RUNNING;
        if (key.equals(launching)) return STATE_LAUNCHING;
        if (s.bool("device.probed") && s.bool("device.root") && !staged(s, key)) return STATE_MISSING;
        if (!running.isEmpty() || !launching.isEmpty() || s.sessionProcess()) return STATE_BUSY;
        if (key.equals(s.str("lastRun.app")) && s.bool("lastRun.known") && s.num("lastRun.exit", -1) >= 0)
            return STATE_STOPPED;
        return STATE_READY;
    }

    static boolean staged(Status s, String key) {
        int i = appIndex(key);
        if (i < 0) return false;
        String bundle = APP_NAMES[i] + ".app";
        for (Object o : s.list("device.staged")) if (bundle.equals(o)) return true;
        return false;
    }

    /** Additional bundles discovered in the runtime directory. */
    static List<String> otherBundles(Status s) {
        List<String> out = new ArrayList<>();
        outer:
        for (Object o : s.list("device.staged")) {
            if (!(o instanceof String)) continue;
            for (String name : APP_NAMES) if ((name + ".app").equals(o)) continue outer;
            out.add((String) o);
        }
        return out;
    }

    static String bundleStem(String bundle) {
        if (bundle == null || bundle.isEmpty()) return "";
        return bundle.endsWith(".app") ? bundle.substring(0, bundle.length() - 4) : bundle;
    }

    /** Human-readable name of the currently active or launching guest, or "" when idle. */
    static String activeGuestName(Status s, String launchingBundle) {
        if (s.guest()) {
            int i = appIndex(s.guestApp());
            if (i >= 0) return APP_NAMES[i];
        }
        if (launchingBundle != null && !launchingBundle.isEmpty()) return bundleStem(launchingBundle);
        if (s.bool("launcher.launching")) {
            int i = appIndex(s.str("launcher.launchingApp"));
            return i >= 0 ? APP_NAMES[i] : "the running guest";
        }
        if (s.guestConnected() || s.sessionProcess()) return "the running guest";
        return "";
    }

    /** Plain-English reason why staged apps cannot be launched right now, or "" when available. */
    static String stagedBusyReason(Status s, String launchingBundle) {
        if (s.bool("launcher.stopping")) return "Stopping current guest…";
        if (s.bool("launcher.importing")) return "Import in progress…";
        if (s.bool("launcher.purging")) return "Clearing caches…";
        boolean hasBundle = launchingBundle != null && !launchingBundle.isEmpty();
        if (s.guestConnected() || s.sessionProcess() ||
                s.bool("launcher.launching") || hasBundle) {
            String who = activeGuestName(s, launchingBundle);
            return who.isEmpty() || "the running guest".equals(who)
                    ? "Stop the running guest first" : "Stop " + who + " first";
        }
        if (!s.bool("launcher.idle")) return "Launcher busy — wait a moment";
        return "";
    }

    /** Same rule as isws_app_bundle_name_valid: safe path component and bundle directory name. */
    static boolean validBundleName(String bundle) {
        return bundle != null && bundle.matches("[A-Za-z0-9_][A-Za-z0-9._-]{0,123}\\.app") && !bundle.contains("..");
    }

    /** Built-in app index (0=Aidoku, 1=Yattee, 2=Feather) for a bundle name, or -1 for dynamic apps. */
    static int builtInIndexForBundle(String bundle) {
        if (bundle == null) return -1;
        for (int i = 0; i < APP_NAMES.length; i++) if ((APP_NAMES[i] + ".app").equals(bundle)) return i;
        return -1;
    }

    // ------------------------------------------------------------------
    // Automation API (AutomationReceiver, root/shell only)
    // ------------------------------------------------------------------

    /** Request parsing, refusal rules and the STATUS line of the root-only automation API. */
    static final class Automation {
        private Automation() { }

        static final String ACTION_LAUNCH = "org.ioswine.surface.action.LAUNCH";
        static final String ACTION_STOP = "org.ioswine.surface.action.STOP";
        static final String ACTION_STATUS = "org.ioswine.surface.action.STATUS";
        static final String ACTION_INPUT = "org.ioswine.surface.action.INPUT";
        static final String EXTRA_BUNDLE = "bundle", EXTRA_RENDERER = "renderer", EXTRA_SCREEN = "screen";
        static final String RUNTIME_DIR = "/data/local/tmp/ioswine";
        /** Broadcast result codes printed by am broadcast. */
        static final int RC_OK = 0, RC_REFUSED = 1, RC_INVALID = 2, RC_TIMEOUT = 3;

        /** "aidoku", "Aidoku", "Aidoku.app" and "RedditApp", "RedditApp.app" to a bundle name; null if invalid. */
        static String bundleFor(String arg) {
            if (arg == null) return null;
            String t = arg.trim();
            String stem = bundleStem(t);
            for (String name : APP_NAMES) if (name.equalsIgnoreCase(stem)) return name + ".app";
            String b = stem + ".app";
            return validBundleName(b) ? b : null;
        }

        /** Launch Settings: the current ones with optional renderer/screen overrides; null for an invalid value. */
        static Settings settingsFor(Settings current, String renderer, String screen, boolean scanoutBuild) {
            Settings s = current.copy();
            if (renderer != null && !renderer.trim().isEmpty()) {
                int r = indexOf(Settings.RENDERERS, renderer.trim().toLowerCase(Locale.ROOT));
                if (r < 0 || (r == Settings.RENDERER_GPU && !scanoutBuild)) return null;
                s.renderer = r;
            }
            if (screen != null && !screen.trim().isEmpty()) {
                String v = screen.trim().toLowerCase(Locale.ROOT);
                int sc = indexOf(Settings.SCREENS, v);
                if (sc < 0) for (int i = 0; i < Settings.SCREENS.length; i++) if (Settings.SCREENS[i].startsWith(v + "x")) sc = i;
                if (sc < 0) return null;
                s.screen = sc;
            }
            return s;
        }

        private static int indexOf(String[] values, String v) {
            for (int i = 0; i < values.length; i++) if (values[i].equals(v)) return i;
            return -1;
        }

        /** Why a launch of bundle cannot start now (the Launch tile's rules), or "" when it can. */
        static String refusal(Status s, String bundle, String launchingBundle, boolean purging) {
            if (!s.valid() || !s.bool("device.probed")) return "presenter not ready";
            String busy = stagedBusyReason(s, launchingBundle);
            if (!busy.isEmpty()) return busy;
            if (purging) return "Clearing caches…";
            int builtIn = builtInIndexForBundle(bundle);
            if (builtIn >= 0 ? !staged(s, APP_KEYS[builtIn]) : !otherBundles(s).contains(bundle))
                return bundle + " is not staged in the runtime";
            return "";
        }

        static String state(Status s, String launchingBundle) {
            if (s.bool("launcher.stopping")) return "stopping";
            if (s.guest()) return "running";
            if (s.bool("launcher.launching") || (launchingBundle != null && !launchingBundle.isEmpty()) ||
                    s.guestConnected() || s.sessionProcess()) return "launching";
            return s.bool("device.probed") ? "idle" : "probing";
        }

        /** One line of key=value pairs; values never contain spaces. sinceLaunchMs/firstFrameMs: since the
         *  last accepted LAUNCH, -1 when unknown or not yet. */
        static String statusLine(Status s, String launchingBundle, Settings settings, boolean viewer,
                                 long sinceLaunchMs, long firstFrameMs) {
            String app = activeGuestName(s, launchingBundle);
            if ("the running guest".equals(app)) app = "unknown";
            long pid = s.num("session.pid", 0);
            if (pid <= 0) pid = s.num("device.loaderPid", 0);
            int apps = 0;
            for (Object o : s.list("device.staged")) if (o instanceof String && validBundleName((String) o)) apps++;
            return "state=" + state(s, launchingBundle) + " app=" + token(app) +
                    " bundle=" + token(launchingBundle == null ? "" : launchingBundle) + " pid=" + pid +
                    " renderer=" + Settings.RENDERERS[settings.renderer] + " screen=" + Settings.SCREENS[settings.screen] +
                    " backend=" + token(backend(s)) + " frames=" + s.num("session.frames", 0) +
                    " scanoutFrame=" + s.num("scanout.lastFrame", 0) + " frameShown=" + (s.frameShown() ? 1 : 0) +
                    " fps=" + String.format(Locale.ROOT, "%.1f", s.fps()) + " ui=" + (viewer ? "viewer" : "launcher") +
                    " root=" + (s.bool("device.root") ? 1 : 0) + " probed=" + (s.bool("device.probed") ? 1 : 0) +
                    " apps=" + apps + " failure=" + token(s.str("launcher.failure")) +
                    " sinceLaunchMs=" + sinceLaunchMs + " firstFrameMs=" + firstFrameMs +
                    " points=" + points(s, settings) + " log=" + RUNTIME_DIR + "/last-run.log runLog=" + runLog(s);
        }

        /** Archived log of the current/last launch.sh run (written when it exits; suffix varies). */
        static String runLog(Status s) {
            long epoch = s.num("lastRun.startEpoch", 0);
            return epoch > 0 ? RUNTIME_DIR + "/runs/run-" + epoch + "*.log" : "-";
        }

        /** Guest screen scale ("1440x3200@4" -> 4): the running launch's, else the Settings'. */
        static int pointScale(Status s, Settings settings) {
            // Bundle launches (Apps grid, automation) bypass the core's launch record: its
            // screen is then a stale default, and the Settings in force are what launch.sh got.
            int k = s.bool("launch.known") ? scaleOf(s.str("launch.screen")) : 0;
            return k > 0 ? k : Math.max(1, scaleOf(Settings.SCREENS[settings.screen]));
        }

        private static int scaleOf(String screen) {
            int at = screen == null ? -1 : screen.lastIndexOf('@');
            if (at < 0) return 0;
            try {
                return Integer.parseInt(screen.substring(at + 1));
            } catch (NumberFormatException e) {
                return 0;
            }
        }

        /** The INPUT coordinate space in iOS points, "WxH", or "-" before HELLO. */
        static String points(Status s, Settings settings) {
            long cw = s.num("session.clientW", 0), ch = s.num("session.clientH", 0);
            int k = pointScale(s, settings);
            return cw > 0 && ch > 0 ? (cw / k) + "x" + (ch / k) : "-";
        }

        /** Guest coordinates (unit: "points" default, "px" client pixels, "norm" 0..1) to SurfaceView-local
         *  pixels through the mapping's destination rect, the inverse of the touch path's mapping.
         *  null without a mapping or for a point outside the guest screen. */
        static float[] toSurface(Status s, int scale, String unit, float x, float y) {
            if (!s.bool("presenter.mapping.valid") || Float.isNaN(x) || Float.isNaN(y)) return null;
            double cw = s.num("session.clientW", 0), ch = s.num("session.clientH", 0);
            double mx = s.num("presenter.mapping.x", 0), my = s.num("presenter.mapping.y", 0);
            double mw = s.num("presenter.mapping.w", 0), mh = s.num("presenter.mapping.h", 0);
            if (cw <= 0 || ch <= 0 || mw <= 0 || mh <= 0) return null;
            double cx, cy;
            if ("px".equals(unit)) { cx = x; cy = y; }
            else if ("norm".equals(unit)) { cx = x * cw; cy = y * ch; }
            else if (unit == null || unit.isEmpty() || "points".equals(unit)) { cx = x * scale; cy = y * scale; }
            else return null;
            if (cx < 0 || cy < 0 || cx > cw || cy > ch) return null;
            // Keep the far edge inside the destination rect (screen->client clamps the same way).
            return new float[]{(float) Math.min(mx + cx * mw / cw, mx + mw - 0.5),
                    (float) Math.min(my + cy * mh / ch, my + mh - 0.5)};
        }

        static final int DOWN = 0, UP = 1, MOVE = 2; // MotionEvent.ACTION_*

        /** An injected one-finger gesture: event times (ms from DOWN), actions and surface points. */
        static final class Gesture {
            final long[] t;
            final int[] action;
            final float[] x, y;
            Gesture(int n) { t = new long[n]; action = new int[n]; x = new float[n]; y = new float[n]; }
            int size() { return t.length; }
            long durationMs() { return t[t.length - 1]; }
            private void set(int i, long ms, int a, float px, float py) { t[i] = ms; action[i] = a; x[i] = px; y[i] = py; }
        }

        static final long MOVE_STEP_MS = 8, SCROLL_HOLD_MS = 120, MAX_GESTURE_MS = 5000;

        /** tap: DOWN, UP after ms (default 60). swipe: DOWN, a MOVE every 8 ms to b over ms (default 300),
         *  UP at b (a fast swipe flings). scroll: the same drag, then held still before UP (no fling).
         *  null for an unknown op or out-of-range duration. */
        static Gesture gesture(String op, float[] a, float[] b, long ms) {
            if (a == null) return null;
            if ("tap".equals(op)) {
                long hold = ms < 0 ? 60 : ms;
                if (hold < 1 || hold > MAX_GESTURE_MS) return null;
                Gesture g = new Gesture(2);
                g.set(0, 0, DOWN, a[0], a[1]);
                g.set(1, hold, UP, a[0], a[1]);
                return g;
            }
            boolean scroll = "scroll".equals(op);
            if (b == null || !(scroll || "swipe".equals(op))) return null;
            long dur = ms < 0 ? 300 : ms;
            if (dur < MOVE_STEP_MS || dur > MAX_GESTURE_MS) return null;
            int steps = (int) Math.max(2, dur / MOVE_STEP_MS);
            Gesture g = new Gesture(steps + 2 + (scroll ? 1 : 0));
            g.set(0, 0, DOWN, a[0], a[1]);
            for (int i = 1; i <= steps; i++) {
                float f = (float) i / steps;
                g.set(i, dur * i / steps, MOVE, a[0] + (b[0] - a[0]) * f, a[1] + (b[1] - a[1]) * f);
            }
            int n = steps + 1;
            if (scroll) g.set(n++, dur + SCROLL_HOLD_MS, MOVE, b[0], b[1]);
            g.set(n, g.t[n - 1] + (scroll ? MOVE_STEP_MS : 0), UP, b[0], b[1]);
            return g;
        }

        static String token(String v) {
            if (v == null || v.isEmpty()) return "-";
            String t = v.trim().replaceAll("\\s+", "_");
            return t.length() > 120 ? t.substring(0, 120) : t;
        }
    }

    /** All apps to display in the unified Apps tab: built-in apps plus every valid discovered .app bundle. */
    static List<String> allBundles(Status s) {
        List<String> out = new ArrayList<>();
        for (String name : APP_NAMES) out.add(name + ".app");
        for (Object o : s.list("device.staged")) {
            if (!(o instanceof String)) continue;
            String b = (String) o;
            if (!validBundleName(b) || out.contains(b)) continue;
            out.add(b);
        }
        return out;
    }

    /** Unified card state for any app bundle (built-in or discovered .app). */
    static int bundleState(Status s, String bundle, String launchingBundle) {
        int builtIn = builtInIndexForBundle(bundle);
        if (builtIn >= 0) {
            int st = appState(s, APP_KEYS[builtIn]);
            if ((st == STATE_READY || st == STATE_STOPPED) && launchingBundle != null && !launchingBundle.isEmpty())
                return STATE_BUSY;
            return st;
        }
        boolean active = bundle != null && bundle.equals(launchingBundle);
        boolean stopping = s.bool("launcher.stopping");
        boolean connected = s.guestConnected();
        if (active) {
            if (stopping) return STATE_STOPPING;
            if (connected) return STATE_RUNNING;
            return STATE_LAUNCHING;
        }
        if (connected || s.bool("launcher.launching") || s.sessionProcess() ||
                (launchingBundle != null && !launchingBundle.isEmpty())) {
            return STATE_BUSY;
        }
        return STATE_READY;
    }

    private static int stateSortRank(int st) {
        if (st == STATE_RUNNING) return 0;
        if (st == STATE_LAUNCHING || st == STATE_STOPPING) return 1;
        if (st == STATE_MISSING) return 3;
        return 2;
    }

    /** Unified app list sorted running-first, then installed apps alphabetically by display name, missing last. */
    static List<String> sortedApps(Status s, String launchingBundle, Map<String, BundleDetails> details) {
        List<String> list = allBundles(s);
        list.sort((a, b) -> {
            int ra = stateSortRank(bundleState(s, a, launchingBundle));
            int rb = stateSortRank(bundleState(s, b, launchingBundle));
            if (ra != rb) return Integer.compare(ra, rb);
            String na = displayNameForBundle(a, details);
            String nb = displayNameForBundle(b, details);
            int cmp = na.compareToIgnoreCase(nb);
            return cmp != 0 ? cmp : a.compareToIgnoreCase(b);
        });
        return list;
    }

    static String displayNameForBundle(String bundle, Map<String, BundleDetails> details) {
        int builtIn = builtInIndexForBundle(bundle);
        if (builtIn >= 0) return APP_NAMES[builtIn];
        if (details != null) {
            BundleDetails d = details.get(bundle);
            if (d != null && d.name != null && !d.name.isEmpty()) return d.name;
        }
        return bundleStem(bundle);
    }

    static String bundleLaunchCommand(String bundle, Settings settings, boolean twoCreditBuild, boolean gpuCandidate) {
        if (!validBundleName(bundle)) throw new IllegalArgumentException("Invalid bundle name");
        return "export " + settings.launchEnv(twoCreditBuild, gpuCandidate) +
                "; exec /data/local/tmp/ioswine/launch.sh --bundle " + bundle;
    }

    static String bundlePurgeCommand(String helperPath, String bundle) {
        if (helperPath == null || helperPath.isEmpty() || helperPath.contains("'"))
            throw new IllegalArgumentException("Invalid helper path");
        if (!validBundleName(bundle)) throw new IllegalArgumentException("Invalid bundle name");
        return "exec '" + helperPath + "' purge " + bundle;
    }

    static long parsePurgedKb(String output) {
        if (output == null || output.isEmpty()) return -1;
        for (String line : output.split("\n")) {
            if (line.startsWith("PURGED_KB=")) {
                try { return Long.parseLong(line.substring(10).trim()); }
                catch (NumberFormatException ignored) { return -1; }
            }
        }
        return -1;
    }

    static final class BundleDetails {
        String name, id = "";
        long appKb = -1, privateKb = -1, cacheKb = -1;

        BundleDetails(String bundle, String output) {
            name = bundle.substring(0, bundle.length() - 4);
            for (String line : output.split("\n")) {
                int split = line.indexOf('=');
                if (split < 1 || split == line.length() - 1) continue;
                String value = line.substring(split + 1);
                try {
                    switch (line.substring(0, split)) {
                        case "NAME": name = value; break;
                        case "ID": id = value; break;
                        case "BUNDLE_KB": appKb = Long.parseLong(value); break;
                        case "PRIVATE_KB": privateKb = Long.parseLong(value); break;
                        case "PURGEABLE_KB": cacheKb = Long.parseLong(value); break;
                        default: break;
                    }
                } catch (NumberFormatException ignored) { /* unavailable measurement */ }
            }
        }

        boolean measured() { return appKb >= 0 || privateKb >= 0 || cacheKb >= 0; }

        String storage() {
            return !measured() ? "" :
                    "App " + kb(appKb) + " · Data " + kb(privateKb) + " · Cache " + kb(cacheKb);
        }
    }

    static String backend(Status s) {
        if (s.gpuLive()) return "GPU Vulkan Turnip";
        if (s.gpuSession()) return "GPU Vulkan Turnip requested, no buffer yet";
        if (s.guest()) return "CPU Classic";
        return "Idle";
    }

    // ------------------------------------------------------------------
    // Viewer: first frame
    // ------------------------------------------------------------------

    static final int VIEW_LIVE = 0, VIEW_WAITING = 1, VIEW_STALLED = 2, VIEW_NO_GUEST = 3;
    static final String[] VIEW_PHASES = {"live", "waiting", "stalled", "no guest"};
    /** How long the viewer waits for a first real frame before it says so and offers a way out. */
    static final long FIRST_FRAME_LIMIT_MS = 20000;

    /** What the viewer shows, given how long it has been in front without a real frame. */
    static int viewerPhase(Status s, long waitedMs) {
        if (!s.guestConnected()) return VIEW_NO_GUEST;
        if (s.frameShown()) return VIEW_LIVE;
        return waitedMs >= FIRST_FRAME_LIMIT_MS ? VIEW_STALLED : VIEW_WAITING;
    }

    /** "Aidoku · PID 28411", or "Unknown guest · PID 28411" when the core does not know the app. */
    static String guestLabel(Status s) {
        int i = appIndex(s.guestApp());
        long pid = s.num("session.pid", 0);
        return (i >= 0 ? APP_NAMES[i] : "Unknown guest") + (pid > 0 ? " · PID " + pid : " · PID unknown");
    }

    /** Why no frame is on screen, from what the core reports. */
    static String frameWaitReason(Status s) {
        if (!s.guestConnected()) return "The guest disconnected.";
        if (!s.guest()) return "The guest connected and has not sent HELLO yet.";
        if (s.gpuSession()) {
            return s.bool("scanout.active") ? "GPU scanout is attached; the helper has not delivered a buffer yet."
                    : "The GPU helper has not attached to this viewer yet.";
        }
        return "The guest has not drawn its first CPU frame yet.";
    }

    /** What the viewer shows now: "GPU · 60fps", "GPU paused while covered" or "no frame yet". */
    static String frameState(Status s) {
        if (s.frameShown()) return (s.gpuLive() ? "GPU" : "CPU") + " · " + fpsText(s.fps());
        if (s.gpuSession() && !s.bool("presenter.viewerVisible")) return "GPU paused while covered";
        return "no frame yet";
    }

    static String frameWaitTitle(int phase) { return frameWaitTitle(phase, WAIT_COLD); }

    /** Why the viewer is waiting: a cold launch, a guest resuming after another screen, or a browser bridge. */
    static final int WAIT_COLD = 0, WAIT_RESUME = 1, WAIT_BROWSER = 2, WAIT_SIGN_IN = 3;
    /** A resuming guest usually redraws within this; until then the viewer shows nothing over its surface. */
    static final long RESUME_QUIET_MS = 400;

    static String frameWaitTitle(int phase, int context) {
        if (phase == VIEW_STALLED) return "No frames yet";
        if (phase == VIEW_NO_GUEST) return "Guest disconnected";
        switch (context) {
            case WAIT_BROWSER: return "Opening browser\u2026";
            case WAIT_SIGN_IN: return "Signing in via browser\u2026";
            case WAIT_RESUME: return "Resuming app\u2026";
            default: return "Waiting for first frame";
        }
    }

    /** Whether the waiting card covers the viewer: never once a frame is live, and not during a short resume. */
    static boolean frameWaitVisible(int phase, int context, long waitedMs) {
        if (phase == VIEW_LIVE) return false;
        return !(phase == VIEW_WAITING && context == WAIT_RESUME && waitedMs < RESUME_QUIET_MS);
    }

    static String frameWaitDetail(Status s, int phase, long waitedMs) {
        if (phase == VIEW_NO_GUEST) return "Return to Apps to launch or import.";
        String text = guestLabel(s) + ". " + frameWaitReason(s);
        if (phase == VIEW_STALLED) {
            // Coarse on purpose: the card is a live region, and a per-second count would be read out every second.
            String waited = waitedMs < 60000 ? (FIRST_FRAME_LIMIT_MS / 1000) + " s" : (waitedMs / 60000) + " min";
            text += " Nothing arrived for over " + waited + ". Check Status and its logs, go back to Apps "
                    + "(the guest keeps running), or stop the guest.";
        }
        return text;
    }

    static String credits(long credits) {
        if (credits == 2) return "2-credit · 3 AHBs";
        if (credits == 1) return "1-credit · 2 AHBs";
        return "—";
    }

    /** "1440p" from a guest width. */
    static String resolution(long width) { return width > 0 ? width + "p" : "—"; }

    static String fpsText(double fps) {
        return fps < 0.5 ? "idle" : String.format(Locale.ROOT, "%.0ffps", fps);
    }

    /** The viewer's Live Status Pill, e.g. "GPU · 60fps · 2C · 1440p". */
    static String pill(Status s, boolean compact) { return pill(s, compact, viewerPhase(s, 0)); }

    static String pill(Status s, boolean compact, int phase) {
        if (phase == VIEW_WAITING || phase == VIEW_STALLED) {
            String wait = phase == VIEW_STALLED ? "no frames yet" : "waiting for first frame";
            return compact ? wait : (s.gpuSession() ? "GPU" : "CPU") + " · " + wait;
        }
        if (!s.guest()) {
            if (s.bool("launcher.launching")) return "Starting…";
            return s.valid() ? "No guest" : "Presenter starting";
        }
        String fps = fpsText(s.fps());
        if (compact) return fps;
        boolean gpu = s.gpuLive();
        StringBuilder b = new StringBuilder(gpu ? "GPU" : "CPU").append(" · ").append(fps);
        if (gpu && s.num("scanout.credits", 0) > 0) b.append(" · ").append(s.num("scanout.credits", 0)).append('C');
        b.append(" · ").append(resolution(s.num("session.clientW", 0)));
        return b.toString();
    }

    /** Deterministic accessibility text for the pill. */
    static String pillDescription(Status s) { return pillDescription(s, viewerPhase(s, 0)); }

    static String pillDescription(Status s, int phase) {
        if (!s.guestConnected()) return "Live status: " + pill(s, false, phase);
        if (!s.frameShown()) return "Live status: " + pill(s, false, phase) + ", " + guestLabel(s);
        boolean gpu = s.gpuLive();
        return String.format(Locale.ROOT, "Live status: %s, %.0f frames per second, %s, %d by %d",
                gpu ? "GPU" : "CPU", s.fps(), gpu ? s.num("scanout.credits", 0) + " credits" : "no scanout",
                s.num("session.clientW", 0), s.num("session.clientH", 0));
    }

    static String kb(long kb) {
        if (kb < 0) return "—";
        if (kb >= 1024L * 1024L) return String.format(Locale.ROOT, "%.2f GB", kb / (1024.0 * 1024.0));
        if (kb >= 1024L) return String.format(Locale.ROOT, "%.1f MB", kb / 1024.0);
        return kb + " KB";
    }

    static String duration(long seconds) {
        if (seconds < 0) return "—";
        if (seconds < 60) return seconds + "s";
        if (seconds < 3600) return String.format(Locale.ROOT, "%dm %02ds", seconds / 60, seconds % 60);
        return String.format(Locale.ROOT, "%dh %02dm", seconds / 3600, (seconds % 3600) / 60);
    }

    /** Log is the current attempt's bounded tail (empty before launch.sh replaces the old log). */
    static String launchStage(Status s, String log, long seconds) {
        String text = log.toLowerCase(Locale.ROOT);
        String stage = "Starting launcher…";
        boolean hasCurrentMeta = !log.isEmpty() && s.num("lastRun.startEpoch", 0) > 0;
        boolean trustReady = text.contains("trustd broker active") || (hasCurrentMeta && s.bool("lastRun.trustdActive"));
        if (s.guestConnected() && !s.frameShown()) stage = "Waiting for first frame…";
        else if (!trustReady && (s.bool("device.trustdRunning") || text.contains("trust-broker:") || text.contains("[trust-launch]")))
            stage = "Starting Apple trustd…";
        else if (trustReady || text.contains("[dyld]") || s.bool("device.loaderRunning")) stage = "Loading iOS app…";
        else if (s.bool("device.metalHelperRunning") || text.contains("classic gpu scanout requested") || text.contains("iwm1 listening") ||
                (hasCurrentMeta && s.bool("lastRun.gpu")))
            stage = "Starting Vulkan GPU helper…";
        for (String line : log.split("\n")) {
            String clean = line.trim();
            if (clean.startsWith("[stage]") && clean.length() > 7 && !s.guestConnected()) stage = clean.substring(7).trim();
            else if (launchDiagnostic(clean)) stage = clean;
            else if (clean.startsWith("=== ioswine launch exit=")) stage = clean.replace("===", "").trim();
        }
        long pid = s.num("device.loaderPid", 0);
        if (pid <= 0 && s.guestConnected()) pid = s.num("session.pid", 0);
        return stage + " (" + duration(Math.max(0, seconds)) + (pid > 0 ? " · PID " + pid : "") + ")";
    }

    private static boolean launchDiagnostic(String line) {
        String lower = line.toLowerCase(Locale.ROOT);
        return lower.startsWith("launch.sh:") || lower.contains("fatal:") || lower.startsWith("error:") ||
                lower.contains("timed out") || lower.contains("timeout:") || lower.contains(" failed") || lower.contains("sigsegv");
    }

    static String launchFailure(int exit, long seconds, String output, String log) {
        String reason = "";
        for (String line : log.split("\n")) if (launchDiagnostic(line)) reason = line.trim();
        for (String line : output.split("\n")) if (!line.trim().isEmpty()) reason = line.trim();
        return "Failed (" + (exit < 0 ? "launcher unavailable" : "exit " + exit) + " · " + duration(seconds) + ")" +
                (reason.isEmpty() ? "" : " · " + reason.substring(0, Math.min(180, reason.length())));
    }

    static String count(long n) { return String.format(Locale.US, "%,d", n); }

    static String shortHex(String hex) {
        return hex == null || hex.length() < 12 ? (hex == null || hex.isEmpty() ? "—" : hex) : hex.substring(0, 12) + "…";
    }

    // ------------------------------------------------------------------
    // Live log filters
    // ------------------------------------------------------------------

    static final int LOG_ALL = 0, LOG_CA = 1, LOG_HELPER = 2, LOG_ERRORS = 3;
    static final String[] LOG_FILTERS = {"All", "CA-Layers", "Helper", "Errors"};
    private static final String[] CA_WORDS = {"ca_layer", "ca-layer", "calayer", "ca layer", "carender", "layer scene", "scene"};
    private static final String[] HELPER_WORDS = {"helper", "metal", "iwm", "iwc1", "scanout", "turnip", "vulkan",
            "trust", "gles", "audio"};
    private static final String[] ERROR_WORDS = {"sigsegv", "sigabrt", "sigbus", "sigill", "sigsys", "fatal", "panic",
            "abort", "segmentation fault", "unimplemented", "killed", "assertion", "error", "failed", "launch.sh:"};

    static List<String> filterLog(String tail, int filter) {
        List<String> out = new ArrayList<>();
        if (tail == null || tail.isEmpty()) return out;
        String[] words = filter == LOG_CA ? CA_WORDS : filter == LOG_HELPER ? HELPER_WORDS
                : filter == LOG_ERRORS ? ERROR_WORDS : null;
        for (String line : tail.split("\n", -1)) {
            if (line.isEmpty()) continue;
            if (words == null) { out.add(line); continue; }
            String lower = line.toLowerCase(Locale.ROOT);
            for (String w : words) {
                if (lower.contains(w)) { out.add(line); break; }
            }
        }
        return out;
    }
}
