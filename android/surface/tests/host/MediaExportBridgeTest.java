package org.ioswine.surface;

import android.app.Activity;
import android.content.ClipData;
import android.content.ComponentName;
import android.content.ContentProvider;
import android.content.ContentUris;
import android.content.ContentValues;
import android.content.Intent;
import android.content.pm.ProviderInfo;
import android.content.res.AssetFileDescriptor;
import android.database.Cursor;
import android.net.Uri;
import android.os.CancellationSignal;
import android.os.Looper;
import android.os.ParcelFileDescriptor;
import android.provider.DocumentsContract;
import android.provider.DocumentsProvider;
import android.provider.MediaStore;
import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.FileNotFoundException;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.io.RandomAccessFile;
import java.lang.reflect.Field;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.HashMap;
import java.util.HashSet;
import java.util.List;
import java.util.Map;
import java.util.Set;
import java.util.concurrent.TimeUnit;
import org.junit.After;
import org.junit.Before;
import org.junit.Test;
import org.junit.runner.RunWith;
import org.robolectric.Robolectric;
import org.robolectric.RobolectricTestRunner;
import org.robolectric.android.controller.ActivityController;
import org.robolectric.annotation.Config;
import org.robolectric.shadows.ShadowActivity;
import org.robolectric.shadows.ShadowToast;
import static org.junit.Assert.*;
import static org.robolectric.Shadows.shadowOf;

/**
 * MediaExportBridge against Robolectric's framework: real intents, real
 * ContentResolver -> provider streams, ShareFileProvider and a MediaStore
 * double. The native ticket table and the copy helper are faked with the
 * same single-shot semantics as media_export_bridge.c / document_copy.c.
 */
@RunWith(RobolectricTestRunner.class)
@Config(sdk = 35, manifest = Config.NONE, shadows = PresenterPickerTest.Tickets.class)
public class MediaExportBridgeTest {
    // ---- doubles ---------------------------------------------------

    /** media_export_bridge.c semantics: a ticket answers once, then is gone. */
    static final class Tickets implements MediaExportBridge.Native {
        final Set<Long> live = new HashSet<>();
        final List<String> finished = new ArrayList<>();
        int[] formats;
        String[] leaves;
        int[] sizes;

        private boolean take(long ticket, String what) {
            boolean ok = live.remove(ticket);
            finished.add(ticket + ":" + what + (ok ? "" : ":stale"));
            return ok;
        }
        @Override public boolean valid(long ticket) { return live.contains(ticket); }
        @Override public boolean finishExport(long ticket, int status, int exported) {
            return take(ticket, "export=" + status + "/" + exported);
        }
        @Override public boolean finishShare(long ticket, int status) { return take(ticket, "share=" + status); }
        @Override public boolean finishPhotoPick(long ticket, int status, int[] f, String[] l, int[] s) {
            formats = f; leaves = l; sizes = s;
            return take(ticket, "pick=" + status);
        }
        @Override public boolean finishMediaSave(long ticket, int status) { return take(ticket, "save=" + status); }
    }

    /** document_copy.c IWC4/IWC5 over a directory: root/<app>/tmp/<bucket>/<ticket>/<leaf>. */
    static final class Store implements MediaExportBridge.GuestStore {
        final File root;
        Runnable duringRead;
        final List<String> staged = new ArrayList<>();
        Store(File root) { this.root = root; }

        File file(int app, String bucket, String ticket, String leaf) {
            return new File(new File(new File(new File(new File(root, String.valueOf(app)), "tmp"), bucket), ticket), leaf);
        }

        @Override public void read(MediaExportBridge.Request req, int bucket, String ticket, String leaf, long size,
                                   OutputStream out) throws IOException {
            File f = file(req.app, bucket == DocumentTransfer.BUCKET_OUTBOX ? "Outbox" : "ioswine-media", ticket, leaf);
            if (!f.isFile()) throw new DocumentTransfer.Failure(MediaExportBridge.HelperStore.message('H'));
            if (f.length() != size) throw new DocumentTransfer.Failure(MediaExportBridge.HelperStore.message('L'));
            byte[] buf = new byte[32768];
            try (InputStream in = new java.io.FileInputStream(f)) {
                int n;
                while ((n = in.read(buf)) != -1) {
                    out.write(buf, 0, n);
                    if (duringRead != null) duringRead.run();
                }
            }
            if (size == 0 && duringRead != null) duringRead.run();
        }

        @Override public void stagePhotos(MediaExportBridge.Request req, int[] formats, String[] leaves, File[] spools,
                                          DocumentTransfer.Commit commit) throws IOException {
            if (!commit.allowed()) throw new DocumentTransfer.Failure("Import interrupted before saving.");
            File dir = new File(new File(new File(new File(root, String.valueOf(req.app)), "tmp"), "Inbox"),
                    DocumentTransfer.mediaTicket(req.id));
            if (!dir.mkdirs()) throw new DocumentTransfer.Failure(MediaExportBridge.HelperStore.message('T'));
            for (int i = 0; i < leaves.length; i++) {
                Files.copy(spools[i].toPath(), new File(dir, leaves[i]).toPath());
                staged.add(leaves[i] + ":" + formats[i] + ":" + spools[i].length());
            }
        }
    }

    /** A writable SAF folder. DocumentsProvider handles the real tree URI and create/delete calls. */
    public static final class Docs extends DocumentsProvider {
        static final String AUTHORITY = "test.docs", FOLDER = "selected";
        static File dir;
        @Override public boolean onCreate() { return true; }
        @Override public boolean isChildDocument(String parent, String child) {
            return FOLDER.equals(parent) && new File(dir, child).isFile();
        }
        @Override public String createDocument(String parent, String mime, String name) throws FileNotFoundException {
            if (!FOLDER.equals(parent)) throw new FileNotFoundException(parent);
            File file = new File(dir, name);
            try {
                for (int i = 2; !file.createNewFile(); i++) file = new File(dir, i + "-" + name);
            } catch (IOException e) { throw new FileNotFoundException(name); }
            return file.getName();
        }
        @Override public void deleteDocument(String id) throws FileNotFoundException {
            if (!new File(dir, id).delete()) throw new FileNotFoundException(id);
        }
        @Override public ParcelFileDescriptor openDocument(String id, String mode, CancellationSignal signal) throws FileNotFoundException {
            return ParcelFileDescriptor.open(new File(dir, id), ParcelFileDescriptor.parseMode(mode));
        }
        @Override public Cursor queryRoots(String[] projection) { throw new UnsupportedOperationException(); }
        @Override public Cursor queryDocument(String id, String[] projection) { throw new UnsupportedOperationException(); }
        @Override public Cursor queryChildDocuments(String parent, String[] projection, String order) { throw new UnsupportedOperationException(); }
    }

    /** A gallery provider for picker results. */
    public static final class Gallery extends ContentProvider {
        static final Map<String, File> files = new HashMap<>();
        static final Map<String, String> types = new HashMap<>();
        static final Set<String> denied = new HashSet<>();
        @Override public boolean onCreate() { return true; }
        @Override public AssetFileDescriptor openAssetFile(Uri uri, String mode) throws FileNotFoundException {
            if (denied.contains(uri.toString())) throw new SecurityException("revoked");
            File f = files.get(uri.toString());
            if (f == null) throw new FileNotFoundException();
            return new AssetFileDescriptor(ParcelFileDescriptor.open(f, ParcelFileDescriptor.MODE_READ_ONLY), 0,
                    AssetFileDescriptor.UNKNOWN_LENGTH);
        }
        @Override public Cursor query(Uri u, String[] p, String s, String[] a, String o) { return null; }
        @Override public String getType(Uri uri) { return types.get(uri.toString()); }
        @Override public Uri insert(Uri uri, ContentValues values) { return null; }
        @Override public int delete(Uri uri, String s, String[] a) { return 0; }
        @Override public int update(Uri uri, ContentValues v, String s, String[] a) { return 0; }
    }

