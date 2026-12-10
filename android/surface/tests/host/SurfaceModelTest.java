package org.ioswine.surface;

import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Paths;
import java.util.HashMap;
import java.util.List;
import java.util.Map;

/** Host JDK test of the presenter's Settings, launch arguments, JSON and labels. */
public final class SurfaceModelTest {
    private static int checks, failures;

    private static void check(boolean ok, String what) {
        checks++;
        if (!ok) {
            failures++;
            System.out.println("FAIL " + what);
        }
    }

    private static void eq(Object want, Object got, String what) {
        check(want == null ? got == null : want.equals(got), what + ": want <" + want + "> got <" + got + ">");
    }

    public static void main(String[] args) throws Exception {
        settings();
        json();
        status(args.length > 0 ? new String(Files.readAllBytes(Paths.get(args[0])), StandardCharsets.US_ASCII) : null);
        firstFrame();
        launchProgress();
        logs();
        automation();
        System.out.println("SurfaceModelTest: " + checks + " checks, " + failures + " failures");
        if (failures != 0) System.exit(1);
    }

    private static void launchProgress() {
        SurfaceModel.Status empty = SurfaceModel.Status.EMPTY;
        SurfaceModel.Status process = SurfaceModel.Status.parse("{\"device\":{\"loaderRunning\":true,\"loaderPid\":24560}}");
        eq("Starting launcher… (3s)", SurfaceModel.launchStage(empty, "", 3), "launcher");
        eq("Starting Vulkan GPU helper… (5s)", SurfaceModel.launchStage(empty, "IWM1 listening", 5), "helper socket");
        eq("Starting Apple trustd… (8s)", SurfaceModel.launchStage(empty, "[trust-launch] begin", 8), "trust launch");
        eq("Loading iOS app… (12s · PID 24560)", SurfaceModel.launchStage(process, "trust-broker: start\ntrustd broker active", 12), "trust ready");
        eq("Loading iOS app… (12s)", SurfaceModel.launchStage(empty, "[dyld]", 12), "dyld");
        eq("Waiting for first frame… (1m 01s · PID 20)", SurfaceModel.launchStage(
                SurfaceModel.Status.parse("{\"session\":{\"connected\":true,\"pid\":20}}"), "", 61), "connected before frame");
        eq("Checking files (0s)", SurfaceModel.launchStage(empty, "[stage] Checking files", -1), "explicit stage");
        // launch.sh retries a fast-failing trustd broker / the broker restarts a stalled daemon.
        eq("Restarting Apple trustd (start stalled)… (9s)", SurfaceModel.launchStage(empty,
                "trust-broker: start\ntrustd daemon start stalled; broker restarted it\n"
                + "[stage] Restarting Apple trustd (start stalled)…", 9), "trustd restart stage");
        eq("Loading iOS app… (14s)", SurfaceModel.launchStage(empty,
                "[stage] Restarting Apple trustd…\ntrustd broker active\n[stage] Loading iOS app…", 14), "after restart");
        eq("trustd readiness timed out: pending=daemon-bridge broker=7 daemon=9 polls=420 (31s)",
                SurfaceModel.launchStage(empty, "[stage] Restarting Apple trustd…\n"
                        + "trustd readiness timed out: pending=daemon-bridge broker=7 daemon=9 polls=420", 31), "trustd timeout");
        eq("launch.sh: timed out (40s)", SurfaceModel.launchStage(empty, "launch.sh: timed out", 40), "timeout");
        eq("Failed (exit 1 · 40s) · trustd timed out", SurfaceModel.launchFailure(1, 40, "", "trustd timed out"), "persistent failure");
    }

