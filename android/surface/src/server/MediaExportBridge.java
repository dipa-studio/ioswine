package org.ioswine.surface;

import android.app.Activity;
import android.app.PendingIntent;
import android.content.ActivityNotFoundException;
import android.content.BroadcastReceiver;
import android.content.ClipData;
import android.content.ComponentName;
import android.content.ContentResolver;
import android.content.ContentValues;
import android.content.Context;
import android.content.Intent;
import android.content.IntentFilter;
import android.content.res.AssetFileDescriptor;
import android.graphics.Bitmap;
import android.graphics.ImageDecoder;
import android.net.Uri;
import android.os.Build;
import android.os.Handler;
import android.os.Looper;
import android.os.SystemClock;
import android.os.ext.SdkExtensions;
import android.provider.DocumentsContract;
import android.provider.MediaStore;
import android.util.Log;
import android.widget.Toast;

import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.security.SecureRandom;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.text.SimpleDateFormat;
import java.util.ArrayList;
import java.util.Date;
import java.util.List;
import java.util.Locale;
import java.util.concurrent.Executor;
import java.util.function.BooleanSupplier;
import java.util.function.LongSupplier;

/**
 * Android half of the 082 requests a running guest sends through
 * media_export_bridge.c: file export (ACTION_CREATE_DOCUMENT or a tree),
 * share sheet (ACTION_SEND through ShareFileProvider), gallery import
 * (Photo Picker) and save to gallery (MediaStore, IS_PENDING publish).
 *
 * One request at a time, UI thread only. Guest files are read and written
 * only through the copy helper and only inside the request's own staging
 * ticket. Every request ends with exactly one native completion; the native
 * ticket rejects a late or duplicate one, also after Activity recreation.
 */
final class MediaExportBridge {
    private static final String TAG = "ioswine-media";

    static final int ESB_OK = 0, ESB_CANCELLED = 1, ESB_ERROR = 2, ESB_UNAVAILABLE = 3;
    static final int PHOTO_OK = 0, PHOTO_CANCEL = 1, PHOTO_DENIED = 2, PHOTO_UNAVAILABLE = 3,
            PHOTO_INVALID = 4, PHOTO_IO = 5;
    static final int FILTER_IMAGES = 1, FILTER_VIDEOS = 2, FILTER_BOTH = 3;
    static final int JPEG = 1, PNG = 2, MP4 = 3;
    static final int SHARE_FILE = 1, SHARE_TEXT = 2, SHARE_URL = 3;
    static final int KIND_EXPORT = 1, KIND_SHARE = 2, KIND_PHOTO_PICK = 3, KIND_MEDIA_SAVE = 4;
    // Above the document picker's 1..65534 request codes; a plain Activity accepts any code >= 0.
    static final int CODE_EXPORT = 0x6d6501, CODE_SHARE = 0x6d6502, CODE_PICK = 0x6d6503;
    static final int MAX_ITEMS = 8;
    static final int MAX_PHOTO_LEAF = 96;
    static final int INLINE_MAX = 32768;
    static final long LIMIT = DocumentTransfer.LIMIT;
    static final long PHOTO_LIMIT = DocumentTransfer.PHOTO_LIMIT;
    static final long CHOOSER_SETTLE_MS = 400;
    static final long SHARE_HANDOFF_CLEANUP_MS = 5L * 60 * 1000;
    static final long DISCONNECT_POLL_MS = 500L;
    private static final long SHARE_KEEP_MS = 60L * 60 * 1000;
    private static final int APP_COUNT = 3;
    private static final long MAX_DECODED_PIXELS = 16L * 1000 * 1000;
    private static final Object SHARE_CLEANUP_TOKEN = new Object();

    /** media_export_bridge.c; replaced in host tests. */
    interface Native {
        boolean valid(long ticket);
        boolean finishExport(long ticket, int status, int exported);
        boolean finishShare(long ticket, int status);
        boolean finishPhotoPick(long ticket, int status, int[] formats, String[] leaves, int[] sizes);
        boolean finishMediaSave(long ticket, int status);
    }

    /** The running guest's container, reached only through the copy helper. */
    interface GuestStore {
        /** Streams tmp/{Outbox|ioswine-media}/ticket/leaf (exactly size bytes) into out. */
        void read(Request req, int bucket, String ticket, String leaf, long size, OutputStream out) throws IOException;
        /** Publishes the complete selection as tmp/Inbox/photos-&lt;hex id&gt;/leaves. */
        void stagePhotos(Request req, int[] formats, String[] leaves, File[] spools,
                         DocumentTransfer.Commit commit) throws IOException;
    }

    static final class Request {
        final int kind, code, app;
        final long ticket, id;
        volatile boolean cancelled;
        boolean working;   // a worker owns the next step (UI thread)
        Process helper;    // guarded by this
        String[] leaves, mimes;
        long[] sizes;
        int filter, limit, format;
        byte[] inline;
        String text = "";
        int[] fileItems = new int[0];
        String shareAction;
        BroadcastReceiver receiver;
        boolean chooserReturned;
        volatile File shareDir;

        Request(int kind, long ticket, int app, long id) {
            this.kind = kind;
            this.ticket = ticket;
            this.app = app;
            this.id = id;
            this.code = kind == KIND_EXPORT ? CODE_EXPORT : kind == KIND_SHARE ? CODE_SHARE
                    : kind == KIND_PHOTO_PICK ? CODE_PICK : 0;
        }
    }

    static final class Rejected extends IOException {
        final int status;
        Rejected(int status, String message) {
            super(message);
            this.status = status;
        }
    }

    private final Activity activity;
    private final Native nat;
    private final GuestStore store;
    private final Executor io;
    private final BooleanSupplier otherBusy;
    private final Handler main = new Handler(Looper.getMainLooper());
    private final SecureRandom random = new SecureRandom();
    LongSupplier freeSpace; // package-private for host tests
    private Request pending; // UI thread only
    private boolean destroyed;

