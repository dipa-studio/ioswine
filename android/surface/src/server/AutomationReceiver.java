package org.ioswine.surface;

import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;
import android.os.Handler;
import android.os.Looper;
import android.util.Log;

import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.nio.charset.StandardCharsets;

import static org.ioswine.surface.SurfaceModel.Automation;

/**
 * Deterministic launcher automation for root/shell agents. The manifest exports
 * this receiver only to senders holding android.permission.DUMP (shell, root):
 *
 *   am broadcast -n org.ioswine.surface/.AutomationReceiver -a org.ioswine.surface.action.LAUNCH
 *       --es bundle RedditApp.app [--es renderer gpu|cpu] [--es screen 1440|1080]
 *   ... -a org.ioswine.surface.action.STOP
 *   ... -a org.ioswine.surface.action.STATUS
 *   ... -a org.ioswine.surface.action.INPUT --es op tap|swipe|scroll --ef x X --ef y Y
 *       [--ef x2 X2 --ef y2 Y2] [--ei ms MS] [--es unit points|px|norm]
 *
 * LAUNCH takes the Launch tile's path (same refusal rules, Settings and launch
 * arguments) once the presenter has probed the device, and brings the presenter
 * forward; the viewer appears on the guest's HELLO. INPUT feeds a one-finger
 * gesture in guest coordinates (iOS points by default) to the viewer's own
 * touch path, never Android input, and answers after the UP. Every result is the
 * broadcast's result code and data, a logcat line (tag ioswine-auto) and, for
 * STATUS, files/auto-status.txt.
 */
public final class AutomationReceiver extends BroadcastReceiver {
    static final String TAG = "ioswine-auto";
    static final String EXTRA_AUTOMATION = "ioswine.automation";
    private static final long LAUNCH_DEADLINE_MS = 20000;
    private static final Handler MAIN = new Handler(Looper.getMainLooper());

    private static final class Launch {
        final String bundle, renderer, screen;
        final PendingResult result;
        Launch(String bundle, String renderer, String screen, PendingResult result) {
            this.bundle = bundle;
            this.renderer = renderer;
            this.screen = screen;
            this.result = result;
        }
    }

    private static Launch pending; // main thread
    private static boolean injecting; // main thread

    @Override public void onReceive(Context context, Intent intent) {
        String action = intent.getAction() == null ? "" : intent.getAction();
        switch (action) {
            case Automation.ACTION_LAUNCH: launch(context, intent); break;
            case Automation.ACTION_STOP: stop(); break;
            case Automation.ACTION_STATUS: status(context); break;
            case Automation.ACTION_INPUT: input(intent); break;
            default: reply(Automation.RC_INVALID, "unknown action " + action); break;
        }
    }

    private void reply(int code, String line) {
        Log.i(TAG, line);
        if (isOrderedBroadcast()) setResult(code, line, null);
    }

    private static void finish(Launch p, int code, String line) {
        Log.i(TAG, line);
        try {
            p.result.setResult(code, line, null);
        } catch (IllegalStateException ignored) { /* not an ordered broadcast */ }
        p.result.finish();
    }

    private void launch(Context context, Intent intent) {
        String arg = intent.getStringExtra(Automation.EXTRA_BUNDLE);
        String bundle = Automation.bundleFor(arg);
        String renderer = intent.getStringExtra(Automation.EXTRA_RENDERER);
        String screen = intent.getStringExtra(Automation.EXTRA_SCREEN);
        if (bundle == null) {
            reply(Automation.RC_INVALID, "launch refused: invalid bundle " + Automation.token(arg));
            return;
        }
        if (Automation.settingsFor(SurfaceModel.Settings.defaults(true), renderer, screen, true) == null) {
            reply(Automation.RC_INVALID, "launch refused: invalid renderer/screen " + Automation.token(renderer) + "/" +
                    Automation.token(screen));
            return;
        }
        if (pending != null) {
            reply(Automation.RC_REFUSED, "launch refused bundle=" + bundle + ": launch request for " + pending.bundle +
                    " in flight");
            return;
        }
        PresenterActivity a = PresenterActivity.attachedInstance();
        if (a != null) {
            String why = a.automationRefusal(bundle);
            if (!why.isEmpty() && !"presenter not ready".equals(why)) {
                reply(Automation.RC_REFUSED, "launch refused bundle=" + bundle + ": " + why);
                return;
            }
        }
        Launch p = new Launch(bundle, renderer, screen, goAsync());
        pending = p;
        MAIN.postDelayed(() -> {
            if (pending != p) return;
            pending = null;
            finish(p, Automation.RC_TIMEOUT, "launch refused bundle=" + p.bundle + ": presenter not ready within " +
                    LAUNCH_DEADLINE_MS / 1000 + "s");
        }, LAUNCH_DEADLINE_MS);
        if (a == null || !a.foreground()) {
            // Needs a foreground-capable sender: am broadcast --allow-background-activity-starts or a prior am start.
            try {
                context.startActivity(new Intent(context, PresenterActivity.class)
                        .addFlags(Intent.FLAG_ACTIVITY_NEW_TASK).putExtra(EXTRA_AUTOMATION, true));
            } catch (RuntimeException e) {
                Log.w(TAG, "cannot bring the presenter forward: " + e);
            }
        }
        if (a != null) a.refreshState();
    }