    private static void settings() {
        SurfaceModel.Settings gpu = SurfaceModel.Settings.defaults(true);
        eq(SurfaceModel.Settings.RENDERER_GPU, gpu.renderer, "GPU beta defaults to GPU Classic");
        check(gpu.twoCredits && gpu.keepScreenOn && gpu.statusBar && !gpu.liquidGlass && gpu.trustd, "GPU beta defaults");
        eq("IOSWINE_RENDERER=gpu IOSWINE_SCREEN=1440x3200@4 IOSWINE_SCANOUT_CREDITS=2 IOSWINE_LIQUID_GLASS=0 "
                + "IOSWINE_TRUSTD=1 IOSWINE_YATTEE_PLAYBACK=0 IOSWINE_CLIPBOARD_BRIDGE=0", gpu.launchEnv(true, true), "GPU env");
        eq("IOSWINE_RENDERER=gpu IOSWINE_SCREEN=1440x3200@4 IOSWINE_SCANOUT_CREDITS=1 IOSWINE_LIQUID_GLASS=0 "
                + "IOSWINE_TRUSTD=1 IOSWINE_YATTEE_PLAYBACK=0 IOSWINE_CLIPBOARD_BRIDGE=0", gpu.launchEnv(false, true),
                "one credit without a two-credit APK");
        SurfaceModel.Settings cpu = SurfaceModel.Settings.defaults(false);
        eq(SurfaceModel.Settings.RENDERER_CPU, cpu.renderer, "classic APK defaults to CPU");
        check(!cpu.twoCredits && !cpu.trustd, "classic APK keeps its original defaults");

        // Glass is CPU-only; credits and Yattee playback are GPU-only.
        SurfaceModel.Settings s = gpu.copy();
        s.liquidGlass = true;
        s.screen = SurfaceModel.Settings.SCREEN_1080;
        s.trustd = s.playback = s.clipboard = true;
        eq("[0, 1, 2, 0, 1, 1, 1]", java.util.Arrays.toString(s.launchArgs(true, true)), "GPU args drop glass");
        eq("[0, 1, 2, 0, 1, 0, 0]", java.util.Arrays.toString(s.launchArgs(true, false)),
                "no playback or clipboard request without a selected GPU candidate");
        s.renderer = SurfaceModel.Settings.RENDERER_CPU;
        eq("[1, 1, 1, 1, 1, 0, 0]", java.util.Arrays.toString(s.launchArgs(true, true)), "CPU drops GPU-only options");
        eq("IOSWINE_RENDERER=cpu IOSWINE_SCREEN=1080x2400@3 IOSWINE_SCANOUT_CREDITS=1 IOSWINE_LIQUID_GLASS=1 "
                + "IOSWINE_TRUSTD=1 IOSWINE_YATTEE_PLAYBACK=0 IOSWINE_CLIPBOARD_BRIDGE=0", s.launchEnv(true, true), "CPU env");

        // Round trip through the SharedPreferences map, and validation of junk.
        s.compactPill = true;
        s.statusBar = false;
        s.clipboard = true;
        SurfaceModel.Settings back = SurfaceModel.Settings.fromMap(s.toMap(), true);
        eq(s.toJson(), back.toJson(), "settings round trip");
        Map<String, Object> junk = new HashMap<>();
        junk.put("renderer", "gpu; touch /x");
        junk.put("screen", "4096x4096@9");
        junk.put("twoCredits", "yes");
        junk.put("trustd", 1);
        junk.put("playback", Boolean.TRUE);
        junk.put("unknown", "ignored");
        SurfaceModel.Settings v = SurfaceModel.Settings.fromMap(junk, true);
        eq(SurfaceModel.Settings.RENDERER_GPU, v.renderer, "invalid renderer falls back");
        eq(SurfaceModel.Settings.SCREEN_1440, v.screen, "invalid screen falls back");
        check(v.twoCredits && v.trustd && v.playback, "invalid values fall back to beta defaults");
        junk.put("trustd", Boolean.FALSE);
        check(!SurfaceModel.Settings.fromMap(junk, true).trustd, "preserve a saved HTTPS opt-out");
        junk.put("renderer", "gpu");
        eq(SurfaceModel.Settings.RENDERER_CPU, SurfaceModel.Settings.fromMap(junk, false).renderer,
                "a classic APK can never launch GPU");
        eq(SurfaceModel.Settings.defaults(true).toJson(), SurfaceModel.Settings.fromMap(null, true).toJson(), "no prefs");

        SurfaceModel.Settings safe = s.safeMode();
        eq("IOSWINE_RENDERER=cpu IOSWINE_SCREEN=1440x3200@4 IOSWINE_SCANOUT_CREDITS=1 IOSWINE_LIQUID_GLASS=0 "
                + "IOSWINE_TRUSTD=0 IOSWINE_YATTEE_PLAYBACK=0 IOSWINE_CLIPBOARD_BRIDGE=0", safe.launchEnv(true, true), "safe mode env");
        check(!safe.clipboard && !safe.playback && !safe.timing && !safe.vote60 && safe.compactPill && !safe.statusBar,
                "safe mode keeps viewer preferences, drops experiments");
        check(s.trustd && s.clipboard, "safe mode returns a copy");
    }

    private static void json() {
        Object v = SurfaceModel.Json.parse(" {\"a\":[1,-2.5,true,false,null,\"x\\u00e9\\n\\\"\"],\"b\":{}} ");
        eq("{\"a\":[1,-2.50,true,false,null,\"x\\u00e9\\u000a\\\"\"],\"b\":{}}", SurfaceModel.Json.write(v), "JSON round trip");
        for (String bad : new String[]{"", "{", "{\"a\"}", "[1,]", "{\"a\":1}x", "\"\u0001\"", "{\"a\":tru}", "-"}) {
            boolean threw = false;
            try { SurfaceModel.Json.parse(bad); } catch (IllegalArgumentException e) { threw = true; }
            check(threw, "rejects " + bad);
        }
        StringBuilder deep = new StringBuilder();
        for (int i = 0; i < 64; i++) deep.append('[');
        boolean threw = false;
        try { SurfaceModel.Json.parse(deep.toString()); } catch (IllegalArgumentException e) { threw = true; }
        check(threw, "bounded nesting");
        eq("\"\\u201cq\\u201d\"", SurfaceModel.Json.quote("\u201cq\u201d"), "ASCII quoting");
        check(!SurfaceModel.Status.parse("not json").valid(), "invalid snapshot is empty");
        check(!SurfaceModel.Status.parse(null).valid(), "missing snapshot is empty");
    }

    private static String state(String session, String scanout, String extra) {
        return "{\"schema\":1,\"build\":{\"scanout\":true,\"twoCredits\":true,\"timing\":true},"
                + "\"presenter\":{\"listening\":true,\"viewerVisible\":true},"
                + "\"session\":" + session + ",\"scanout\":" + scanout
                + ",\"launcher\":{\"idle\":false,\"launching\":false,\"stopping\":false,\"status\":\"\"}"
                + ",\"device\":{\"probed\":true,\"root\":true,\"loaderRunning\":true,"
                + "\"staged\":[\"Aidoku.app\",\"Feather.app\",\"Other.app\"]}"
                + ",\"lastRun\":{\"known\":true,\"app\":\"aidoku\",\"exit\":0,\"gpu\":true}" + extra + "}";
    }