    MediaExportBridge(Activity activity, Native nat, GuestStore store, Executor io, BooleanSupplier otherBusy) {
        this.activity = activity;
        this.nat = nat;
        this.store = store;
        this.io = io;
        this.otherBusy = otherBusy;
        this.freeSpace = () -> activity.getCacheDir().getUsableSpace();
        deleteTree(new File(activity.getCacheDir(), "pick")); // spools never outlive their Activity
        cleanExportSpools(activity.getCacheDir());
        pruneShares(ShareFileProvider.root(activity), null);
    }

    static MediaExportBridge create(Activity activity, BooleanSupplier otherBusy) {
        return new MediaExportBridge(activity, NATIVE, new HelperStore(activity, NATIVE),
                r -> new Thread(r, "media-bridge").start(), otherBusy);
    }

    boolean busy() {
        if (Looper.myLooper() == Looper.getMainLooper()) reconcilePending();
        return pending != null;
    }

    Request pending() { return pending; }

    /** Fail fast when the presenter socket disconnects instead of stalling on an open flow. */
    void onDisconnect() {
        reconcilePending();
    }

    // ------------------------------------------------------------------
    // Entry points: the guest reader thread, through media_export_bridge.c
    // ------------------------------------------------------------------

    void requestExport(long ticket, int app, long id, int mode, byte[][] leaves, String[] mimes, long[] sizes) {
        activity.runOnUiThread(() -> startExport(ticket, app, id, leaves, mimes, sizes));
    }

    void requestShare(long ticket, int app, long id, int[] kinds, byte[][] data, String[] mimes, long[] sizes) {
        activity.runOnUiThread(() -> startShare(ticket, app, id, kinds, data, mimes, sizes));
    }

    void requestPhotoPick(long ticket, int app, long id, int filter, int limit) {
        activity.runOnUiThread(() -> startPick(ticket, app, id, filter, limit));
    }

    void requestMediaSave(long ticket, int app, long id, int format, byte[] leaf, long size, byte[] inline) {
        activity.runOnUiThread(() -> startSave(ticket, app, id, format, leaf, size, inline));
    }

    // ------------------------------------------------------------------
    // Admission and completion (UI thread)
    // ------------------------------------------------------------------

    private static int unavailableStatus(int kind) {
        return kind == KIND_EXPORT || kind == KIND_SHARE ? ESB_UNAVAILABLE : PHOTO_UNAVAILABLE;
    }

    private void reconcilePending() {
        Request req = pending;
        if (req != null && !nat.valid(req.ticket)) abortDisconnected(req);
    }

    private void abortDisconnected(Request req) {
        if (pending != req) return;
        Process helper;
        synchronized (req) {
            req.cancelled = true;
            helper = req.helper;
        }
        if (helper != null) helper.destroy();
        if (req.kind == KIND_MEDIA_SAVE && req.working) return;
        finish(req, unavailableStatus(req.kind), null);
    }

    private void scheduleDisconnectWatch(Request req) {
        main.postAtTime(() -> {
            if (pending != req || destroyed) return;
            if (!nat.valid(req.ticket)) {
                abortDisconnected(req);
                return;
            }
            scheduleDisconnectWatch(req);
        }, req, SystemClock.uptimeMillis() + DISCONNECT_POLL_MS);
    }

    private Request admit(int kind, long ticket, int app, long id) {
        reconcilePending();
        Request req = new Request(kind, ticket, app, id);
        if (destroyed || activity.isFinishing() || activity.isDestroyed() || pending != null ||
                otherBusy.getAsBoolean() || id == 0 || app < 0 || app >= APP_COUNT || !nat.valid(ticket)) {
            report(req, unavailableStatus(kind), 0, null, null, null);
            return null;
        }
        pending = req;
        scheduleDisconnectWatch(req);
        return req;
    }

    private boolean report(Request req, int status, int exported, int[] formats, String[] leaves, int[] sizes) {
        switch (req.kind) {
            case KIND_EXPORT: return nat.finishExport(req.ticket, status, status == ESB_OK ? exported : 0);
            case KIND_SHARE: return nat.finishShare(req.ticket, status);
            case KIND_PHOTO_PICK:
                return status == PHOTO_OK ? nat.finishPhotoPick(req.ticket, status, formats, leaves, sizes)
                        : nat.finishPhotoPick(req.ticket, status, null, null, null);
            default: return nat.finishMediaSave(req.ticket, status);
        }
    }

    private void finish(Request req, int status, String message) {
        finish(req, status, 0, null, null, null, message);
    }

    private boolean finish(Request req, int status, int exported, int[] formats, String[] leaves, int[] sizes,
                           String message) {
        if (pending != req) return false;
        pending = null;
        main.removeCallbacksAndMessages(req);
        unregister(req);
        boolean accepted = report(req, status, exported, formats, leaves, sizes);
        File shareDir = req.shareDir;
        req.shareDir = null;
        if (shareDir != null) {
            if (req.kind == KIND_SHARE && status == ESB_OK && accepted && !destroyed) {
                main.postAtTime(() -> io.execute(() -> deleteTree(shareDir)), SHARE_CLEANUP_TOKEN,
                        SystemClock.uptimeMillis() + SHARE_HANDOFF_CLEANUP_MS);
            } else {
                io.execute(() -> deleteTree(shareDir));
            }
        }
        Log.i(TAG, "kind=" + req.kind + " id=" + Long.toHexString(req.id) + " status=" + status +
                (accepted ? "" : " (stale ticket)"));
        if (accepted && message != null && !destroyed && !activity.isFinishing() && !activity.isDestroyed()) {
            Toast.makeText(activity, message, Toast.LENGTH_LONG).show();
        }
        return accepted;
    }

    private void post(Runnable r) {
        activity.runOnUiThread(r);
    }

    private void launch(Request req, Intent intent, int unavailable) {
        try {
            activity.startActivityForResult(intent, req.code);
        } catch (ActivityNotFoundException e) {
            finish(req, unavailable, "No Android app can handle this request.");
        } catch (RuntimeException e) {
            finish(req, unavailable, "Android could not open this request.");
        }
    }