    /** MediaStore double: insert, write, IS_PENDING publish, delete. */
    public static final class Media extends ContentProvider {
        static final Map<Long, ContentValues> rows = new HashMap<>();
        static final Map<Long, File> data = new HashMap<>();
        static final List<String> log = new ArrayList<>();
        static File dir;
        static boolean denyInsert, refusePublish, nullInsert;
        static long next;
        @Override public boolean onCreate() { return true; }
        @Override public Uri insert(Uri uri, ContentValues values) {
            if (denyInsert) throw new SecurityException("no");
            if (nullInsert) return null;
            long id = ++next;
            rows.put(id, new ContentValues(values));
            data.put(id, new File(dir, "row" + id));
            log.add("insert " + uri.getPathSegments().get(1) + " pending=" + values.getAsInteger(MediaStore.MediaColumns.IS_PENDING));
            return ContentUris.withAppendedId(uri, id);
        }
        @Override public ParcelFileDescriptor openFile(Uri uri, String mode) throws FileNotFoundException {
            File f = data.get(ContentUris.parseId(uri));
            if (f == null) throw new FileNotFoundException();
            return ParcelFileDescriptor.open(f, ParcelFileDescriptor.parseMode(mode));
        }
        @Override public int update(Uri uri, ContentValues v, String s, String[] a) {
            long id = ContentUris.parseId(uri);
            if (refusePublish || !rows.containsKey(id)) return 0;
            rows.get(id).putAll(v);
            log.add("update pending=" + v.getAsInteger(MediaStore.MediaColumns.IS_PENDING));
            return 1;
        }
        @Override public int delete(Uri uri, String s, String[] a) {
            long id = ContentUris.parseId(uri);
            log.add("delete " + id);
            data.remove(id);
            return rows.remove(id) == null ? 0 : 1;
        }
        @Override public Cursor query(Uri u, String[] p, String s, String[] a, String o) { return null; }
        @Override public String getType(Uri uri) { return null; }
    }

    // ---- fixture ---------------------------------------------------

    private File tmp;
    private Tickets tickets;
    private Store store;
    private ActivityController<Activity> controller;
    private Activity activity;
    private MediaExportBridge bridge;
    private boolean otherBusy;

    @Before public void setUp() throws Exception {
        tmp = Files.createTempDirectory("media-bridge").toFile();
        tickets = new Tickets();
        store = new Store(new File(tmp, "home"));
        controller = Robolectric.buildActivity(Activity.class).setup();
        activity = controller.get();
        bridge = new MediaExportBridge(activity, tickets, store, Runnable::run, () -> otherBusy);
        Docs.dir = Files.createDirectory(tmp.toPath().resolve("docs")).toFile();
        Gallery.files.clear();
        Gallery.types.clear();
        Gallery.denied.clear();
        Media.rows.clear();
        Media.data.clear();
        Media.log.clear();
        Media.dir = new File(tmp, "media");
        Media.dir.mkdirs();
        Media.denyInsert = Media.refusePublish = Media.nullInsert = false;
        ProviderInfo docs = new ProviderInfo();
        docs.authority = Docs.AUTHORITY;
        docs.exported = docs.grantUriPermissions = true;
        docs.readPermission = docs.writePermission = android.Manifest.permission.MANAGE_DOCUMENTS;
        Robolectric.buildContentProvider(Docs.class).create(docs);
        Robolectric.buildContentProvider(Gallery.class).create("test.gallery");
        Robolectric.buildContentProvider(Media.class).create(MediaStore.AUTHORITY);
        Robolectric.buildContentProvider(ShareFileProvider.class).create(ShareFileProvider.AUTHORITY);
    }

    @After public void tearDown() {
        MediaExportBridge.deleteTree(tmp);
    }

    private long ticket(long t) {
        tickets.live.add(t);
        return t;
    }

    private File stage(int app, String bucket, String ticket, String leaf, byte[] data) throws IOException {
        File f = store.file(app, bucket, ticket, leaf);
        f.getParentFile().mkdirs();
        Files.write(f.toPath(), data);
        return f;
    }

    private ShadowActivity.IntentForResult started() {
        ShadowActivity.IntentForResult r = shadowOf(activity).getNextStartedActivityForResult();
        assertNotNull("nothing started", r);
        return r;
    }

    private static byte[] utf8(String s) { return s.getBytes(StandardCharsets.UTF_8); }

    private static byte[] bytes(int n, int seed) {
        byte[] b = new byte[n];
        for (int i = 0; i < n; i++) b[i] = (byte) (i * 31 + seed);
        return b;
    }

    static byte[] jpeg(int n) {
        byte[] b = bytes(n, 3);
        b[0] = (byte) 0xff; b[1] = (byte) 0xd8; b[2] = (byte) 0xff;
        return b;
    }

    static byte[] png(int n) {
        byte[] b = bytes(n, 5);
        System.arraycopy(new byte[]{(byte) 137, 80, 78, 71, 13, 10, 26, 10}, 0, b, 0, 8);
        return b;
    }

    static byte[] mp4(int n) {
        byte[] b = bytes(n, 9);
        byte[] head = {0, 0, 0, 24, 'f', 't', 'y', 'p', 'm', 'p', '4', '2', 0, 0, 0, 0, 'i', 's', 'o', 'm', 'm', 'p', '4', '2'};
        System.arraycopy(head, 0, b, 0, head.length);
        return b;
    }

    private Uri doc(String name) {
        return DocumentsContract.buildDocumentUri(Docs.AUTHORITY, name);
    }

    private Uri gallery(String name, byte[] data, String type) throws IOException {
        Uri uri = Uri.parse("content://test.gallery/media/" + name);
        File f = new File(tmp, "gallery-" + name);
        Files.write(f.toPath(), data);
        Gallery.files.put(uri.toString(), f);
        Gallery.types.put(uri.toString(), type);
        return uri;
    }

    private static void idle() { shadowOf(Looper.getMainLooper()).idle(); }

    // ---- file export -----------------------------------------------

    @Test public void exportCreateDocumentWritesTheStagedFile() throws Exception {
        byte[] json = utf8("{\"backup\":\"Aidoku 本\"}");
        stage(0, "Outbox", "r0000000000000011", "Aidoku 本.aib", json);
        bridge.requestExport(ticket(1), 0, 0x11, 0, new byte[][]{utf8("Aidoku 本.aib")},
                new String[]{"application/json"}, new long[]{json.length});
        assertTrue(bridge.busy());
        ShadowActivity.IntentForResult r = started();
        assertEquals(MediaExportBridge.CODE_EXPORT, r.requestCode);
        assertEquals(Intent.ACTION_CREATE_DOCUMENT, r.intent.getAction());
        assertTrue(r.intent.hasCategory(Intent.CATEGORY_OPENABLE));
        assertEquals("application/json", r.intent.getType());
        assertEquals("Aidoku 本.aib", r.intent.getStringExtra(Intent.EXTRA_TITLE));
        Uri target = doc("out.aib");
        assertTrue(bridge.onActivityResult(r.requestCode, Activity.RESULT_OK, new Intent().setData(target)));
        assertEquals(Arrays.asList("1:export=0/1"), tickets.finished);
        assertArrayEquals(json, Files.readAllBytes(new File(Docs.dir, "out.aib").toPath()));
        assertFalse(bridge.busy());
        assertEquals("Exported Aidoku 本.aib", ShadowToast.getTextOfLatestToast());
        // A duplicate result is consumed and changes nothing.
        assertTrue(bridge.onActivityResult(r.requestCode, Activity.RESULT_OK, new Intent().setData(target)));
        assertEquals(1, tickets.finished.size());
    }