    private static void status(String nativeSample) {
        SurfaceModel.Status gpu = SurfaceModel.Status.parse(state(
                "{\"hello\":true,\"app\":\"aidoku\",\"appName\":\"Aidoku\",\"clientW\":1440,\"clientH\":3200,\"fps\":0.0}",
                "{\"active\":true,\"credits\":2,\"fps\":59.6,\"submitted\":1200,\"lastFrame\":1200}", ""));
        eq("GPU · 60fps · 2C · 1440p", SurfaceModel.pill(gpu, false), "GPU pill");
        eq("60fps", SurfaceModel.pill(gpu, true), "compact pill");
        eq("Live status: GPU, 60 frames per second, 2 credits, 1440 by 3200", SurfaceModel.pillDescription(gpu),
                "pill accessibility");
        eq("GPU Vulkan Turnip", SurfaceModel.backend(gpu), "GPU backend");
        eq(SurfaceModel.STATE_RUNNING, SurfaceModel.appState(gpu, "aidoku"), "running card");
        eq(SurfaceModel.STATE_BUSY, SurfaceModel.appState(gpu, "feather"), "other card busy");
        eq(SurfaceModel.STATE_MISSING, SurfaceModel.appState(gpu, "yattee"), "unstaged card");
        eq("[Other.app]", SurfaceModel.otherBundles(gpu).toString(), "additional staged bundles");
        SurfaceModel.Settings settings = SurfaceModel.Settings.defaults(true);
        SurfaceModel.BundleDetails details = new SurfaceModel.BundleDetails("Reader.app",
                "NAME=Reader 本\nID=org.example.reader\nBUNDLE_KB=4096\nPRIVATE_KB=12\nPURGEABLE_KB=bad\n");
        eq("Reader 本", details.name, "display name");
        eq("org.example.reader", details.id, "identifier");
        eq("App 4.0 MB · Data 12 KB · Cache —", details.storage(), "dynamic storage readings");
        eq("Reader", new SurfaceModel.BundleDetails("Reader.app", "").name, "missing display name");
        eq("export " + settings.launchEnv(true, true) + "; exec /data/local/tmp/ioswine/launch.sh --bundle RedditApp.app",
                SurfaceModel.bundleLaunchCommand("RedditApp.app", settings, true, true), "dynamic GPU launch");
        for (String invalid : new String[]{"../foo.app", "foo;bar.app", "a/b.app", "a..b.app", ".app", "-x.app"}) {
            try {
                SurfaceModel.bundleLaunchCommand(invalid, settings, true, true);
                throw new AssertionError(invalid);
            } catch (IllegalArgumentException expected) { /* cannot become a root command */ }
        }

        SurfaceModel.Status cpu = SurfaceModel.Status.parse(state(
                "{\"hello\":true,\"app\":\"feather\",\"clientW\":1080,\"clientH\":2400,\"fps\":0.2,\"frames\":42}",
                "{\"active\":false}", "").replace("\"gpu\":true", "\"gpu\":false"));
        eq("CPU · idle · 1080p", SurfaceModel.pill(cpu, false), "CPU idle pill");
        eq("CPU Classic", SurfaceModel.backend(cpu), "CPU backend");

        SurfaceModel.Status idle = SurfaceModel.Status.parse(state("{\"hello\":false}", "{\"active\":false}", "")
                .replace("\"loaderRunning\":true", "\"loaderRunning\":false").replace("\"idle\":false", "\"idle\":true"));
        eq("No guest", SurfaceModel.pill(idle, false), "idle pill");
        eq(SurfaceModel.STATE_STOPPED, SurfaceModel.appState(idle, "aidoku"), "last app stopped");
        eq(SurfaceModel.STATE_READY, SurfaceModel.appState(idle, "feather"), "ready card");
        eq("Presenter starting", SurfaceModel.pill(SurfaceModel.Status.EMPTY, false), "no snapshot pill");

        eq("2-credit · 3 AHBs", SurfaceModel.credits(2), "credits label");
        eq("1.50 GB", SurfaceModel.kb(1572864), "GB");
        eq("12.3 MB", SurfaceModel.kb(12595), "MB");
        eq("—", SurfaceModel.kb(-1), "unknown size");
        eq("1h 02m", SurfaceModel.duration(3720), "duration");
        eq("0123456789ab…", SurfaceModel.shortHex("0123456789abcdef"), "short hex");

        // Status.get() fast path: single-key, nested, missing, non-map intermediate, empty/null.
        eq(1L, gpu.get("schema"), "single-segment lookup");
        eq(true, gpu.get("scanout.active"), "two-segment lookup");
        eq(null, gpu.get("scanout.missing"), "missing leaf");
        eq(null, gpu.get("scanout.active.deeper"), "non-map intermediate");
        eq(null, gpu.get(""), "empty path");
        eq(null, gpu.get(null), "null path");

        // Newly installed staged apps discoverable & launchable cleanly.
        String stagedMany = state("{\"hello\":false}", "{\"active\":false}", "")
                .replace("\"staged\":[\"Aidoku.app\",\"Feather.app\",\"Other.app\"]",
                        "\"staged\":[\"Aidoku.app\",\"Yattee.app\",\"Feather.app\",\"AIDA64.app\",\"SpeedTest.app\",\"Claude.app\",\"Reddit.app\",\"Telegram.app\"]");
        SurfaceModel.Status many = SurfaceModel.Status.parse(stagedMany);
        eq("[AIDA64.app, SpeedTest.app, Claude.app, Reddit.app, Telegram.app]",
                SurfaceModel.otherBundles(many).toString(), "newly installed staged apps");
        for (String bundle : SurfaceModel.otherBundles(many)) {
            check(SurfaceModel.bundleLaunchCommand(bundle, settings, true, true).endsWith("--bundle " + bundle),
                    "launch command for " + bundle);
        }

        // Staged app busy reasons and active guest identification.
        eq("Telegram", SurfaceModel.bundleStem("Telegram.app"), "bundle stem");
        eq("", SurfaceModel.bundleStem(null), "null bundle stem");
        eq("Aidoku", SurfaceModel.activeGuestName(gpu, null), "running Aidoku name");
        eq("Stop Aidoku first", SurfaceModel.stagedBusyReason(gpu, null), "busy reason when Aidoku running");
        eq("", SurfaceModel.stagedBusyReason(idle, null), "no busy reason when idle");
        eq("Telegram", SurfaceModel.activeGuestName(idle, "Telegram.app"), "launching staged bundle name");
        eq("Stop Telegram first", SurfaceModel.stagedBusyReason(idle, "Telegram.app"), "busy reason when staged bundle launching");
        SurfaceModel.Status stopping = SurfaceModel.Status.parse(state("{\"hello\":true,\"app\":\"aidoku\"}", "{\"active\":false}", "")
                .replace("\"stopping\":false", "\"stopping\":true"));
        eq("Stopping current guest…", SurfaceModel.stagedBusyReason(stopping, null), "stopping busy reason");
        SurfaceModel.Status importing = SurfaceModel.Status.parse(state("{\"hello\":false}", "{\"active\":false}", "")
                .replace("\"loaderRunning\":true", "\"loaderRunning\":false")
                .replace("\"status\":\"\"", "\"status\":\"\",\"importing\":true"));
        eq("Import in progress…", SurfaceModel.stagedBusyReason(importing, null), "importing busy reason");
        SurfaceModel.Status unknownLoader = SurfaceModel.Status.parse(state("{\"hello\":false}", "{\"active\":false}", ""));
        eq("the running guest", SurfaceModel.activeGuestName(unknownLoader, null), "unknown loader name");
        eq("Stop the running guest first", SurfaceModel.stagedBusyReason(unknownLoader, null), "unknown loader busy reason");

        // Unified first-class app model: discovery, state machine, running-first + alphabetical sort, cache purge command.
        check(SurfaceModel.validBundleName("Telegram.app"), "valid bundle name");
        check(!SurfaceModel.validBundleName("../Telegram.app"), "reject traversal bundle");
        check(!SurfaceModel.validBundleName("bad;x.app"), "reject metachar bundle");
        eq(0, SurfaceModel.builtInIndexForBundle("Aidoku.app"), "built-in Aidoku index");
        eq(2, SurfaceModel.builtInIndexForBundle("Feather.app"), "built-in Feather index");
        eq(-1, SurfaceModel.builtInIndexForBundle("Telegram.app"), "dynamic bundle index");

        List<String> allMany = SurfaceModel.allBundles(many);
        eq(8, allMany.size(), "allBundles merges built-ins + dynamic bundles without duplicates");
        check(allMany.contains("Aidoku.app") && allMany.contains("Telegram.app") && allMany.contains("Claude.app"),
                "allBundles includes both built-in and App Store bundles");

        // Idle sorting: alphabetical by display name across all installed apps.
        SurfaceModel.Status manyIdle = SurfaceModel.Status.parse(stagedMany
                .replace("\"loaderRunning\":true", "\"loaderRunning\":false")
                .replace("\"idle\":false", "\"idle\":true"));
        Map<String, SurfaceModel.BundleDetails> meta = new HashMap<>();
        meta.put("Reddit.app", new SurfaceModel.BundleDetails("Reddit.app", "NAME=Reddit\nID=com.reddit.Reddit\nBUNDLE_KB=80000\nPRIVATE_KB=500\nPURGEABLE_KB=200\n"));
        eq("[AIDA64.app, Aidoku.app, Claude.app, Feather.app, Reddit.app, SpeedTest.app, Telegram.app, Yattee.app]",
                SurfaceModel.sortedApps(manyIdle, null, meta).toString(), "alphabetical unified sort when idle");
        eq(SurfaceModel.STATE_READY, SurfaceModel.bundleState(manyIdle, "Telegram.app", null), "dynamic app ready");
        eq(SurfaceModel.STATE_LAUNCHING, SurfaceModel.bundleState(manyIdle, "Telegram.app", "Telegram.app"), "dynamic app launching");
        eq(SurfaceModel.STATE_BUSY, SurfaceModel.bundleState(manyIdle, "Aidoku.app", "Telegram.app"), "built-in busy when dynamic launching");
        eq(SurfaceModel.STATE_BUSY, SurfaceModel.bundleState(manyIdle, "Claude.app", "Telegram.app"), "other dynamic busy when Telegram launching");

        // Running-first sort: when Telegram is launching/running, it moves to #1!
        eq("Telegram.app", SurfaceModel.sortedApps(manyIdle, "Telegram.app", meta).get(0), "launching dynamic app sorts first");
        SurfaceModel.Status telegramConnected = SurfaceModel.Status.parse(stagedMany
                .replace("\"hello\":false", "\"connected\":true,\"hello\":true,\"pid\":999"));
        eq(SurfaceModel.STATE_RUNNING, SurfaceModel.bundleState(telegramConnected, "Telegram.app", "Telegram.app"), "dynamic app running");
        eq("Telegram.app", SurfaceModel.sortedApps(telegramConnected, "Telegram.app", meta).get(0), "running dynamic app sorts first");

        // Missing built-in sinks below installed apps.
        List<String> gpuSorted = SurfaceModel.sortedApps(gpu, null, null);
        eq("Aidoku.app", gpuSorted.get(0), "running Aidoku sorts first");
        eq("Yattee.app", gpuSorted.get(gpuSorted.size() - 1), "missing Yattee sorts last");

        // Dynamic bundle cache purge command + parser.
        eq("exec '/data/app/lib/arm64/libioswine-storage.so' purge Telegram.app",
                SurfaceModel.bundlePurgeCommand("/data/app/lib/arm64/libioswine-storage.so", "Telegram.app"),
                "bundle purge command");
        eq(128L, SurfaceModel.parsePurgedKb("PURGED_KB=128\n"), "parse PURGED_KB");
        eq(-1L, SurfaceModel.parsePurgedKb("error"), "parse missing PURGED_KB");
        for (String bad : new String[]{"../foo.app", "foo;bar.app", ".app"}) {
            boolean threw = false;
            try { SurfaceModel.bundlePurgeCommand("/lib/libioswine-storage.so", bad); }
            catch (IllegalArgumentException expected) { threw = true; }
            check(threw, "bundlePurgeCommand rejects " + bad);
        }

        if (nativeSample != null) {
            SurfaceModel.Status n = SurfaceModel.Status.parse(nativeSample);
            check(n.valid(), "native presenter_state_json sample parses");
            eq("feather", n.guestApp(), "native sample app");
            eq("Copied \u201cbook\u201d \ud83d\udcda\t\ufffd\ufffd\ufffd ok", n.str("launcher.status"), "native escapes");
            eq(Boolean.TRUE, n.appStorage("yattee").get("measured"), "native storage list");
            eq(2048L, n.appStorage("yattee").get("bundleKb"), "native storage value");
            eq("Other \"Quoted\".app", SurfaceModel.otherBundles(n).get(0), "native staged list");
        }
    }