    /** True for one of this bridge's request codes, current or stale. */
    boolean onActivityResult(int code, int result, Intent data) {
        if (code != CODE_EXPORT && code != CODE_SHARE && code != CODE_PICK) return false;
        Request req = pending;
        if (req == null || req.code != code || req.working) return true;
        if (!nat.valid(req.ticket)) {
            abortDisconnected(req);
            return true;
        }
        if (code == CODE_SHARE) {
            // Choosing a target is reported by the chooser callback; give a
            // broadcast still in flight a moment before calling this a cancel.
            req.chooserReturned = true;
            main.postAtTime(() -> finish(req, ESB_CANCELLED, null), req,
                    SystemClock.uptimeMillis() + CHOOSER_SETTLE_MS);
            return true;
        }
        if (result != Activity.RESULT_OK || data == null) {
            finish(req, code == CODE_EXPORT ? ESB_CANCELLED : PHOTO_CANCEL, null);
            return true;
        }
        if (code == CODE_EXPORT) {
            Uri target = data.getData();
            if (target == null || !ContentResolver.SCHEME_CONTENT.equals(target.getScheme())) {
                finish(req, ESB_CANCELLED, null);
                return true;
            }
            req.working = true;
            io.execute(() -> writeExport(req, target));
        } else {
            List<Uri> uris = selectedMedia(data);
            if (uris == null || uris.isEmpty()) {
                finish(req, PHOTO_INVALID, "Choose photos or videos from the gallery.");
            } else if (uris.size() > req.limit) {
                finish(req, PHOTO_INVALID, "Choose at most " + req.limit + (req.limit == 1 ? " item." : " items."));
            } else {
                req.working = true;
                io.execute(() -> importMedia(req, uris));
            }
        }
        return true;
    }

    /** Activity teardown: answer now; a running gallery save reports after its rollback. */
    void onDestroy() {
        destroyed = true;
        main.removeCallbacksAndMessages(SHARE_CLEANUP_TOKEN);
        Request req = pending;
        if (req != null) {
            Process helper;
            synchronized (req) {
                req.cancelled = true;
                helper = req.helper;
            }
            if (helper != null) helper.destroy();
            if (!(req.kind == KIND_MEDIA_SAVE && req.working)) {
                finish(req, req.kind == KIND_EXPORT || req.kind == KIND_SHARE ? ESB_CANCELLED : PHOTO_CANCEL, null);
            }
        }
        deleteTree(new File(activity.getCacheDir(), "pick"));
        cleanExportSpools(activity.getCacheDir());
        pruneShares(ShareFileProvider.root(activity), null);
    }

    private void checkFreeSpace(long bytes) throws DocumentTransfer.Failure {
        if (bytes <= 0) return;
        long need = bytes > Long.MAX_VALUE / 2 ? Long.MAX_VALUE : bytes * 2L;
        long avail = freeSpace.getAsLong();
        if (avail < need) throw new DocumentTransfer.Failure("Not enough free storage space for this file.");
    }

    static void cleanExportSpools(File cacheDir) {
        if (cacheDir == null) return;
        deleteTree(new File(cacheDir, "export"));
        File[] files = cacheDir.listFiles();
        if (files == null) return;
        for (File f : files) {
            if (f.getName().startsWith("export-") && !Files.isSymbolicLink(f.toPath())) f.delete();
        }
    }

    static String failureMessage(Exception e) {
        if (e instanceof Rejected || e instanceof DocumentTransfer.Failure) return e.getMessage();
        if (e instanceof SecurityException) return "Android denied access.";
        if (e instanceof java.io.FileNotFoundException) return "The file is no longer available.";
        return "Cannot copy the file. Check access and retry.";
    }

    // ------------------------------------------------------------------
    // File export
    // ------------------------------------------------------------------

    private static String exportType(String mime) {
        String type = DocumentTransfer.sanitizeMime(mime);
        return type.equals("*/*") ? "application/octet-stream" : type;
    }

    private void startExport(long ticket, int app, long id, byte[][] leaves, String[] mimes, long[] sizes) {
        Request req = admit(KIND_EXPORT, ticket, app, id);
        if (req == null) return;
        int n = leaves == null ? 0 : leaves.length;
        try {
            if (n < 1 || n > MAX_ITEMS || mimes == null || sizes == null || mimes.length != n || sizes.length != n) {
                throw new DocumentTransfer.Failure("Invalid export request.");
            }
            req.leaves = new String[n];
            long total = 0;
            for (int i = 0; i < n; i++) {
                req.leaves[i] = new String(leaves[i], StandardCharsets.UTF_8);
                DocumentTransfer.leaf(req.leaves[i]);
                if (sizes[i] < 0) throw new DocumentTransfer.Failure("Invalid export request.");
                total = DocumentTransfer.addSize(total, sizes[i], LIMIT, "File exceeds the 1 GiB limit.");
            }
            req.mimes = mimes.clone();
            req.sizes = sizes.clone();
        } catch (DocumentTransfer.Failure e) {
            finish(req, ESB_ERROR, e.getMessage());
            return;
        }
        Intent intent;
        if (n == 1) {
            intent = new Intent(Intent.ACTION_CREATE_DOCUMENT).addCategory(Intent.CATEGORY_OPENABLE)
                    .setType(exportType(req.mimes[0])).putExtra(Intent.EXTRA_TITLE, req.leaves[0]);
        } else {
            intent = new Intent(Intent.ACTION_OPEN_DOCUMENT_TREE)
                    .addFlags(Intent.FLAG_GRANT_WRITE_URI_PERMISSION | Intent.FLAG_GRANT_READ_URI_PERMISSION);
        }
        launch(req, intent, ESB_UNAVAILABLE);
    }