    @Test public void exportCancelAndUnknownTypes() throws Exception {
        bridge.requestExport(ticket(1), 1, 0x12, 1, new byte[][]{utf8("feed.opml")}, new String[]{"x;y"}, new long[]{3});
        ShadowActivity.IntentForResult r = started();
        assertEquals("application/octet-stream", r.intent.getType()); // never an unchecked MIME
        bridge.onActivityResult(r.requestCode, Activity.RESULT_CANCELED, null);
        assertEquals(Arrays.asList("1:export=1/0"), tickets.finished);
        // A non-content destination is a cancel, not a write.
        bridge.requestExport(ticket(2), 1, 0x13, 0, new byte[][]{utf8("a.txt")}, new String[]{"text/plain"}, new long[]{1});
        r = started();
        bridge.onActivityResult(r.requestCode, Activity.RESULT_OK, new Intent().setData(Uri.parse("file:///sdcard/a.txt")));
        assertEquals("2:export=1/0", tickets.finished.get(1));
        assertNull(shadowOf(activity).getNextStartedActivityForResult());
    }

    @Test public void failedSingleExportPreservesTheExistingDocument() throws Exception {
        byte[] original = utf8("user's existing document\n");
        File existing = new File(Docs.dir, "gone.json");
        Files.write(existing.toPath(), original);
        bridge.requestExport(ticket(1), 0, 0x14, 0, new byte[][]{utf8("gone.json")}, new String[]{"application/json"},
                new long[]{5});
        ShadowActivity.IntentForResult r = started();
        bridge.onActivityResult(r.requestCode, Activity.RESULT_OK, new Intent().setData(doc("gone.json")));
        assertEquals(Arrays.asList("1:export=2/0"), tickets.finished);
        assertArrayEquals(original, Files.readAllBytes(existing.toPath()));
        assertEquals("The app's staged file is missing.", ShadowToast.getTextOfLatestToast());
    }

    private static final byte[] TEXT = utf8("ioswine SAF\n");
    private static final byte[] BINARY = {0, 1, (byte) 0xff, 10, (byte) 0x80};

    private ShadowActivity.IntentForResult requestFolderExport() throws Exception {
        stage(0, "Outbox", "r0000000000000015", "note.txt", TEXT);
        stage(0, "Outbox", "r0000000000000015", "bytes.bin", BINARY);
        bridge.requestExport(ticket(1), 0, 0x15, 0, new byte[][]{utf8("note.txt"), utf8("bytes.bin")},
                new String[]{"text/plain", "application/octet-stream"}, new long[]{TEXT.length, BINARY.length});
        ShadowActivity.IntentForResult r = started();
        assertEquals(Intent.ACTION_OPEN_DOCUMENT_TREE, r.intent.getAction());
        assertTrue((r.intent.getFlags() & Intent.FLAG_GRANT_WRITE_URI_PERMISSION) != 0);
        return r;
    }

    private Intent chosenFolder() {
        return new Intent().setData(DocumentsContract.buildTreeDocumentUri(Docs.AUTHORITY, Docs.FOLDER));
    }

    @Test public void chosenFolderGetsBothFilesWithoutOverwritingACollision() throws Exception {
        byte[] original = utf8("original\n");
        File existing = new File(Docs.dir, "note.txt");
        Files.write(existing.toPath(), original);
        int code = requestFolderExport().requestCode;
        bridge.onActivityResult(code, Activity.RESULT_OK, chosenFolder());
        bridge.onActivityResult(code, Activity.RESULT_OK, chosenFolder()); // duplicate result
        assertEquals(Arrays.asList("1:export=0/2"), tickets.finished);
        assertEquals(3, Docs.dir.list().length);
        assertArrayEquals(original, Files.readAllBytes(existing.toPath()));
        assertArrayEquals(TEXT, Files.readAllBytes(new File(Docs.dir, "2-note.txt").toPath()));
        assertArrayEquals(BINARY, Files.readAllBytes(new File(Docs.dir, "bytes.bin").toPath()));
    }

    @Test public void folderCancelCreatesNoDocuments() throws Exception {
        int code = requestFolderExport().requestCode;
        bridge.onActivityResult(code, Activity.RESULT_CANCELED, null);
        bridge.onActivityResult(code, Activity.RESULT_OK, chosenFolder());
        assertEquals(Arrays.asList("1:export=1/0"), tickets.finished);
        assertEquals(0, Docs.dir.list().length);
    }

    @Test public void secondCopyFailureRollsBackOnlyTheCreatedDocuments() throws Exception {
        byte[] original = utf8("user's original note");
        File existing = new File(Docs.dir, "note.txt");
        Files.write(existing.toPath(), original);
        int code = requestFolderExport().requestCode;
        // The helper fails after the second destination has received its first bytes.
        store.duringRead = () -> {
            if (new File(Docs.dir, "bytes.bin").exists()) throw new IllegalStateException("interrupted");
        };
        bridge.onActivityResult(code, Activity.RESULT_OK, chosenFolder());
        assertEquals(Arrays.asList("1:export=2/0"), tickets.finished);
        assertArrayEquals(new String[]{"note.txt"}, Docs.dir.list());
        assertArrayEquals(original, Files.readAllBytes(existing.toPath()));
    }

    @Test public void destroyDuringFolderExportRollsBackTheCopy() throws Exception {
        int code = requestFolderExport().requestCode;
        store.duringRead = bridge::onDestroy;
        bridge.onActivityResult(code, Activity.RESULT_OK, chosenFolder());
        assertEquals(Arrays.asList("1:export=1/0"), tickets.finished);
        assertEquals(0, Docs.dir.list().length);
    }

    @Test public void exportRejectsBadNamesBeforeAnyIntent() throws Exception {
        bridge.requestExport(ticket(1), 0, 0x16, 0, new byte[][]{utf8("../x")}, new String[]{"text/plain"}, new long[]{1});
        assertEquals(Arrays.asList("1:export=2/0"), tickets.finished);
        assertNull(shadowOf(activity).getNextStartedActivityForResult());
        bridge.requestExport(ticket(2), 0, 0x17, 0, new byte[][]{utf8("big.bin")}, new String[]{"text/plain"},
                new long[]{DocumentTransfer.LIMIT + 1});
        assertEquals("2:export=2/0", tickets.finished.get(1));
        assertFalse(bridge.busy());
    }

    // ---- share sheet -----------------------------------------------

    private Intent chooserTarget(ShadowActivity.IntentForResult r) {
        assertEquals(MediaExportBridge.CODE_SHARE, r.requestCode);
        assertEquals(Intent.ACTION_CHOOSER, r.intent.getAction());
        // API 35 files the chosen-target callback under its new key.
        assertTrue(r.intent.hasExtra(Intent.EXTRA_CHOSEN_COMPONENT_INTENT_SENDER) ||
                r.intent.hasExtra("android.intent.extra.CHOOSER_RESULT_INTENT_SENDER"));
        return r.intent.getParcelableExtra(Intent.EXTRA_INTENT);
    }

    private void choose(MediaExportBridge.Request req) {
        activity.sendBroadcast(new Intent(req.shareAction).setPackage(activity.getPackageName())
                .putExtra(Intent.EXTRA_CHOSEN_COMPONENT, new ComponentName("com.example.mail", ".Compose")));
        idle();
    }

    @Test public void shareTextCompletesWhenATargetIsChosen() throws Exception {
        bridge.requestShare(ticket(1), 0, 0x21, new int[]{MediaExportBridge.SHARE_TEXT},
                new byte[][]{utf8("Chapter 12 \uD83D\uDCDA")}, new String[]{null}, new long[]{0});
        MediaExportBridge.Request req = bridge.pending();
        Intent send = chooserTarget(started());
        assertEquals(Intent.ACTION_SEND, send.getAction());
        assertEquals("text/plain", send.getType());
        assertEquals("Chapter 12 \uD83D\uDCDA", send.getStringExtra(Intent.EXTRA_TEXT));
        assertTrue(tickets.finished.isEmpty());
        choose(req);
        assertEquals(Arrays.asList("1:share=0"), tickets.finished);
        // The chooser returning afterwards is consumed without a second answer.
        assertTrue(bridge.onActivityResult(MediaExportBridge.CODE_SHARE, Activity.RESULT_CANCELED, null));
        shadowOf(Looper.getMainLooper()).idleFor(1, TimeUnit.SECONDS);
        assertEquals(1, tickets.finished.size());
    }