    /** Waiting for a real buffer, for any connected guest, known or not. */
    private static void firstFrame() {
        // After an Activity recreation on the phone: HELLO and a PID, no app identity, a launch still marked.
        String unknown = state("{\"connected\":true,\"hello\":true,\"pid\":28411,\"app\":null,\"clientW\":1440,"
                + "\"clientH\":3200,\"fps\":0.0,\"frames\":0}",
                "{\"listening\":true,\"active\":false,\"credits\":0,\"submitted\":45812,\"lastFrame\":0,\"fps\":0.0}",
                ",\"launch\":{\"known\":true,\"renderer\":\"gpu\",\"credits\":2}")
                .replace("\"launching\":false", "\"launching\":true,\"launchingApp\":null");
        SurfaceModel.Status s = SurfaceModel.Status.parse(unknown);
        check(s.guestConnected() && !s.frameShown() && !s.gpuLive(), "unknown guest: connected, nothing shown");
        eq("Unknown guest · PID 28411", SurfaceModel.guestLabel(s), "unknown guest label");
        for (String key : SurfaceModel.APP_KEYS)
            check(SurfaceModel.appState(s, key) != SurfaceModel.STATE_RUNNING, key + " card cannot claim the unknown guest");
        eq(SurfaceModel.VIEW_WAITING, SurfaceModel.viewerPhase(s, 0), "waiting phase");
        eq(SurfaceModel.VIEW_WAITING, SurfaceModel.viewerPhase(s, SurfaceModel.FIRST_FRAME_LIMIT_MS - 1), "still waiting");
        eq(SurfaceModel.VIEW_STALLED, SurfaceModel.viewerPhase(s, SurfaceModel.FIRST_FRAME_LIMIT_MS), "bounded wait");
        eq("GPU · waiting for first frame", SurfaceModel.pill(s, false), "waiting pill");
        eq("waiting for first frame", SurfaceModel.pill(s, true), "compact waiting pill");
        eq("GPU · no frames yet", SurfaceModel.pill(s, false, SurfaceModel.VIEW_STALLED), "stalled pill");
        eq("Live status: GPU · no frames yet, Unknown guest · PID 28411",
                SurfaceModel.pillDescription(s, SurfaceModel.VIEW_STALLED), "stalled pill accessibility");
        // Settings and a GPU launch request are not GPU frames.
        eq("GPU Vulkan Turnip requested, no buffer yet", SurfaceModel.backend(s), "no GPU live label without a buffer");
        eq("no frame yet", SurfaceModel.frameState(s), "frame state");
        eq("The GPU helper has not attached to this viewer yet.", SurfaceModel.frameWaitReason(s), "GPU wait reason");
        eq("No frames yet", SurfaceModel.frameWaitTitle(SurfaceModel.VIEW_STALLED), "stalled title");
        int W = SurfaceModel.VIEW_WAITING;
        eq("Waiting for first frame", SurfaceModel.frameWaitTitle(W, SurfaceModel.WAIT_COLD), "cold title");
        eq("Opening browser\u2026", SurfaceModel.frameWaitTitle(W, SurfaceModel.WAIT_BROWSER), "browser title");
        eq("Signing in via browser\u2026", SurfaceModel.frameWaitTitle(W, SurfaceModel.WAIT_SIGN_IN), "sign-in title");
        eq("Resuming app\u2026", SurfaceModel.frameWaitTitle(W, SurfaceModel.WAIT_RESUME), "resume title");
        eq(false, SurfaceModel.frameWaitVisible(W, SurfaceModel.WAIT_RESUME, SurfaceModel.RESUME_QUIET_MS - 1), "quiet resume");
        eq(true, SurfaceModel.frameWaitVisible(W, SurfaceModel.WAIT_RESUME, SurfaceModel.RESUME_QUIET_MS), "slow resume");
        eq(true, SurfaceModel.frameWaitVisible(W, SurfaceModel.WAIT_COLD, 0), "cold card");
        eq(false, SurfaceModel.frameWaitVisible(SurfaceModel.VIEW_LIVE, SurfaceModel.WAIT_COLD, 0), "live hides card");
        String detail = SurfaceModel.frameWaitDetail(s, SurfaceModel.VIEW_STALLED, 21500);
        check(detail.startsWith("Unknown guest · PID 28411. The GPU helper") && detail.contains("Nothing arrived for over 20 s.")
                && detail.contains("Status") && detail.contains("Apps") && detail.contains("stop the guest"), detail);
        // The card is a live region: its text must not tick every second.
        eq(detail, SurfaceModel.frameWaitDetail(s, SurfaceModel.VIEW_STALLED, 59999), "stable stalled text in the first minute");
        check(SurfaceModel.frameWaitDetail(s, SurfaceModel.VIEW_STALLED, 90000).contains("Nothing arrived for over 1 min."),
                "minutes after the first one");
        eq(SurfaceModel.frameWaitDetail(s, SurfaceModel.VIEW_STALLED, 120000),
                SurfaceModel.frameWaitDetail(s, SurfaceModel.VIEW_STALLED, 179000), "stable within a minute");
        check(!SurfaceModel.frameWaitDetail(s, SurfaceModel.VIEW_WAITING, 5000).contains("Nothing arrived"), "waiting has no bound text");
        eq("GPU paused while covered", SurfaceModel.frameState(SurfaceModel.Status.parse(
                unknown.replace("\"viewerVisible\":true", "\"viewerVisible\":false"))), "covered GPU viewer");

        // An attached IWC1 target without a delivered buffer is still waiting; the first buffer is live.
        SurfaceModel.Status attached = SurfaceModel.Status.parse(unknown.replace("\"active\":false", "\"active\":true"));
        check(!attached.frameShown() && !attached.gpuLive(), "attached scanout without a buffer");
        eq("GPU scanout is attached; the helper has not delivered a buffer yet.", SurfaceModel.frameWaitReason(attached),
                "attached reason");
        SurfaceModel.Status live = SurfaceModel.Status.parse(unknown.replace("\"active\":false", "\"active\":true")
                .replace("\"lastFrame\":0", "\"lastFrame\":7"));
        check(live.frameShown() && live.gpuLive(), "first IWC1 buffer");
        eq(SurfaceModel.VIEW_LIVE, SurfaceModel.viewerPhase(live, SurfaceModel.FIRST_FRAME_LIMIT_MS * 3), "live phase");
        eq("GPU · idle · 1440p", SurfaceModel.pill(live, false), "live pill");
        eq("GPU Vulkan Turnip", SurfaceModel.backend(live), "live backend");
        // A stale cumulative counter from an earlier target is not a frame on this one.
        check(!SurfaceModel.Status.parse(unknown.replace("\"submitted\":45812", "\"submitted\":99999")).frameShown(),
                "submitted alone is not a frame");

        // A CPU frame of this session counts; the core redraws it into a new window.
        SurfaceModel.Status cpu = SurfaceModel.Status.parse(unknown.replace("\"frames\":0", "\"frames\":3")
                .replace("\"gpu\":true", "\"gpu\":false"));
        check(cpu.frameShown() && !cpu.gpuLive(), "CPU frame shown");
        eq("CPU · idle · 1440p", SurfaceModel.pill(cpu, false), "CPU pill after first frame");
        SurfaceModel.Status cpuWait = SurfaceModel.Status.parse(unknown.replace("\"gpu\":true", "\"gpu\":false"));
        eq("CPU · waiting for first frame", SurfaceModel.pill(cpuWait, false), "CPU waiting pill");
        eq("The guest has not drawn its first CPU frame yet.", SurfaceModel.frameWaitReason(cpuWait), "CPU wait reason");

        // A socket before HELLO is a guest too; a closed one is not.
        SurfaceModel.Status early = SurfaceModel.Status.parse(state("{\"connected\":true,\"hello\":false,\"pid\":0}",
                "{\"active\":false}", ""));
        check(early.guestConnected() && !early.guest(), "connected before HELLO");
        eq("Unknown guest · PID unknown", SurfaceModel.guestLabel(early), "unknown PID");
        eq(SurfaceModel.VIEW_WAITING, SurfaceModel.viewerPhase(early, 0), "waiting for HELLO");
        eq("The guest connected and has not sent HELLO yet.", SurfaceModel.frameWaitReason(early), "HELLO reason");
        SurfaceModel.Status gone = SurfaceModel.Status.parse(state("{\"connected\":false,\"hello\":false}",
                "{\"active\":false}", ""));
        check(!gone.guestConnected(), "disconnected");
        eq(SurfaceModel.VIEW_NO_GUEST, SurfaceModel.viewerPhase(gone, SurfaceModel.FIRST_FRAME_LIMIT_MS), "no guest phase");
        eq("Live status: No guest", SurfaceModel.pillDescription(gone), "no guest accessibility");
    }