    private void writeExport(Request req, Uri target) {
        List<Uri> created = new ArrayList<>();
        try {
            checkExportActive(req);
            if (req.leaves.length == 1) {
                writeSingleExport(req, target);
            } else {
                ContentResolver resolver = activity.getContentResolver();
                Uri parent = DocumentsContract.buildDocumentUriUsingTree(target, DocumentsContract.getTreeDocumentId(target));
                for (int i = 0; i < req.leaves.length; i++) {
                    checkExportActive(req);
                    Uri doc = DocumentsContract.createDocument(resolver, parent, exportType(req.mimes[i]), req.leaves[i]);
                    if (doc == null) throw new DocumentTransfer.Failure("Cannot create " + req.leaves[i] + " there.");
                    created.add(doc);
                    try (OutputStream out = exportOutput(doc, "w")) {
                        readExport(req, i, out);
                    }
                }
                checkExportActive(req);
            }
        } catch (IOException | RuntimeException e) {
            Log.w(TAG, "export failed", e);
            boolean cleaned = removeCreatedDocuments(created);
            String message = failureMessage(e) + (cleaned ? "" : " Some files could not be removed from the selected folder.");
            int status = req.cancelled || !nat.valid(req.ticket) ? ESB_CANCELLED : ESB_ERROR;
            post(() -> finish(req, status, message));
            return;
        }
        int count = req.leaves.length;
        String message = count == 1 ? "Exported " + req.leaves[0] : "Exported " + count + " files";
        post(() -> {
            // The Activity or native ticket may have gone away after the last stream closed.
            if (!finish(req, ESB_OK, count, null, null, null, message) && !created.isEmpty())
                io.execute(() -> removeCreatedDocuments(created));
        });
    }

    private void checkExportActive(Request req) throws IOException {
        if (req.cancelled || !nat.valid(req.ticket)) throw new DocumentTransfer.Failure("Export cancelled.");
    }

    private OutputStream exportOutput(Uri doc, String mode) throws IOException {
        OutputStream out = activity.getContentResolver().openOutputStream(doc, mode);
        if (out == null) throw new DocumentTransfer.Failure("The destination is unavailable.");
        return out;
    }

    private void readExport(Request req, int i, OutputStream out) throws IOException {
        store.read(req, DocumentTransfer.BUCKET_OUTBOX, DocumentTransfer.inboxSubdir(req.id),
                req.leaves[i], req.sizes[i], out);
    }

    // CREATE_DOCUMENT may return an existing document selected for replacement. Verify the
    // entire guest source before opening that URI for writing; it is never ours to delete.
    private void writeSingleExport(Request req, Uri target) throws IOException {
        checkExportActive(req);
        checkFreeSpace(req.sizes[0]);
        File spool = File.createTempFile("export-", null, activity.getCacheDir());
        try (FileInputStream in = new FileInputStream(spool)) {
            try (OutputStream staged = new FileOutputStream(spool)) {
                Files.delete(spool.toPath()); // private inode is reclaimed even on process death
                readExport(req, 0, staged);
            }
            checkExportActive(req);
            try (OutputStream out = exportOutput(target, "wt")) {
                byte[] buf = new byte[32768];
                int n;
                while ((n = in.read(buf)) != -1) {
                    checkExportActive(req);
                    out.write(buf, 0, n);
                }
            }
        } finally { Files.deleteIfExists(spool.toPath()); }
    }

    private boolean removeCreatedDocuments(List<Uri> created) {
        boolean cleaned = true;
        for (Uri doc : created) {
            try {
                if (!DocumentsContract.deleteDocument(activity.getContentResolver(), doc)) cleaned = false;
            } catch (IOException | RuntimeException e) {
                Log.w(TAG, "cannot remove an incomplete export", e);
                cleaned = false;
            }
        }
        return cleaned;
    }

    // ------------------------------------------------------------------
    // Share sheet
    // ------------------------------------------------------------------

    private void startShare(long ticket, int app, long id, int[] kinds, byte[][] data, String[] mimes, long[] sizes) {
        Request req = admit(KIND_SHARE, ticket, app, id);
        if (req == null) return;
        int n = kinds == null ? 0 : kinds.length;
        StringBuilder text = new StringBuilder();
        List<Integer> files = new ArrayList<>();
        try {
            if (n < 1 || n > MAX_ITEMS || data == null || mimes == null || sizes == null ||
                    data.length != n || mimes.length != n || sizes.length != n) {
                throw new DocumentTransfer.Failure("Invalid share request.");
            }
            req.leaves = new String[n];
            req.mimes = new String[n];
            req.sizes = sizes.clone();
            long total = 0;
            for (int i = 0; i < n; i++) {
                String value = new String(data[i], StandardCharsets.UTF_8);
                switch (kinds[i]) {
                    case SHARE_TEXT:
                        if (value.isEmpty()) throw new DocumentTransfer.Failure("Invalid share text.");
                        break;
                    case SHARE_URL:
                        if (PresenterActivity.validateSafariUrl(value) == null) {
                            throw new DocumentTransfer.Failure("Only http and https links can be shared.");
                        }
                        break;
                    case SHARE_FILE:
                        DocumentTransfer.leaf(value);
                        if (sizes[i] < 0) throw new DocumentTransfer.Failure("Invalid share request.");
                        total = DocumentTransfer.addSize(total, sizes[i], LIMIT, "File exceeds the 1 GiB limit.");
                        req.leaves[i] = value;
                        req.mimes[i] = exportType(mimes[i]);
                        files.add(i);
                        continue;
                    default:
                        throw new DocumentTransfer.Failure("Invalid share request.");
                }
                if (text.length() > 0) text.append('\n');
                text.append(value);
            }
        } catch (DocumentTransfer.Failure e) {
            finish(req, ESB_ERROR, e.getMessage());
            return;
        }
        req.text = text.toString();
        req.fileItems = new int[files.size()];
        for (int i = 0; i < files.size(); i++) req.fileItems[i] = files.get(i);
        if (files.isEmpty()) {
            launchShare(req, new ArrayList<>());
            return;
        }
        req.working = true;
        io.execute(() -> stageShare(req));
    }