    @Test public void shareUrlWithoutChoiceIsCancelled() throws Exception {
        String url = "https://example.org/watch?v=abc";
        bridge.requestShare(ticket(1), 1, 0x22, new int[]{MediaExportBridge.SHARE_URL, MediaExportBridge.SHARE_TEXT},
                new byte[][]{utf8(url), utf8("Look")}, new String[]{null, null}, new long[]{0, 0});
        Intent send = chooserTarget(started());
        assertEquals(url + "\nLook", send.getStringExtra(Intent.EXTRA_TEXT));
        bridge.onActivityResult(MediaExportBridge.CODE_SHARE, Activity.RESULT_CANCELED, null);
        assertTrue(tickets.finished.isEmpty()); // a chosen-target broadcast may still be in flight
        shadowOf(Looper.getMainLooper()).idleFor(MediaExportBridge.CHOOSER_SETTLE_MS, TimeUnit.MILLISECONDS);
        assertEquals(Arrays.asList("1:share=1"), tickets.finished);
        assertFalse(bridge.busy());
    }

    @Test public void shareRefusesNonHttpLinks() throws Exception {
        for (String bad : new String[]{"javascript:alert(1)", "file:///data/x", "content://x/y", "intent://x#Intent;end"}) {
            long t = ticket(tickets.finished.size() + 1);
            bridge.requestShare(t, 0, 0x23 + t, new int[]{MediaExportBridge.SHARE_URL}, new byte[][]{utf8(bad)},
                    new String[]{null}, new long[]{0});
            assertEquals(t + ":share=2", tickets.finished.get(tickets.finished.size() - 1));
        }
        assertNull(shadowOf(activity).getNextStartedActivityForResult());
    }

    @Test public void shareFileThroughTheProvider() throws Exception {
        byte[] json = utf8("{\"certificate\":1}");
        stage(2, "Outbox", "r0000000000000031", "Feather cert.json", json);
        bridge.requestShare(ticket(1), 2, 0x31, new int[]{MediaExportBridge.SHARE_FILE, MediaExportBridge.SHARE_TEXT},
                new byte[][]{utf8("Feather cert.json"), utf8("My cert")}, new String[]{"application/json", null},
                new long[]{json.length, 0});
        MediaExportBridge.Request req = bridge.pending();
        Intent send = chooserTarget(started());
        assertEquals(Intent.ACTION_SEND, send.getAction());
        assertEquals("application/json", send.getType());
        assertEquals("My cert", send.getStringExtra(Intent.EXTRA_TEXT));
        Uri stream = send.getParcelableExtra(Intent.EXTRA_STREAM);
        assertTrue(stream.toString().matches("content://org\\.ioswine\\.surface\\.share/r[0-9a-f]{16}/Feather%20cert\\.json"));
        assertFalse(stream.toString().contains("/r0000000000000031/"));
        assertTrue((send.getFlags() & Intent.FLAG_GRANT_READ_URI_PERMISSION) != 0);
        assertEquals(stream, send.getClipData().getItemAt(0).getUri());
        try (InputStream in = activity.getContentResolver().openInputStream(stream)) {
            assertArrayEquals(json, readAll(in));
        }
        assertEquals("application/json", activity.getContentResolver().getType(stream));
        try (Cursor c = activity.getContentResolver().query(stream, null, null, null, null)) {
            assertTrue(c.moveToFirst());
            assertEquals("Feather cert.json", c.getString(0));
            assertEquals(json.length, c.getLong(1));
        }
        choose(req);
        assertEquals(Arrays.asList("1:share=0"), tickets.finished);
    }

    @Test public void shareSeveralFilesAndPruneOldCopies() throws Exception {
        File old = new File(ShareFileProvider.root(activity), "r00000000000000aa");
        old.mkdirs();
        Files.write(new File(old, "stale.txt").toPath(), utf8("x"));
        old.setLastModified(System.currentTimeMillis() - 2 * 60 * 60 * 1000L);
        stage(0, "Outbox", "r0000000000000032", "a.png", png(20));
        stage(0, "Outbox", "r0000000000000032", "b.jpg", jpeg(20));
        bridge.requestShare(ticket(1), 0, 0x32, new int[]{MediaExportBridge.SHARE_FILE, MediaExportBridge.SHARE_FILE},
                new byte[][]{utf8("a.png"), utf8("b.jpg")}, new String[]{"image/png", "image/jpeg"}, new long[]{20, 20});
        Intent send = chooserTarget(started());
        assertEquals(Intent.ACTION_SEND_MULTIPLE, send.getAction());
        assertEquals("image/*", send.getType());
        ArrayList<Uri> streams = send.getParcelableArrayListExtra(Intent.EXTRA_STREAM);
        assertEquals(2, streams.size());
        assertEquals(2, send.getClipData().getItemCount());
        assertFalse(old.exists());
        assertEquals("*/*", MediaExportBridge.commonType("image/png", "application/json"));
    }

    @Test public void shareStagingFailureIsAnError() throws Exception {
        bridge.requestShare(ticket(1), 0, 0x33, new int[]{MediaExportBridge.SHARE_FILE}, new byte[][]{utf8("missing.txt")},
                new String[]{"text/plain"}, new long[]{3});
        assertEquals(Arrays.asList("1:share=2"), tickets.finished);
        assertNull(shadowOf(activity).getNextStartedActivityForResult());
    }

    @Test public void shareProviderServesOnlyShareCopies() throws Exception {
        ShareFileProvider provider = Robolectric.buildContentProvider(ShareFileProvider.class)
                .create(ShareFileProvider.AUTHORITY).get();
        File root = ShareFileProvider.root(activity);
        File dir = new File(root, "r0000000000000041");
        dir.mkdirs();
        Files.write(new File(dir, "ok.txt").toPath(), utf8("ok"));
        File secret = new File(activity.getCacheDir(), "secret.txt");
        Files.write(secret.toPath(), utf8("secret"));
        Files.write(new File(activity.getFilesDir(), "status.json").toPath(), utf8("{}"));
        Files.createSymbolicLink(new File(dir, "link.txt").toPath(), secret.toPath());
        Files.createSymbolicLink(new File(root, "r0000000000000042").toPath(), activity.getCacheDir().toPath());

        String base = "content://" + ShareFileProvider.AUTHORITY + "/";
        assertNotNull(provider.resolve(Uri.parse(base + "r0000000000000041/ok.txt")));
        for (String bad : new String[]{
                "r0000000000000041/..%2F..%2Fsecret.txt", "r0000000000000041/../../secret.txt",
                "r0000000000000041/%2E%2E", "r0000000000000041/..", "../secret.txt", "secret.txt",
                "share/r0000000000000041/ok.txt", "r0000000000000041", "r000000000000004G/ok.txt",
                "R0000000000000041/ok.txt", "r0000000000000041/ok.txt/x", "r0000000000000041/link.txt",
                "r0000000000000042/secret.txt", "r0000000000000041/missing.txt",
                "r0000000000000041/sub%5Cx", "r0000000000000041/a%00b"}) {
            assertNull(bad, provider.resolve(Uri.parse(base + bad)));
            try {
                provider.openFile(Uri.parse(base + bad), "r");
                fail("served " + bad);
            } catch (FileNotFoundException expected) {
                // refused
            }
            assertNull(provider.query(Uri.parse(base + bad), null, null, null, null));
        }
        assertNull(provider.resolve(Uri.parse("content://other.authority/r0000000000000041/ok.txt")));
        assertNull(provider.resolve(Uri.parse("file://" + dir + "/ok.txt")));
        try {
            provider.openFile(Uri.parse(base + "r0000000000000041/ok.txt"), "w");
            fail("writable share");
        } catch (SecurityException expected) {
            assertArrayEquals(utf8("ok"), Files.readAllBytes(new File(dir, "ok.txt").toPath()));
        }
        try (ParcelFileDescriptor fd = provider.openFile(Uri.parse(base + "r0000000000000041/ok.txt"), "r")) {
            assertEquals(2, fd.getStatSize());
        }
        try {
            provider.insert(Uri.parse(base + "r0000000000000041/new.txt"), new ContentValues());
            fail("insert");
        } catch (UnsupportedOperationException expected) { }
        try {
            provider.delete(Uri.parse(base + "r0000000000000041/ok.txt"), null, null);
            fail("delete");
        } catch (UnsupportedOperationException expected) { }
        assertTrue(new File(dir, "ok.txt").exists());
    }