    private static void logs() {
        String tail = "boot ok\nca_layer_scene: commit 3\nmetal-helper: IWC1 ready\nFATAL: SIGSEGV at 0x0\n"
                + "launch.sh: invalid IOSWINE_SCREEN\n\n";
        List<String> all = SurfaceModel.filterLog(tail, SurfaceModel.LOG_ALL);
        eq(5, all.size(), "all lines, blanks dropped");
        eq("[ca_layer_scene: commit 3]", SurfaceModel.filterLog(tail, SurfaceModel.LOG_CA).toString(), "CA filter");
        eq("[metal-helper: IWC1 ready]", SurfaceModel.filterLog(tail, SurfaceModel.LOG_HELPER).toString(), "helper filter");
        eq("[FATAL: SIGSEGV at 0x0, launch.sh: invalid IOSWINE_SCREEN]",
                SurfaceModel.filterLog(tail, SurfaceModel.LOG_ERRORS).toString(), "error filter");
        check(SurfaceModel.filterLog(null, SurfaceModel.LOG_ALL).isEmpty(), "no log");
    }
    private static void automation() {
        eq("Aidoku.app", SurfaceModel.Automation.bundleFor("aidoku"), "built-in key");
        eq("Yattee.app", SurfaceModel.Automation.bundleFor(" Yattee.app "), "built-in bundle");
        eq("RedditApp.app", SurfaceModel.Automation.bundleFor("RedditApp.app"), "dynamic bundle");
        eq("RedditApp.app", SurfaceModel.Automation.bundleFor("RedditApp"), "dynamic stem");
        eq(null, SurfaceModel.Automation.bundleFor("../x.app"), "traversal");
        eq(null, SurfaceModel.Automation.bundleFor("a b.app"), "space");
        eq(null, SurfaceModel.Automation.bundleFor(""), "empty");
        eq(null, SurfaceModel.Automation.bundleFor(null), "null");

        SurfaceModel.Settings cur = SurfaceModel.Settings.defaults(true);
        cur.renderer = SurfaceModel.Settings.RENDERER_CPU;
        cur.screen = SurfaceModel.Settings.SCREEN_1080;
        SurfaceModel.Settings same = SurfaceModel.Automation.settingsFor(cur, null, "", true);
        eq(cur.toJson(), same.toJson(), "no override keeps Settings");
        check(same != cur, "override is a copy");
        SurfaceModel.Settings gpu = SurfaceModel.Automation.settingsFor(cur, "GPU", "1440", true);
        eq(SurfaceModel.Settings.RENDERER_GPU, gpu.renderer, "renderer override");
        eq(SurfaceModel.Settings.SCREEN_1440, gpu.screen, "screen shorthand");
        eq(SurfaceModel.Settings.RENDERER_CPU, cur.renderer, "current Settings untouched");
        eq(SurfaceModel.Settings.SCREEN_1080,
                SurfaceModel.Automation.settingsFor(cur, null, "1080x2400@3", true).screen, "full screen name");
        eq(null, SurfaceModel.Automation.settingsFor(cur, "metal", null, true), "bad renderer");
        eq(null, SurfaceModel.Automation.settingsFor(cur, null, "720", true), "bad screen");
        eq(null, SurfaceModel.Automation.settingsFor(cur, "gpu", null, false), "gpu without scanout");

        SurfaceModel.Status idle = SurfaceModel.Status.parse("{\"launcher\":{\"idle\":true},\"device\":{\"probed\":true,"
                + "\"root\":true,\"staged\":[\"Aidoku.app\",\"RedditApp.app\",\"bad dir\"]}}");
        eq("", SurfaceModel.Automation.refusal(idle, "Aidoku.app", null, false), "idle built-in");
        eq("", SurfaceModel.Automation.refusal(idle, "RedditApp.app", null, false), "idle dynamic");
        eq("Yattee.app is not staged in the runtime", SurfaceModel.Automation.refusal(idle, "Yattee.app", null, false), "missing built-in");
        eq("Nope.app is not staged in the runtime", SurfaceModel.Automation.refusal(idle, "Nope.app", null, false), "missing dynamic");
        eq("Stop RedditApp first", SurfaceModel.Automation.refusal(idle, "Aidoku.app", "RedditApp.app", false), "bundle in flight");
        eq("Clearing caches…", SurfaceModel.Automation.refusal(idle, "Aidoku.app", null, true), "purging");
        eq("presenter not ready", SurfaceModel.Automation.refusal(SurfaceModel.Status.EMPTY, "Aidoku.app", null, false), "unprobed");
        SurfaceModel.Status launching = SurfaceModel.Status.parse("{\"launcher\":{\"launching\":true,\"launchingApp\":\"aidoku\"},"
                + "\"device\":{\"probed\":true,\"staged\":[\"Aidoku.app\"]}}");
        eq("Stop Aidoku first", SurfaceModel.Automation.refusal(launching, "Aidoku.app", null, false), "native launch in flight");
        eq("launching", SurfaceModel.Automation.state(launching, null), "launching state");
        eq("idle", SurfaceModel.Automation.state(idle, null), "idle state");
        eq("launching", SurfaceModel.Automation.state(idle, "RedditApp.app"), "bundle launching state");

        SurfaceModel.Status running = SurfaceModel.Status.parse("{\"launcher\":{\"idle\":false},\"session\":{\"hello\":true,"
                + "\"app\":\"aidoku\",\"pid\":4242,\"frames\":17},\"device\":{\"probed\":true,\"root\":true,"
                + "\"staged\":[\"Aidoku.app\",\"Yattee.app\"]}}");
        eq("running", SurfaceModel.Automation.state(running, null), "running state");
        String line = SurfaceModel.Automation.statusLine(running, null, cur, true, 5300, 4100);
        eq("state=running app=Aidoku bundle=- pid=4242 renderer=cpu screen=1080x2400@3 backend=CPU_Classic frames=17 "
                + "scanoutFrame=0 frameShown=1 fps=0.0 ui=viewer root=1 probed=1 apps=2 failure=- sinceLaunchMs=5300 "
                + "firstFrameMs=4100 points=- log=/data/local/tmp/ioswine/last-run.log runLog=-", line, "status line");
        check(!line.contains("\n"), "status is one line");
        eq("a_b", SurfaceModel.Automation.token(" a \t b "), "token whitespace");
        inputMapping();
    }

