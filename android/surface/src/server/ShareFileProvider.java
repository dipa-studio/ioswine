package org.ioswine.surface;

import android.content.ContentProvider;
import android.content.ContentValues;
import android.content.Context;
import android.database.Cursor;
import android.database.MatrixCursor;
import android.net.Uri;
import android.os.ParcelFileDescriptor;
import android.provider.OpenableColumns;

import java.io.File;
import java.io.FileNotFoundException;
import java.io.IOException;
import java.net.URLConnection;
import java.nio.file.Files;
import java.nio.file.InvalidPathException;
import java.nio.file.LinkOption;
import java.nio.file.Path;
import java.util.List;
import java.util.Map;
import java.util.concurrent.ConcurrentHashMap;
import java.util.regex.Pattern;

/**
 * Read-only provider for share-sheet copies in cacheDir/share/r&lt;16 hex&gt;/&lt;leaf&gt;.
 * Not exported: a receiver reads only through the per-Intent URI grant. It
 * never serves the guest container, another cache directory, a link or a
 * path that leaves the share root.
 */
public final class ShareFileProvider extends ContentProvider {
    static final String AUTHORITY = "org.ioswine.surface.share";
    static final String DIR = "share";
    private static final Pattern TICKET = Pattern.compile("r[0-9a-f]{16}");
    private static final String[] COLUMNS = {OpenableColumns.DISPLAY_NAME, OpenableColumns.SIZE};
    private static final Map<String, String> TYPES = new ConcurrentHashMap<>();

    static File root(Context context) {
        return new File(context.getCacheDir(), DIR);
    }

    static Uri uriFor(String ticket, String leaf) {
        return new Uri.Builder().scheme("content").authority(AUTHORITY).appendPath(ticket).appendPath(leaf).build();
    }

    /** The MIME type the guest declared for a staged share item. */
    static void setType(Uri uri, String mime) {
        if (TYPES.size() > 256) TYPES.clear();
        TYPES.put(uri.toString(), mime);
    }

    @Override public boolean onCreate() { return true; }

    /** The file behind uri, or null unless it is exactly r&lt;hex&gt;/&lt;leaf&gt; and a regular file. */
    File resolve(Uri uri) {
        Context context = getContext();
        if (context == null || uri == null || !"content".equals(uri.getScheme()) ||
                !AUTHORITY.equals(uri.getAuthority())) return null;
        List<String> segments = uri.getPathSegments();
        if (segments.size() != 2 || !TICKET.matcher(segments.get(0)).matches()) return null;
        String leaf = segments.get(1);
        try {
            DocumentTransfer.leaf(leaf);
        } catch (DocumentTransfer.Failure e) {
            return null;
        }
        File root = root(context);
        File dir = new File(root, segments.get(0));
        File file = new File(dir, leaf);
        try {
            Path path = file.toPath();
            if (Files.isSymbolicLink(dir.toPath()) || !Files.isRegularFile(path, LinkOption.NOFOLLOW_LINKS)) return null;
            if (!file.getCanonicalPath().equals(new File(new File(root.getCanonicalPath(), segments.get(0)), leaf).getPath())) {
                return null;
            }
        } catch (IOException | InvalidPathException | SecurityException e) {
            return null;
        }
        return file;
    }

    @Override public ParcelFileDescriptor openFile(Uri uri, String mode) throws FileNotFoundException {
        if (!"r".equals(mode)) throw new SecurityException("Shared files are read-only.");
        File file = resolve(uri);
        if (file == null) throw new FileNotFoundException("Not a shared file.");
        return ParcelFileDescriptor.open(file, ParcelFileDescriptor.MODE_READ_ONLY);
    }

    @Override public Cursor query(Uri uri, String[] projection, String selection, String[] args, String order) {
        File file = resolve(uri);
        if (file == null) return null;
        String[] columns = projection == null ? COLUMNS : projection;
        MatrixCursor cursor = new MatrixCursor(columns, 1);
        Object[] row = new Object[columns.length];
        for (int i = 0; i < columns.length; i++) {
            if (OpenableColumns.DISPLAY_NAME.equals(columns[i])) row[i] = file.getName();
            else if (OpenableColumns.SIZE.equals(columns[i])) row[i] = file.length();
        }
        cursor.addRow(row);
        return cursor;
    }

    @Override public String getType(Uri uri) {
        File file = resolve(uri);
        if (file == null) return null;
        String type = TYPES.get(uri.toString());
        if (type == null) type = URLConnection.guessContentTypeFromName(file.getName());
        return type == null ? "application/octet-stream" : type;
    }

    @Override public Uri insert(Uri uri, ContentValues values) {
        throw new UnsupportedOperationException("Shared files are read-only.");
    }

    @Override public int update(Uri uri, ContentValues values, String selection, String[] args) {
        throw new UnsupportedOperationException("Shared files are read-only.");
    }

    @Override public int delete(Uri uri, String selection, String[] args) {
        throw new UnsupportedOperationException("Shared files are read-only.");
    }
}