    // ---- gallery import ----------------------------------------------

    @Test public void pickSingleImage() throws Exception {
        byte[] photo = jpeg(50_000);
        bridge.requestPhotoPick(ticket(1), 0, 0x51, MediaExportBridge.FILTER_IMAGES, 1);
        ShadowActivity.IntentForResult r = started();
        assertEquals(MediaExportBridge.CODE_PICK, r.requestCode);
        assertEquals(MediaStore.ACTION_PICK_IMAGES, r.intent.getAction());
        assertEquals("image/*", r.intent.getType());
        assertFalse(r.intent.hasExtra(MediaStore.EXTRA_PICK_IMAGES_MAX));
        bridge.onActivityResult(r.requestCode, Activity.RESULT_OK, new Intent().setData(gallery("1", photo, "image/jpeg")));
        assertEquals(Arrays.asList("1:pick=0"), tickets.finished);
        assertArrayEquals(new int[]{MediaExportBridge.JPEG}, tickets.formats);
        assertArrayEquals(new String[]{"Selection-1.jpg"}, tickets.leaves);
        assertArrayEquals(new int[]{photo.length}, tickets.sizes);
        File inbox = new File(store.root, "0/tmp/Inbox/photos-0000000000000051");
        assertArrayEquals(photo, Files.readAllBytes(new File(inbox, "Selection-1.jpg").toPath()));
        assertFalse(new File(activity.getCacheDir(), "pick/r0000000000000051").exists()); // spools removed
    }

    @Test public void pickSeveralMixedItemsInOrder() throws Exception {
        bridge.requestPhotoPick(ticket(1), 1, 0x52, MediaExportBridge.FILTER_BOTH, 3);
        ShadowActivity.IntentForResult r = started();
        assertNull(r.intent.getType());
        assertEquals(3, r.intent.getIntExtra(MediaStore.EXTRA_PICK_IMAGES_MAX, 0));
        Uri a = gallery("a", png(300), "image/png"), b = gallery("b", mp4(4000), "video/mp4"),
                c = gallery("c", jpeg(10), "image/jpeg");
        ClipData clip = ClipData.newRawUri("", a);
        clip.addItem(new ClipData.Item(b));
        clip.addItem(new ClipData.Item(c));
        Intent data = new Intent();
        data.setClipData(clip);
        bridge.onActivityResult(r.requestCode, Activity.RESULT_OK, data);
        assertEquals(Arrays.asList("1:pick=0"), tickets.finished);
        assertArrayEquals(new int[]{MediaExportBridge.PNG, MediaExportBridge.MP4, MediaExportBridge.JPEG}, tickets.formats);
        assertArrayEquals(new String[]{"Selection-1.png", "Selection-2.mp4", "Selection-3.jpg"}, tickets.leaves);
        assertEquals(Arrays.asList("Selection-1.png:2:300", "Selection-2.mp4:3:4000", "Selection-3.jpg:1:10"), store.staged);
    }

    @Test public void pickCancelTooManyAndWrongKind() throws Exception {
        bridge.requestPhotoPick(ticket(1), 0, 0x53, MediaExportBridge.FILTER_VIDEOS, 2);
        ShadowActivity.IntentForResult r = started();
        assertEquals("video/*", r.intent.getType());
        bridge.onActivityResult(r.requestCode, Activity.RESULT_CANCELED, null);
        assertEquals("1:pick=1", tickets.finished.get(0));

        bridge.requestPhotoPick(ticket(2), 0, 0x54, MediaExportBridge.FILTER_BOTH, 2);
        r = started();
        ClipData clip = ClipData.newRawUri("", gallery("x", jpeg(9), "image/jpeg"));
        clip.addItem(new ClipData.Item(gallery("y", jpeg(9), "image/jpeg")));
        clip.addItem(new ClipData.Item(gallery("z", jpeg(9), "image/jpeg")));
        Intent data = new Intent();
        data.setClipData(clip);
        bridge.onActivityResult(r.requestCode, Activity.RESULT_OK, data);
        assertEquals("2:pick=4", tickets.finished.get(1));

        bridge.requestPhotoPick(ticket(3), 0, 0x55, MediaExportBridge.FILTER_VIDEOS, 1);
        r = started();
        bridge.onActivityResult(r.requestCode, Activity.RESULT_OK, new Intent().setData(gallery("w", jpeg(9), "image/jpeg")));
        assertEquals("3:pick=4", tickets.finished.get(2));

        bridge.requestPhotoPick(ticket(4), 0, 0x56, MediaExportBridge.FILTER_BOTH, 1);
        r = started();
        byte[] mov = mp4(100);
        System.arraycopy(utf8("qt  "), 0, mov, 8, 4); // QuickTime, not MP4
        bridge.onActivityResult(r.requestCode, Activity.RESULT_OK, new Intent().setData(gallery("m", mov, "video/quicktime")));
        assertEquals("4:pick=4", tickets.finished.get(3));

        bridge.requestPhotoPick(ticket(5), 0, 0x57, MediaExportBridge.FILTER_BOTH, 1);
        r = started();
        bridge.onActivityResult(r.requestCode, Activity.RESULT_OK, new Intent().setData(Uri.parse("file:///sdcard/a.jpg")));
        assertEquals("5:pick=4", tickets.finished.get(4));
        assertTrue(store.staged.isEmpty());
    }

    @Test public void pickOverSixtyFourMebibytesIsRejected() throws Exception {
        bridge.requestPhotoPick(ticket(1), 0, 0x58, MediaExportBridge.FILTER_BOTH, 2);
        ShadowActivity.IntentForResult r = started();
        Uri a = gallery("small", jpeg(1024), "image/jpeg");
        Uri huge = Uri.parse("content://test.gallery/media/huge");
        File sparse = new File(tmp, "gallery-huge");
        try (RandomAccessFile f = new RandomAccessFile(sparse, "rw")) {
            f.setLength(DocumentTransfer.PHOTO_LIMIT); // 1 KiB + 64 MiB in total
            f.write(jpeg(16));
        }
        Gallery.files.put(huge.toString(), sparse);
        ClipData clip = ClipData.newRawUri("", a);
        clip.addItem(new ClipData.Item(huge));
        Intent data = new Intent();
        data.setClipData(clip);
        bridge.onActivityResult(r.requestCode, Activity.RESULT_OK, data);
        assertEquals(Arrays.asList("1:pick=4"), tickets.finished);
        assertEquals("The selection exceeds the 64 MiB limit.", ShadowToast.getTextOfLatestToast());
        assertTrue(store.staged.isEmpty());
        assertFalse(new File(activity.getCacheDir(), "pick/r0000000000000058").exists());
    }

    @Test public void pickRevokedAccessIsDenied() throws Exception {
        bridge.requestPhotoPick(ticket(1), 0, 0x59, MediaExportBridge.FILTER_IMAGES, 1);
        ShadowActivity.IntentForResult r = started();
        Uri a = gallery("revoked", jpeg(64), "image/jpeg");
        Gallery.denied.add(a.toString());
        bridge.onActivityResult(r.requestCode, Activity.RESULT_OK, new Intent().setData(a));
        assertEquals(Arrays.asList("1:pick=2"), tickets.finished);
    }

    @Test public void pickGuestGoneBeforeStagingPublishesNothing() throws Exception {
        bridge.requestPhotoPick(ticket(1), 0, 0x5a, MediaExportBridge.FILTER_IMAGES, 1);
        ShadowActivity.IntentForResult r = started();
        tickets.live.clear(); // presenter session reset while Android UI was up
        bridge.onActivityResult(r.requestCode, Activity.RESULT_OK, new Intent().setData(gallery("g", jpeg(64), "image/jpeg")));
        assertEquals(Arrays.asList("1:pick=3:stale"), tickets.finished);
        assertFalse(bridge.busy());
        assertFalse(new File(store.root, "0/tmp/Inbox/photos-000000000000005a").exists());
        assertFalse(new File(activity.getCacheDir(), "pick/r000000000000005a").exists());
    }