    private void stageShare(Request req) {
        List<Uri> uris = new ArrayList<>();
        String failure = null;
        File dir = null;
        try {
            if (req.cancelled || !nat.valid(req.ticket)) throw new DocumentTransfer.Failure("Share cancelled.");
            long totalBytes = 0;
            for (int i : req.fileItems) {
                totalBytes = DocumentTransfer.addSize(totalBytes, req.sizes[i], LIMIT, "File exceeds the 1 GiB limit.");
            }
            checkFreeSpace(totalBytes);
            String ticket = DocumentTransfer.inboxSubdir(req.id);
            String shareKey = String.format(Locale.ROOT, "r%016x", random.nextLong());
            File root = ShareFileProvider.root(activity);
            pruneShares(root, shareKey);
            dir = new File(root, shareKey);
            deleteTree(dir);
            if (!dir.mkdirs()) throw new DocumentTransfer.Failure("Cannot prepare the share.");
            req.shareDir = dir;
            for (int i : req.fileItems) {
                if (req.cancelled || !nat.valid(req.ticket)) throw new DocumentTransfer.Failure("Share cancelled.");
                File copy = new File(dir, req.leaves[i]);
                boolean done = false;
                try (OutputStream out = new FileOutputStream(copy)) {
                    store.read(req, DocumentTransfer.BUCKET_OUTBOX, ticket, req.leaves[i], req.sizes[i], out);
                    done = true;
                } finally {
                    if (!done) copy.delete();
                }
                Uri uri = ShareFileProvider.uriFor(shareKey, req.leaves[i]);
                ShareFileProvider.setType(uri, req.mimes[i]);
                uris.add(uri);
            }
            if (req.cancelled || !nat.valid(req.ticket)) throw new DocumentTransfer.Failure("Share cancelled.");
        } catch (IOException | RuntimeException e) {
            Log.w(TAG, "share staging failed", e);
            failure = failureMessage(e);
            if (dir != null) {
                deleteTree(dir);
                req.shareDir = null;
            }
        }
        String f = failure;
        post(() -> {
            if (pending != req) {
                File leftover = req.shareDir;
                req.shareDir = null;
                if (leftover != null) io.execute(() -> deleteTree(leftover));
                return;
            }
            req.working = false;
            if (!nat.valid(req.ticket)) {
                abortDisconnected(req);
            } else if (f != null) {
                finish(req, req.cancelled ? ESB_CANCELLED : ESB_ERROR, f);
            } else {
                launchShare(req, uris);
            }
        });
    }