    /** From PresenterActivity.driveFlows once the native state is known. */
    static void drive(PresenterActivity a, SurfaceModel.Status s) {
        Launch p = pending;
        if (p == null || !s.bool("device.probed")) return;
        pending = null;
        String why = a.automationRefusal(p.bundle);
        if (why.isEmpty()) why = a.automationLaunch(p.bundle, p.renderer, p.screen);
        if (why.isEmpty()) finish(p, Automation.RC_OK, "launch started bundle=" + p.bundle + " " + a.automationEnv(p.renderer, p.screen));
        else finish(p, Automation.RC_REFUSED, "launch refused bundle=" + p.bundle + ": " + why);
    }

    private void stop() {
        Launch p = pending;
        if (p != null) {
            pending = null;
            finish(p, Automation.RC_REFUSED, "launch cancelled bundle=" + p.bundle + ": STOP");
        }
        PresenterActivity a = PresenterActivity.attachedInstance();
        if (a == null) {
            reply(Automation.RC_REFUSED, "stop refused: presenter not attached (use libioswine-storage.so --session-stop)");
            return;
        }
        a.refreshState();
        String state = a.automationState();
        if ("idle".equals(state)) {
            reply(Automation.RC_OK, "stop: nothing running");
            return;
        }
        a.stopGuest();
        reply(Automation.RC_OK, "stop requested state=" + state);
    }

    private void input(Intent intent) {
        String op = intent.getStringExtra("op");
        String unit = intent.getStringExtra("unit");
        float x = intent.getFloatExtra("x", Float.NaN), y = intent.getFloatExtra("y", Float.NaN);
        float x2 = intent.getFloatExtra("x2", Float.NaN), y2 = intent.getFloatExtra("y2", Float.NaN);
        long ms = intent.getIntExtra("ms", -1);
        boolean tap = "tap".equals(op);
        if (!(tap || "swipe".equals(op) || "scroll".equals(op)) || Float.isNaN(x) || Float.isNaN(y) ||
                (!tap && (Float.isNaN(x2) || Float.isNaN(y2))) || ms > Automation.MAX_GESTURE_MS) {
            reply(Automation.RC_INVALID, "input refused: need op=tap|swipe|scroll, x, y" + (tap ? "" : ", x2, y2") +
                    ", ms<=" + Automation.MAX_GESTURE_MS);
            return;
        }
        if (injecting) {
            reply(Automation.RC_REFUSED, "input refused: another injected gesture in flight");
            return;
        }
        PresenterActivity a = PresenterActivity.attachedInstance();
        if (a == null) {
            reply(Automation.RC_REFUSED, "input refused: presenter not attached");
            return;
        }
        PendingResult r = goAsync();
        injecting = true;
        String why = a.automationInput(op, unit, x, y, x2, y2, ms, line -> {
            injecting = false;
            Log.i(TAG, line);
            try {
                r.setResult(line.contains(" ok ") ? Automation.RC_OK : Automation.RC_REFUSED, line, null);
            } catch (IllegalStateException ignored) { /* not an ordered broadcast */ }
            r.finish();
        });
        if (!why.isEmpty()) {
            injecting = false;
            String line = "input refused: " + why;
            Log.i(TAG, line);
            try {
                r.setResult(Automation.RC_REFUSED, line, null);
            } catch (IllegalStateException ignored) { /* not an ordered broadcast */ }
            r.finish();
        }
    }

    private void status(Context context) {
        PresenterActivity a = PresenterActivity.attachedInstance();
        String line;
        if (a == null) {
            line = "state=unknown presenter=none";
        } else {
            a.refreshState();
            line = a.automationStatus() + (pending != null ? " pendingLaunch=" + pending.bundle : "");
        }
        File dir = context.getFilesDir();
        File tmp = new File(dir, "auto-status.txt.tmp");
        try (FileOutputStream out = new FileOutputStream(tmp)) {
            out.write((line + "\n").getBytes(StandardCharsets.UTF_8));
            if (!tmp.renameTo(new File(dir, "auto-status.txt"))) tmp.delete();
        } catch (IOException e) {
            Log.w(TAG, "auto-status.txt: " + e);
        }
        reply(Automation.RC_OK, line);
    }
}