    // ---- save to gallery ---------------------------------------------

    private ContentValues onlyRow() {
        assertEquals(1, Media.rows.size());
        return Media.rows.values().iterator().next();
    }

    @Test public void saveInlineJpegPublishesAfterWriting() throws Exception {
        byte[] photo = jpeg(2000);
        bridge.requestMediaSave(ticket(1), 1, 0x61, MediaExportBridge.JPEG, utf8("Image.jpg"), photo.length, photo);
        assertEquals(Arrays.asList("1:save=0"), tickets.finished);
        assertEquals(Arrays.asList("insert images pending=1", "update pending=0"), Media.log);
        ContentValues row = onlyRow();
        assertEquals("image/jpeg", row.getAsString(MediaStore.MediaColumns.MIME_TYPE));
        assertEquals("Pictures/ioswine/", row.getAsString(MediaStore.MediaColumns.RELATIVE_PATH));
        assertEquals(0, (int) row.getAsInteger(MediaStore.MediaColumns.IS_PENDING));
        assertTrue(row.getAsString(MediaStore.MediaColumns.DISPLAY_NAME).matches("ioswine-\\d{8}-\\d{6}-0061\\.jpg"));
        assertArrayEquals(photo, Files.readAllBytes(Media.data.values().iterator().next().toPath()));
        assertEquals("Saved to Pictures/ioswine/", ShadowToast.getTextOfLatestToast());
    }

    @Test public void saveStagedPngAndMp4() throws Exception {
        byte[] image = png(100_000);
        stage(0, "ioswine-media", "photos-0000000000000062", "Image.png", image);
        bridge.requestMediaSave(ticket(1), 0, 0x62, MediaExportBridge.PNG, utf8("Image.png"), image.length, null);
        assertEquals("1:save=0", tickets.finished.get(0));
        assertEquals("image/png", onlyRow().getAsString(MediaStore.MediaColumns.MIME_TYPE));
        assertArrayEquals(image, Files.readAllBytes(Media.data.values().iterator().next().toPath()));

        Media.rows.clear();
        Media.log.clear();
        byte[] video = mp4(300_000);
        stage(2, "ioswine-media", "photos-0000000000000063", "Video.mp4", video);
        bridge.requestMediaSave(ticket(2), 2, 0x63, MediaExportBridge.MP4, utf8("Video.mp4"), video.length, null);
        assertEquals("2:save=0", tickets.finished.get(1));
        assertEquals(Arrays.asList("insert video pending=1", "update pending=0"), Media.log);
        ContentValues row = onlyRow();
        assertEquals("video/mp4", row.getAsString(MediaStore.MediaColumns.MIME_TYPE));
        assertEquals("Movies/ioswine/", row.getAsString(MediaStore.MediaColumns.RELATIVE_PATH));
    }

    @Test public void saveFailuresRollBackThePendingRow() throws Exception {
        // Denied insert: nothing created.
        Media.denyInsert = true;
        bridge.requestMediaSave(ticket(1), 0, 0x64, MediaExportBridge.JPEG, utf8("Image.jpg"), 4, jpeg(4));
        assertEquals("1:save=2", tickets.finished.get(0));
        assertTrue(Media.rows.isEmpty());
        Media.denyInsert = false;
        // No collection.
        Media.nullInsert = true;
        bridge.requestMediaSave(ticket(2), 0, 0x65, MediaExportBridge.JPEG, utf8("Image.jpg"), 4, jpeg(4));
        assertEquals("2:save=3", tickets.finished.get(1));
        Media.nullInsert = false;
        // Staged file missing: IO, pending row deleted.
        bridge.requestMediaSave(ticket(3), 0, 0x66, MediaExportBridge.PNG, utf8("Image.png"), 100, null);
        assertEquals("3:save=5", tickets.finished.get(2));
        assertTrue(Media.rows.isEmpty());
        assertTrue(Media.log.get(Media.log.size() - 1).startsWith("delete "));
        // Publish refused: IO, deleted.
        Media.refusePublish = true;
        bridge.requestMediaSave(ticket(4), 0, 0x67, MediaExportBridge.JPEG, utf8("Image.jpg"), 4, jpeg(4));
        assertEquals("4:save=5", tickets.finished.get(3));
        assertTrue(Media.rows.isEmpty());
        Media.refusePublish = false;
        // Guest gone between write and publish: never published.
        byte[] image = png(64);
        stage(0, "ioswine-media", "photos-0000000000000068", "Image.png", image);
        store.duringRead = () -> tickets.live.clear();
        bridge.requestMediaSave(ticket(5), 0, 0x68, MediaExportBridge.PNG, utf8("Image.png"), image.length, null);
        assertEquals("5:save=1:stale", tickets.finished.get(4));
        assertTrue(Media.rows.isEmpty());
        assertFalse(Media.log.contains("update pending=0"));
        store.duringRead = null;
        // Invalid requests never insert.
        Media.log.clear();
        bridge.requestMediaSave(ticket(6), 0, 0x69, MediaExportBridge.JPEG, utf8("Image.jpg"), 16, png(16));
        bridge.requestMediaSave(ticket(7), 0, 0x6a, 9, utf8("Image.jpg"), 4, jpeg(4));
        bridge.requestMediaSave(ticket(8), 0, 0x6b, MediaExportBridge.JPEG, utf8("a/b.jpg"), 4, jpeg(4));
        bridge.requestMediaSave(ticket(9), 0, 0x6c, MediaExportBridge.JPEG, utf8("Image.jpg"), 5, jpeg(4));
        assertEquals(Arrays.asList("6:save=4", "7:save=4", "8:save=4", "9:save=4"), tickets.finished.subList(5, 9));
        assertTrue(Media.log.isEmpty());
    }

    // ---- admission, single slot and recreation ---------------------------

    @Test public void oneRequestAtATimeAndOtherFlowsExclude() throws Exception {
        bridge.requestPhotoPick(ticket(1), 0, 0x71, MediaExportBridge.FILTER_IMAGES, 1);
        assertTrue(bridge.busy());
        bridge.requestShare(ticket(2), 0, 0x72, new int[]{MediaExportBridge.SHARE_TEXT}, new byte[][]{utf8("x")},
                new String[]{null}, new long[]{0});
        assertEquals(Arrays.asList("2:share=3"), tickets.finished);
        assertEquals(MediaExportBridge.KIND_PHOTO_PICK, bridge.pending().kind);
        bridge.onActivityResult(started().requestCode, Activity.RESULT_CANCELED, null);
        // Document picker or Custom Tab open: unavailable.
        otherBusy = true;
        bridge.requestMediaSave(ticket(3), 0, 0x73, MediaExportBridge.JPEG, utf8("Image.jpg"), 4, jpeg(4));
        assertEquals("3:save=3", tickets.finished.get(2));
        otherBusy = false;
        // A ticket the native side no longer knows, or an unknown app, never opens UI.
        bridge.requestExport(77, 0, 0x74, 0, new byte[][]{utf8("a")}, new String[]{"text/plain"}, new long[]{1});
        bridge.requestExport(ticket(4), 3, 0x75, 0, new byte[][]{utf8("a")}, new String[]{"text/plain"}, new long[]{1});
        assertEquals(Arrays.asList("77:export=3/0:stale", "4:export=3/0"), tickets.finished.subList(3, 5));
        assertNull(shadowOf(activity).getNextStartedActivityForResult());
        // Request codes stay clear of the document picker's 1..65534 range.
        assertTrue(MediaExportBridge.CODE_EXPORT > 0xffff && MediaExportBridge.CODE_SHARE > 0xffff &&
                MediaExportBridge.CODE_PICK > 0xffff);
        assertFalse(bridge.onActivityResult(17, Activity.RESULT_OK, null));
    }