    private void launchShare(Request req, List<Uri> uris) {
        Intent send;
        if (uris.isEmpty()) {
            send = new Intent(Intent.ACTION_SEND).setType("text/plain").putExtra(Intent.EXTRA_TEXT, req.text);
        } else {
            String type = req.mimes[req.fileItems[0]];
            for (int i : req.fileItems) if (!req.mimes[i].equals(type)) type = commonType(type, req.mimes[i]);
            if (uris.size() == 1) {
                send = new Intent(Intent.ACTION_SEND).putExtra(Intent.EXTRA_STREAM, uris.get(0));
            } else {
                send = new Intent(Intent.ACTION_SEND_MULTIPLE)
                        .putParcelableArrayListExtra(Intent.EXTRA_STREAM, new ArrayList<>(uris));
            }
            send.setType(type);
            if (!req.text.isEmpty()) send.putExtra(Intent.EXTRA_TEXT, req.text);
            ClipData clip = ClipData.newRawUri("", uris.get(0));
            for (int i = 1; i < uris.size(); i++) clip.addItem(new ClipData.Item(uris.get(i)));
            send.setClipData(clip);
            send.addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION);
        }
        req.shareAction = activity.getPackageName() + ".SHARE_CHOSEN." + Long.toHexString(random.nextLong());
        req.receiver = new BroadcastReceiver() {
            @Override public void onReceive(Context context, Intent intent) { onShareChosen(req, intent); }
        };
        IntentFilter filter = new IntentFilter(req.shareAction);
        if (Build.VERSION.SDK_INT >= 33) activity.registerReceiver(req.receiver, filter, Context.RECEIVER_NOT_EXPORTED);
        else activity.registerReceiver(req.receiver, filter);
        int mutable = Build.VERSION.SDK_INT >= 31 ? PendingIntent.FLAG_MUTABLE : 0; // the chooser adds the component
        PendingIntent chosen = PendingIntent.getBroadcast(activity, CODE_SHARE,
                new Intent(req.shareAction).setPackage(activity.getPackageName()),
                PendingIntent.FLAG_UPDATE_CURRENT | PendingIntent.FLAG_ONE_SHOT | mutable);
        launch(req, Intent.createChooser(send, null, chosen.getIntentSender()), ESB_UNAVAILABLE);
    }

    @SuppressWarnings("deprecation")
    private void onShareChosen(Request req, Intent intent) {
        ComponentName target = intent == null ? null : intent.getParcelableExtra(Intent.EXTRA_CHOSEN_COMPONENT);
        if (pending == req && target != null) finish(req, ESB_OK, null);
    }

    private void unregister(Request req) {
        if (req.receiver == null) return;
        try { activity.unregisterReceiver(req.receiver); } catch (IllegalArgumentException ignored) { }
        req.receiver = null;
    }

    static String commonType(String a, String b) {
        int sa = a.indexOf('/'), sb = b.indexOf('/');
        return sa > 0 && sa == sb && a.regionMatches(0, b, 0, sa) ? a.substring(0, sa) + "/*" : "*/*";
    }

    /** Old share copies: receivers may read a little after the chooser closes. */
    static void pruneShares(File root, String keep) {
        File[] dirs = root.listFiles();
        if (dirs == null) return;
        long cutoff = System.currentTimeMillis() - SHARE_KEEP_MS;
        for (File d : dirs) if (!d.getName().equals(keep) && d.lastModified() < cutoff) deleteTree(d);
    }

    static void deleteTree(File f) {
        File[] children = Files.isSymbolicLink(f.toPath()) ? null : f.listFiles();
        if (children != null) for (File c : children) deleteTree(c);
        f.delete();
    }

    // ------------------------------------------------------------------
    // Gallery import
    // ------------------------------------------------------------------

    static boolean photoPickerAvailable() {
        return Build.VERSION.SDK_INT >= 33 ||
                (Build.VERSION.SDK_INT >= 30 && SdkExtensions.getExtensionVersion(Build.VERSION_CODES.R) >= 2);
    }

    static Intent pickIntent(int filter, int limit) {
        if (photoPickerAvailable()) {
            Intent pick = new Intent(MediaStore.ACTION_PICK_IMAGES);
            if (filter == FILTER_IMAGES) pick.setType("image/*");
            else if (filter == FILTER_VIDEOS) pick.setType("video/*");
            if (limit > 1) pick.putExtra(MediaStore.EXTRA_PICK_IMAGES_MAX, Math.min(limit, MediaStore.getPickImagesMaxLimit()));
            return pick;
        }
        Intent pick = new Intent(Intent.ACTION_GET_CONTENT).addCategory(Intent.CATEGORY_OPENABLE);
        if (filter == FILTER_IMAGES) pick.setType("image/*");
        else if (filter == FILTER_VIDEOS) pick.setType("video/*");
        else pick.setType("*/*").putExtra(Intent.EXTRA_MIME_TYPES, new String[]{"image/*", "video/*"});
        if (limit > 1) pick.putExtra(Intent.EXTRA_ALLOW_MULTIPLE, true);
        return pick;
    }

    private void startPick(long ticket, int app, long id, int filter, int limit) {
        Request req = admit(KIND_PHOTO_PICK, ticket, app, id);
        if (req == null) return;
        if (filter < FILTER_IMAGES || filter > FILTER_BOTH || limit < 1 || limit > MAX_ITEMS) {
            finish(req, PHOTO_INVALID, null);
            return;
        }
        req.filter = filter;
        req.limit = limit;
        launch(req, pickIntent(filter, limit), PHOTO_UNAVAILABLE);
    }

    /** Distinct content: URIs in selection order, or null for anything else. */
    static List<Uri> selectedMedia(Intent data) {
        List<Uri> uris = new ArrayList<>();
        ClipData clip = data.getClipData();
        if (clip != null) {
            for (int i = 0; i < clip.getItemCount(); i++) {
                Uri uri = clip.getItemAt(i).getUri();
                if (uri == null) return null;
                if (!uris.contains(uri)) uris.add(uri);
            }
        }
        Uri single = data.getData();
        if (single != null && !uris.contains(single)) {
            if (!uris.isEmpty()) return null; // getData must repeat a clip item
            uris.add(single);
        }
        for (Uri uri : uris) if (!ContentResolver.SCHEME_CONTENT.equals(uri.getScheme())) return null;
        return uris;
    }

    /** photos_bridge.c prefix_ok: a signature check, not a decoder. */
    static int sniff(byte[] p, int n, long size) {
        if (n >= 3 && (p[0] & 0xff) == 0xff && (p[1] & 0xff) == 0xd8 && (p[2] & 0xff) == 0xff) return JPEG;
        byte[] png = {(byte) 137, 80, 78, 71, 13, 10, 26, 10};
        boolean isPng = n >= png.length;
        for (int i = 0; isPng && i < png.length; i++) isPng = p[i] == png[i];
        if (isPng) return PNG;
        if (n >= 16 && p[4] == 'f' && p[5] == 't' && p[6] == 'y' && p[7] == 'p') {
            long box = ((p[0] & 0xffL) << 24) | ((p[1] & 0xff) << 16) | ((p[2] & 0xff) << 8) | (p[3] & 0xff);
            String brand = new String(p, 8, 4, StandardCharsets.ISO_8859_1);
            if (box >= 16 && box <= size && (brand.equals("isom") || brand.equals("iso2") || brand.equals("mp41") ||
                    brand.equals("mp42") || brand.equals("avc1") || brand.equals("M4V "))) return MP4;
        }
        return 0;
    }

    static int sniff(File f) throws IOException {
        byte[] head = new byte[16];
        int n = 0;
        try (InputStream in = new FileInputStream(f)) {
            int r;
            while (n < head.length && (r = in.read(head, n, head.length - n)) > 0) n += r;
        }
        return sniff(head, n, f.length());
    }

    static String extension(int format) {
        return format == JPEG ? ".jpg" : format == PNG ? ".png" : ".mp4";
    }

    private void importMedia(Request req, List<Uri> uris) {
        int n = uris.size();
        int[] formats = new int[n];
        int[] sizes = new int[n];
        String[] leaves = new String[n];
        File[] spools = new File[n];
        File dir = null;
        int status = PHOTO_OK;
        String message = null;
        try {
            dir = new File(new File(activity.getCacheDir(), "pick"), DocumentTransfer.inboxSubdir(req.id));
            deleteTree(dir);
            if (!dir.mkdirs()) throw new DocumentTransfer.Failure("Cannot prepare the selection.");
            long total = 0;
            ContentResolver resolver = activity.getContentResolver();
            for (int i = 0; i < n; i++) {
                spools[i] = new File(dir, "item" + i);
                total += spool(req, nat, resolver, uris.get(i), spools[i], PHOTO_LIMIT - total);
                int format = sniff(spools[i]);
                if (format == 0 && (req.filter & FILTER_IMAGES) != 0 && isImage(resolver.getType(uris.get(i)))) {
                    total -= spools[i].length();
                    format = transcode(spools[i], PHOTO_LIMIT - total);
                    total += spools[i].length();
                }
                if (format == 0) throw new Rejected(PHOTO_INVALID, "Only JPEG, PNG, HEIC/WebP photos and MP4 videos can be imported.");
                if ((req.filter & (format == MP4 ? FILTER_VIDEOS : FILTER_IMAGES)) == 0) {
                    throw new Rejected(PHOTO_INVALID, format == MP4 ? "This app asked for photos only." : "This app asked for videos only.");
                }
                formats[i] = format;
                sizes[i] = (int) spools[i].length();
                leaves[i] = "Selection-" + (i + 1) + extension(format);
            }
            store.stagePhotos(req, formats, leaves, spools, () -> !req.cancelled && nat.valid(req.ticket));
        } catch (Rejected e) {
            status = e.status;
            message = e.getMessage();
        } catch (SecurityException e) {
            status = PHOTO_DENIED;
            message = failureMessage(e);
        } catch (IOException | RuntimeException e) {
            Log.w(TAG, "gallery import failed", e);
            status = req.cancelled ? PHOTO_CANCEL : PHOTO_IO;
            message = failureMessage(e);
        } finally {
            if (dir != null) deleteTree(dir);
        }
        int s = status;
        String m = message;
        post(() -> finish(req, s, 0, formats, leaves, sizes, m));
    }

    private static boolean isImage(String mime) {
        return mime != null && mime.toLowerCase(Locale.ROOT).startsWith("image/");
    }

    /** Copies one provider item into an app-private spool; at most budget bytes. */
    private static long spool(Request req, Native nat, ContentResolver resolver, Uri uri, File spool, long budget)
            throws IOException {
        if (req.cancelled || !nat.valid(req.ticket)) throw new DocumentTransfer.Failure("Import cancelled.");
        try (AssetFileDescriptor fd = resolver.openAssetFileDescriptor(uri, "r")) {
            if (fd == null) throw new DocumentTransfer.Failure("The gallery returned no file.");
            long declared = fd.getDeclaredLength();
            if (declared > budget) throw new Rejected(PHOTO_INVALID, "The selection exceeds the 64 MiB limit.");
            long total = 0;
            try (InputStream in = fd.createInputStream(); OutputStream out = new FileOutputStream(spool)) {
                byte[] buf = new byte[32768];
                int r;
                while ((r = in.read(buf)) != -1) {
                    if (req.cancelled || !nat.valid(req.ticket)) throw new DocumentTransfer.Failure("Import cancelled.");
                    if (r > budget - total) throw new Rejected(PHOTO_INVALID, "The selection exceeds the 64 MiB limit.");
                    total += r;
                    out.write(buf, 0, r);
                }
            }
            if (total == 0 || (declared >= 0 && declared != total)) throw new DocumentTransfer.Failure("Incomplete item from the gallery.");
            return total;
        }
    }

    /** HEIC, WebP, GIF or AVIF: the guest accepts JPEG/PNG, so re-encode one frame. */
    private static int transcode(File spool, long budget) throws IOException {
        Bitmap bitmap;
        try {
            bitmap = ImageDecoder.decodeBitmap(ImageDecoder.createSource(spool), (decoder, info, source) -> {
                long pixels = (long) info.getSize().getWidth() * info.getSize().getHeight();
                int sample = 1;
                while (pixels / ((long) sample * sample) > MAX_DECODED_PIXELS) sample *= 2;
                decoder.setTargetSampleSize(sample);
                decoder.setAllocator(ImageDecoder.ALLOCATOR_SOFTWARE);
            });
        } catch (IOException | RuntimeException e) {
            return 0;
        }
        File out = new File(spool.getPath() + ".jpg");
        try (OutputStream o = new FileOutputStream(out)) {
            if (!bitmap.compress(Bitmap.CompressFormat.JPEG, 92, o)) return 0;
        } finally {
            bitmap.recycle();
        }
        if (out.length() > budget) throw new Rejected(PHOTO_INVALID, "The selection exceeds the 64 MiB limit.");
        if (!out.renameTo(spool)) throw new DocumentTransfer.Failure("Cannot prepare the selection.");
        return sniff(spool) == JPEG ? JPEG : 0;
    }

    // ------------------------------------------------------------------
    // Save to gallery
    // ------------------------------------------------------------------

    private void startSave(long ticket, int app, long id, int format, byte[] leaf, long size, byte[] inline) {
        Request req = admit(KIND_MEDIA_SAVE, ticket, app, id);
        if (req == null) return;
        String name = leaf == null ? "" : new String(leaf, StandardCharsets.US_ASCII);
        try {
            DocumentTransfer.leaf(name);
        } catch (DocumentTransfer.Failure e) {
            name = "";
        }
        if (format < JPEG || format > MP4 || size <= 0 || size > PHOTO_LIMIT || name.isEmpty() ||
                name.length() > MAX_PHOTO_LEAF || (inline != null && (inline.length != size || size > INLINE_MAX ||
                sniff(inline, Math.min(inline.length, 16), size) != format))) {
            finish(req, PHOTO_INVALID, null);
            return;
        }
        req.format = format;
        req.leaves = new String[]{name};
        req.sizes = new long[]{size};
        req.inline = inline;
        req.working = true;
        io.execute(() -> saveMedia(req));
    }

    static String displayName(int format, long id, Date when) {
        return "ioswine-" + new SimpleDateFormat("yyyyMMdd-HHmmss", Locale.ROOT).format(when) + "-" +
                String.format(Locale.ROOT, "%04x", id & 0xffff) + extension(format);
    }

    private void saveMedia(Request req) {
        ContentResolver resolver = activity.getContentResolver();
        boolean video = req.format == MP4;
        Uri collection = video ? MediaStore.Video.Media.getContentUri(MediaStore.VOLUME_EXTERNAL_PRIMARY)
                : MediaStore.Images.Media.getContentUri(MediaStore.VOLUME_EXTERNAL_PRIMARY);
        String folder = (video ? "Movies" : "Pictures") + "/ioswine/";
        ContentValues values = new ContentValues();
        values.put(MediaStore.MediaColumns.DISPLAY_NAME, displayName(req.format, req.id, new Date()));
        values.put(MediaStore.MediaColumns.MIME_TYPE, req.format == JPEG ? "image/jpeg" : req.format == PNG ? "image/png" : "video/mp4");
        values.put(MediaStore.MediaColumns.RELATIVE_PATH, folder);
        values.put(MediaStore.MediaColumns.IS_PENDING, 1);
        Uri row = null;
        int status;
        String message;
        try {
            if (req.cancelled || !nat.valid(req.ticket)) throw new Rejected(PHOTO_CANCEL, null);
            row = resolver.insert(collection, values);
            if (row == null) throw new Rejected(PHOTO_UNAVAILABLE, "The Android gallery is unavailable.");
            try (OutputStream out = resolver.openOutputStream(row, "w")) {
                if (out == null) throw new DocumentTransfer.Failure("The Android gallery is unavailable.");
                if (req.inline != null) out.write(req.inline);
                else store.read(req, DocumentTransfer.BUCKET_MEDIA, DocumentTransfer.mediaTicket(req.id),
                        req.leaves[0], req.sizes[0], out);
            }
            // The guest left (or the Activity went away): never publish an
            // item whose result can no longer be reported.
            if (req.cancelled || !nat.valid(req.ticket)) throw new Rejected(PHOTO_CANCEL, null);
            ContentValues publish = new ContentValues();
            publish.put(MediaStore.MediaColumns.IS_PENDING, 0);
            if (resolver.update(row, publish, null, null) != 1) throw new DocumentTransfer.Failure("The gallery did not publish the item.");
            row = null;
            status = PHOTO_OK;
            message = "Saved to " + folder;
        } catch (Rejected e) {
            status = e.status;
            message = e.getMessage();
        } catch (SecurityException e) {
            status = PHOTO_DENIED;
            message = failureMessage(e);
        } catch (IOException | RuntimeException e) {
            Log.w(TAG, "gallery save failed", e);
            status = req.cancelled ? PHOTO_CANCEL : PHOTO_IO;
            message = failureMessage(e);
        } finally {
            if (row != null) {
                try { resolver.delete(row, null, null); } catch (RuntimeException ignored) { }
            }
        }
        int s = status;
        String m = message;
        post(() -> finish(req, s, m));
    }

    // ------------------------------------------------------------------
    // Native and helper bindings
    // ------------------------------------------------------------------

    private static native boolean nativeValid(long ticket);
    private static native boolean nativeFinishExport(long ticket, int status, int exported);
    private static native boolean nativeFinishShare(long ticket, int status);
    private static native boolean nativeFinishPhotoPick(long ticket, int status, int[] formats, String[] leaves, int[] sizes);
    private static native boolean nativeFinishMediaSave(long ticket, int status);

    static final Native NATIVE = new Native() {
        @Override public boolean valid(long ticket) { return nativeValid(ticket); }
        @Override public boolean finishExport(long ticket, int status, int exported) {
            return nativeFinishExport(ticket, status, exported);
        }
        @Override public boolean finishShare(long ticket, int status) { return nativeFinishShare(ticket, status); }
        @Override public boolean finishPhotoPick(long ticket, int status, int[] formats, String[] leaves, int[] sizes) {
            return nativeFinishPhotoPick(ticket, status, formats, leaves, sizes);
        }
        @Override public boolean finishMediaSave(long ticket, int status) { return nativeFinishMediaSave(ticket, status); }
    };

    /** libioswine-document-copy.so modes *-staged (IWC4) and *-photos (IWC5). */
    static final class HelperStore implements GuestStore {
        interface Transfer { int run(Process helper) throws IOException; }

        private final String helper;
        private final Native nat;

        HelperStore(Context context, Native nat) {
            helper = new File(context.getApplicationInfo().nativeLibraryDir, "libioswine-document-copy.so").getPath();
            this.nat = nat;
        }

        @Override public void read(Request req, int bucket, String ticket, String leaf, long size, OutputStream out)
                throws IOException {
            byte[] name = DocumentTransfer.leaf(leaf);
            DocumentTransfer.Commit active = () -> !req.cancelled && nat.valid(req.ticket);
            Transfer t = h -> DocumentTransfer.receiveStaged(h, req.app, bucket, ticket, name, size, out, active);
            int result = run(req, "staged", false, t);
            if (result == 'P') result = run(req, "staged", true, t);
            if (result != 'D') throw new DocumentTransfer.Failure(message(result));
        }

        @Override public void stagePhotos(Request req, int[] formats, String[] leaves, File[] spools,
                                          DocumentTransfer.Commit commit) throws IOException {
            Transfer t = h -> DocumentTransfer.sendPhotos(h, req.app, req.id, formats, leaves, spools, commit);
            int result = run(req, "photos", false, t);
            if (result == 'P') result = run(req, "photos", true, t);
            if (result != 'D') throw new DocumentTransfer.Failure(message(result));
        }

        static String message(int result) {
            switch (result) {
                case 'H': return "The app's staged file is missing.";
                case 'S': return "The app's staged file is unsafe to read.";
                case 'L': return "The file changed size or exceeds the 1 GiB limit.";
                case 'T': return "Cannot copy in the app's container. Check space and retry.";
                case 'N': return "Invalid file name.";
                default: return "Copy helper unavailable or interrupted.";
            }
        }

        private int run(Request req, String mode, boolean root, Transfer transfer) throws IOException {
            if (req.cancelled || !nat.valid(req.ticket)) throw new DocumentTransfer.Failure("Cancelled.");
            String command = "exec '" + helper.replace("'", "'\\''") + "' " + (root ? "root-owned-" : "shell-") + mode;
            Process p = startSu(root ? "0" : "2000", command);
            try {
                synchronized (req) {
                    if (req.cancelled || !nat.valid(req.ticket)) throw new DocumentTransfer.Failure("Cancelled.");
                    req.helper = p;
                }
                return transfer.run(p);
            } finally {
                synchronized (req) { req.helper = null; }
                p.destroy();
            }
        }

        // Same rules as PresenterActivity.startSu: trusted PATH only, no name in argv.
        private static Process startSu(String uid, String command) throws IOException {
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
    }
}