    private static void inputMapping() {
        SurfaceModel.Settings set = SurfaceModel.Settings.defaults(true);
        // zeus portrait: 1440x3200 client letterboxed into a 1233x2412 surface at x=74 (scale 0.75375).
        SurfaceModel.Status s = SurfaceModel.Status.parse("{\"presenter\":{\"mapping\":{\"valid\":true,\"x\":74,"
                + "\"y\":0,\"w\":1085,\"h\":2412}},\"session\":{\"hello\":true,\"clientW\":1440,\"clientH\":3200},"
                + "\"launch\":{\"known\":true,\"screen\":\"1440x3200@4\"},\"lastRun\":{\"startEpoch\":1796844050}}");
        eq(4, SurfaceModel.Automation.pointScale(s, set), "scale from the launch");
        eq("360x800", SurfaceModel.Automation.points(s, set), "points");
        eq("/data/local/tmp/ioswine/runs/run-1796844050*.log", SurfaceModel.Automation.runLog(s), "run log");
        float[] c = SurfaceModel.Automation.toSurface(s, 4, null, 180, 400);
        eq(616.5f, c[0], "centre x");
        eq(1206.0f, c[1], "centre y");
        float[] o = SurfaceModel.Automation.toSurface(s, 4, "points", 0, 0);
        eq(74.0f, o[0], "origin x");
        eq(0.0f, o[1], "origin y");
        float[] e = SurfaceModel.Automation.toSurface(s, 4, "norm", 1, 1);
        eq(1158.5f, e[0], "far edge stays inside x");
        eq(2411.5f, e[1], "far edge stays inside y");
        eq(616.5f, SurfaceModel.Automation.toSurface(s, 4, "px", 720, 1600)[0], "client px");
        eq(null, SurfaceModel.Automation.toSurface(s, 4, null, 361, 10), "outside");
        eq(null, SurfaceModel.Automation.toSurface(s, 4, null, -1, 10), "negative");
        eq(null, SurfaceModel.Automation.toSurface(s, 4, "inch", 1, 1), "unit");
        eq(null, SurfaceModel.Automation.toSurface(SurfaceModel.Status.parse("{\"presenter\":{\"mapping\":{\"valid\":false}}}"),
                4, null, 1, 1), "no mapping");
        eq(3, SurfaceModel.Automation.pointScale(SurfaceModel.Status.EMPTY, settingsScreen(set, 1)), "scale from Settings");
        // A bundle launch (zeus, 092.4a): the core's launch record is a stale 1440x3200@4 default,
        // launch.sh ran the Settings' 1080x2400@3 and the iPhone 16 guest is 1179x2556 px.
        SurfaceModel.Status bundle = SurfaceModel.Status.parse("{\"session\":{\"hello\":true,\"clientW\":1179,"
                + "\"clientH\":2556},\"launch\":{\"known\":false,\"screen\":\"1440x3200@4\"}}");
        eq(3, SurfaceModel.Automation.pointScale(bundle, settingsScreen(set, 1)), "bundle launch: scale from Settings");
        eq("393x852", SurfaceModel.Automation.points(bundle, settingsScreen(set, 1)), "bundle launch: iPhone 16 points");

        float[] a = {100, 1000}, b = {100, 200};
        SurfaceModel.Automation.Gesture tap = SurfaceModel.Automation.gesture("tap", a, a, -1);
        eq(2, tap.size(), "tap events");
        eq(0, tap.action[0], "tap down");
        eq(1, tap.action[1], "tap up");
        eq(60L, tap.durationMs(), "tap default hold");
        SurfaceModel.Automation.Gesture sw = SurfaceModel.Automation.gesture("swipe", a, b, 300);
        eq(39, sw.size(), "swipe events: down, 37 moves, up");
        eq(2, sw.action[1], "move");
        eq(300L, sw.durationMs(), "swipe ends at ms");
        eq(200.0f, sw.y[sw.size() - 2], "last move reaches the end");
        eq(1, sw.action[sw.size() - 1], "swipe up");
        boolean monotone = true;
        for (int i = 1; i < sw.size(); i++) monotone &= sw.t[i] >= sw.t[i - 1] && sw.y[i] <= sw.y[i - 1];
        check(monotone, "swipe time and position monotone");
        SurfaceModel.Automation.Gesture sc = SurfaceModel.Automation.gesture("scroll", a, b, 300);
        eq(40, sc.size(), "scroll adds a held move");
        eq(420L, sc.t[sc.size() - 2], "held still before up");
        eq(428L, sc.durationMs(), "scroll up after hold");
        eq(null, SurfaceModel.Automation.gesture("pinch", a, b, 300), "unknown op");
        eq(null, SurfaceModel.Automation.gesture("swipe", a, b, 4), "too short");
        eq(null, SurfaceModel.Automation.gesture("swipe", a, null, 300), "missing end");
        eq(null, SurfaceModel.Automation.gesture("tap", a, a, 6000), "too long");
    }

    private static SurfaceModel.Settings settingsScreen(SurfaceModel.Settings s, int screen) {
        SurfaceModel.Settings c = s.copy();
        c.screen = screen;
        return c;
    }
}