    @Test public void ticketGuardAcrossActivityRecreation() throws Exception {
        stage(0, "Outbox", "r0000000000000081", "a.json", utf8("{}"));
        bridge.requestExport(ticket(1), 0, 0x81, 0, new byte[][]{utf8("a.json")}, new String[]{"application/json"},
                new long[]{2});
        ShadowActivity.IntentForResult r = started();
        // The Activity is destroyed while DocumentsUI is up: the guest hears CANCELLED once.
        bridge.onDestroy();
        controller.pause().stop().destroy();
        assertEquals(Arrays.asList("1:export=1/0"), tickets.finished);
        assertFalse(bridge.busy());

        // The recreated Activity gets a fresh bridge; the old picker's result reaches it.
        Activity fresh = Robolectric.buildActivity(Activity.class).setup().get();
        MediaExportBridge next = new MediaExportBridge(fresh, tickets, store, Runnable::run, () -> false);
        Uri target = doc("late.json");
        assertTrue(next.onActivityResult(r.requestCode, Activity.RESULT_OK, new Intent().setData(target)));
        assertTrue(bridge.onActivityResult(r.requestCode, Activity.RESULT_OK, new Intent().setData(target)));
        assertFalse(new File(Docs.dir, "late.json").exists());
        assertEquals(1, tickets.finished.size());
        // The old ticket can never answer again; the new Activity serves a new one.
        assertFalse(tickets.finishExport(1, MediaExportBridge.ESB_OK, 1));
        next.requestExport(ticket(2), 0, 0x81, 0, new byte[][]{utf8("a.json")}, new String[]{"application/json"},
                new long[]{2});
        ShadowActivity.IntentForResult again = shadowOf(fresh).getNextStartedActivityForResult();
        next.onActivityResult(again.requestCode, Activity.RESULT_OK, new Intent().setData(target));
        assertEquals("2:export=0/1", tickets.finished.get(2));
        assertArrayEquals(utf8("{}"), Files.readAllBytes(new File(Docs.dir, "late.json").toPath()));
        // A destroyed bridge refuses new work.
        bridge.requestPhotoPick(ticket(3), 0, 0x82, MediaExportBridge.FILTER_IMAGES, 1);
        assertEquals("3:pick=3", tickets.finished.get(3));
    }

    @Test public void destroyDuringShareUnregistersTheChooserCallback() throws Exception {
        bridge.requestShare(ticket(1), 0, 0x91, new int[]{MediaExportBridge.SHARE_TEXT}, new byte[][]{utf8("hi")},
                new String[]{null}, new long[]{0});
        MediaExportBridge.Request req = bridge.pending();
        started();
        bridge.onDestroy();
        assertEquals(Arrays.asList("1:share=1"), tickets.finished);
        assertNull(req.receiver);
        activity.sendBroadcast(new Intent(req.shareAction).setPackage(activity.getPackageName())
                .putExtra(Intent.EXTRA_CHOSEN_COMPONENT, new ComponentName("a", "b")));
        idle();
        assertEquals(1, tickets.finished.size());
    }

    @Test public void presenterRoutesResultsAndExcludesItsOwnFlows() throws Exception {
        PresenterActivity presenter = Robolectric.buildActivity(PresenterActivity.class).get();
        MediaExportBridge owned = new MediaExportBridge(presenter, tickets, store, Runnable::run, () -> false);
        Field media = PresenterActivity.class.getDeclaredField("media");
        media.setAccessible(true);
        media.set(presenter, owned);
        java.lang.reflect.Method getter = PresenterActivity.class.getDeclaredMethod("mediaBridge");
        getter.setAccessible(true);
        assertSame(owned, getter.invoke(presenter));
        owned.requestPhotoPick(ticket(1), 0, 0xa1, MediaExportBridge.FILTER_IMAGES, 1);
        assertTrue(owned.busy());
        // A guest document picker request is refused while the gallery is open.
        PresenterPickerTest.Tickets.guestFinished.clear();
        java.lang.reflect.Method guest = PresenterActivity.class.getDeclaredMethod("requestGuestDocument",
                long.class, int.class, long.class, String.class);
        guest.setAccessible(true);
        guest.invoke(presenter, 5L, 0, 9L, "*/*");
        assertEquals(Arrays.asList(2), PresenterPickerTest.Tickets.guestFinished);
        // The Activity hands the picker result to the bridge.
        presenter.onActivityResult(MediaExportBridge.CODE_PICK, Activity.RESULT_CANCELED, null);
        assertEquals(Arrays.asList("1:pick=1"), tickets.finished);
    }

    // ---- G3 / G6 / G7 upgrades ----------------------------------------

    @Test public void exportAndShareAllowOverSixtyFourMebibytesAndRejectOverflow() throws Exception {
        // 65 MiB Aidoku CBZ export succeeds via streaming without RAM buffering (under -Xmx384m).
        long size65 = 65L * 1024 * 1024;
        File staged = store.file(0, "Outbox", "r00000000000000b1", "Volume 1.cbz");
        staged.getParentFile().mkdirs();
        try (RandomAccessFile raf = new RandomAccessFile(staged, "rw")) {
            raf.setLength(size65);
        }
        bridge.requestExport(ticket(1), 0, 0xb1, 0, new byte[][]{utf8("Volume 1.cbz")},
                new String[]{"application/vnd.comicbook+zip"}, new long[]{size65});
        ShadowActivity.IntentForResult r = started();
        Uri target = doc("Volume 1.cbz");
        assertTrue(bridge.onActivityResult(r.requestCode, Activity.RESULT_OK, new Intent().setData(target)));
        assertEquals("1:export=0/1", tickets.finished.get(0));
        File exported = new File(Docs.dir, "Volume 1.cbz");
        assertEquals(size65, exported.length());
        assertTrue(exported.delete());
        assertTrue(staged.delete());

        // 65 MiB share succeeds via streaming and cleans up on cancel.
        File shareSrc = store.file(0, "Outbox", "r00000000000000b2", "Volume 2.cbz");
        shareSrc.getParentFile().mkdirs();
        try (RandomAccessFile raf = new RandomAccessFile(shareSrc, "rw")) {
            raf.setLength(size65);
        }
        bridge.requestShare(ticket(2), 0, 0xb2, new int[]{MediaExportBridge.SHARE_FILE},
                new byte[][]{utf8("Volume 2.cbz")}, new String[]{"application/vnd.comicbook+zip"}, new long[]{size65});
        Intent send = chooserTarget(started());
        Uri sharedUri = send.getParcelableExtra(Intent.EXTRA_STREAM);
        assertNotNull(sharedUri);
        File shareDir = bridge.pending().shareDir;
        assertNotNull(shareDir);
        assertEquals(size65, new File(shareDir, "Volume 2.cbz").length());
        bridge.onActivityResult(MediaExportBridge.CODE_SHARE, Activity.RESULT_CANCELED, null);
        shadowOf(Looper.getMainLooper()).idleFor(MediaExportBridge.CHOOSER_SETTLE_MS, TimeUnit.MILLISECONDS);
        assertEquals("2:share=1", tickets.finished.get(1));
        assertFalse("cancelled share copy must be deleted immediately", shareDir.exists());
        assertTrue(shareSrc.delete());

        // Overflow attacks and >1 GiB aggregate totals are rejected before any Intent.
        bridge.requestExport(ticket(3), 0, 0xb3, 0, new byte[][]{utf8("a.cbz"), utf8("b.cbz")},
                new String[]{"application/zip", "application/zip"}, new long[]{Long.MAX_VALUE, Long.MAX_VALUE});
        bridge.requestExport(ticket(4), 0, 0xb4, 0, new byte[][]{utf8("a.cbz"), utf8("b.cbz")},
                new String[]{"application/zip", "application/zip"},
                new long[]{700L * 1024 * 1024, 400L * 1024 * 1024});
        bridge.requestShare(ticket(5), 0, 0xb5,
                new int[]{MediaExportBridge.SHARE_FILE, MediaExportBridge.SHARE_FILE},
                new byte[][]{utf8("a.cbz"), utf8("b.cbz")},
                new String[]{"application/zip", "application/zip"}, new long[]{Long.MAX_VALUE, 10L});
        bridge.requestShare(ticket(6), 0, 0xb6, new int[]{MediaExportBridge.SHARE_FILE},
                new byte[][]{utf8("huge.cbz")}, new String[]{"application/zip"},
                new long[]{DocumentTransfer.LIMIT + 1});
        assertEquals(Arrays.asList("3:export=2/0", "4:export=2/0", "5:share=2", "6:share=2"),
                tickets.finished.subList(2, 6));
        assertNull(shadowOf(activity).getNextStartedActivityForResult());

        // Free-space preflight rejects staging when usable space < 2x file size.
        byte[] sample = utf8("space-check");
        stage(0, "Outbox", "r00000000000000b7", "tiny.cbz", sample);
        bridge.freeSpace = () -> sample.length; // less than 2 * sample.length
        bridge.requestShare(ticket(7), 0, 0xb7, new int[]{MediaExportBridge.SHARE_FILE},
                new byte[][]{utf8("tiny.cbz")}, new String[]{"application/zip"}, new long[]{sample.length});
        assertEquals("7:share=2", tickets.finished.get(6));
        assertTrue(ShadowToast.getTextOfLatestToast().contains("free storage space"));
        assertNull(shadowOf(activity).getNextStartedActivityForResult());
    }

    @Test public void tempCleanupOnStartupFailureHandoffAndDestroy() throws Exception {
        // Startup constructor cleans stale share copies, stray export spools, and pick spools.
        File staleShare = new File(ShareFileProvider.root(activity), "r00000000000000cc");
        assertTrue(staleShare.mkdirs());
        Files.write(new File(staleShare, "old.cbz").toPath(), utf8("old"));
        staleShare.setLastModified(System.currentTimeMillis() - 2 * 60 * 60 * 1000L);
        File strayExport = new File(activity.getCacheDir(), "export-stale123.tmp");
        Files.write(strayExport.toPath(), utf8("leftover"));
        File strayPick = new File(activity.getCacheDir(), "pick/r00000000000000dd");
        assertTrue(strayPick.mkdirs());
        Files.write(new File(strayPick, "item0").toPath(), utf8("pick"));

        MediaExportBridge fresh = new MediaExportBridge(activity, tickets, store, Runnable::run, () -> false);
        assertFalse(staleShare.exists());
        assertFalse(strayExport.exists());
        assertFalse(strayPick.exists());

        // Partial share failure (item 2 missing after item 1 copied) removes item 1's share dir.
        stage(0, "Outbox", "r00000000000000c1", "first.txt", utf8("first"));
        fresh.requestShare(ticket(1), 0, 0xc1,
                new int[]{MediaExportBridge.SHARE_FILE, MediaExportBridge.SHARE_FILE},
                new byte[][]{utf8("first.txt"), utf8("missing.txt")},
                new String[]{"text/plain", "text/plain"}, new long[]{5, 5});
        assertEquals(Arrays.asList("1:share=2"), tickets.finished);
        File[] remaining = ShareFileProvider.root(activity).listFiles();
        assertTrue(remaining == null || remaining.length == 0);

        // Successful share handoff keeps copy briefly for target app, then cleans up after grace window.
        stage(0, "Outbox", "r00000000000000c2", "handoff.txt", utf8("handoff"));
        fresh.requestShare(ticket(2), 0, 0xc2, new int[]{MediaExportBridge.SHARE_FILE},
                new byte[][]{utf8("handoff.txt")}, new String[]{"text/plain"}, new long[]{7});
        MediaExportBridge.Request req = fresh.pending();
        File handedDir = req.shareDir;
        assertNotNull(handedDir);
        assertTrue(new File(handedDir, "handoff.txt").isFile());
        started();
        choose(req);
        assertEquals("2:share=0", tickets.finished.get(1));
        assertTrue("receiver grace window keeps copy briefly", handedDir.exists());
        shadowOf(Looper.getMainLooper()).idleFor(MediaExportBridge.SHARE_HANDOFF_CLEANUP_MS, TimeUnit.MILLISECONDS);
        assertFalse("post-handoff cleanup reclaims share dir", handedDir.exists());

        // onDestroy removes an active unhanded-off share dir and stale cache entries.
        stage(0, "Outbox", "r00000000000000c3", "active.txt", utf8("active"));
        fresh.requestShare(ticket(3), 0, 0xc3, new int[]{MediaExportBridge.SHARE_FILE},
                new byte[][]{utf8("active.txt")}, new String[]{"text/plain"}, new long[]{6});
        File activeDir = fresh.pending().shareDir;
        assertNotNull(activeDir);
        assertTrue(activeDir.exists());
        started();
        fresh.onDestroy();
        assertFalse("onDestroy cleans unhanded-off share copy", activeDir.exists());
    }

    @Test public void disconnectFailsFastAndRecoversBridgeSlot() throws Exception {
        // 1. Socket disconnect while share chooser is open -> watchdog clears slot within DISCONNECT_POLL_MS.
        stage(0, "Outbox", "r00000000000000d1", "doc.txt", utf8("doc"));
        bridge.requestShare(ticket(1), 0, 0xd1, new int[]{MediaExportBridge.SHARE_FILE},
                new byte[][]{utf8("doc.txt")}, new String[]{"text/plain"}, new long[]{3});
        File shareDir = bridge.pending().shareDir;
        assertNotNull(shareDir);
        assertTrue(bridge.busy());
        started();

        tickets.live.clear(); // presenter socket disconnected
        shadowOf(Looper.getMainLooper()).idleFor(MediaExportBridge.DISCONNECT_POLL_MS, TimeUnit.MILLISECONDS);
        assertFalse("bridge must clear pending on disconnect", bridge.busy());
        assertFalse("disconnected share copy cleaned immediately", shareDir.exists());
        assertEquals(Arrays.asList("1:share=3:stale"), tickets.finished);

        // 2. Socket disconnect while picker is open + immediate new guest request:
        //    admit() reconciles the dead ticket immediately without stalling or rejecting.
        bridge.requestPhotoPick(ticket(2), 0, 0xd2, MediaExportBridge.FILTER_IMAGES, 1);
        started();
        tickets.live.clear();
        bridge.requestExport(ticket(3), 0, 0xd3, 0, new byte[][]{utf8("ok.txt")},
                new String[]{"text/plain"}, new long[]{2});
        assertTrue(bridge.busy());
        assertEquals(3L, bridge.pending().ticket);
        assertEquals(MediaExportBridge.KIND_EXPORT, bridge.pending().kind);
        assertEquals(MediaExportBridge.CODE_EXPORT, started().requestCode);
        bridge.onActivityResult(MediaExportBridge.CODE_EXPORT, Activity.RESULT_CANCELED, null);
        assertFalse(bridge.busy());

        // 3. Socket disconnect mid-stream during share staging aborts without launching chooser or leaking files.
        stage(0, "Outbox", "r00000000000000d4", "mid.txt", utf8("midstream"));
        store.duringRead = () -> tickets.live.clear();
        bridge.requestShare(ticket(4), 0, 0xd4, new int[]{MediaExportBridge.SHARE_FILE},
                new byte[][]{utf8("mid.txt")}, new String[]{"text/plain"}, new long[]{9});
        store.duringRead = null;
        assertFalse(bridge.busy());
        assertNull("chooser must not open for a disconnected guest", shadowOf(activity).getNextStartedActivityForResult());
        File[] leftovers = ShareFileProvider.root(activity).listFiles();
        assertTrue(leftovers == null || leftovers.length == 0);
    }

    private static byte[] readAll(InputStream in) throws IOException {
        ByteArrayOutputStream out = new ByteArrayOutputStream();
        byte[] buf = new byte[8192];
        int n;
        while ((n = in.read(buf)) != -1) out.write(buf, 0, n);
        return out.toByteArray();
    }
}
