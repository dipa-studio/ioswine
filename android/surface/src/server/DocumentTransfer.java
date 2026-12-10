package org.ioswine.surface;

import java.io.DataInputStream;
import java.io.DataOutputStream;
import java.io.File;
import java.io.FileInputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.io.RandomAccessFile;
import java.nio.charset.StandardCharsets;
import java.text.Normalizer;
import java.util.Locale;
import java.util.zip.ZipEntry;
import java.util.zip.ZipError;
import java.util.zip.ZipFile;
import java.util.zip.ZipException;

/** Binary protocol shared with document_copy.c. A name is data, never argv. */
final class DocumentTransfer {
    static final long LIMIT = 1024L * 1024 * 1024;
    static final long PHOTO_LIMIT = 64L * 1024 * 1024;

    interface Commit { boolean allowed() throws IOException; }

    static final class Failure extends IOException {
        Failure(String message) { super(message); }
    }

    static void checkSize(long size) throws Failure {
        if (size > LIMIT) throw new Failure("File exceeds the 1 GiB import limit.");
    }

    static long addSize(long total, long size, long limit, String message) throws Failure {
        if (size < 0 || total < 0 || size > limit - total) throw new Failure(message);
        return total + size;
    }

    static byte[] leaf(String name) throws Failure {
        if (name == null || name.isEmpty() || name.equals(".") || name.equals("..") ||
                name.length() > 255 || name.indexOf('/') >= 0 || name.indexOf('\\') >= 0 ||
                name.codePoints().anyMatch(Character::isISOControl)) {
            throw new Failure("Choose a file with a valid name.");
        }
        byte[] bytes = name.getBytes(StandardCharsets.UTF_8);
        if (bytes.length > 255 || !new String(bytes, StandardCharsets.UTF_8).equals(name)) {
            throw new Failure("File name cannot be used in Documents.");
        }
        return bytes;
    }

    static boolean isLocalBook(int app, String name) {
        String lower = name.toLowerCase(Locale.ROOT);
        return app == 0 && (lower.endsWith(".cbz") || lower.endsWith(".zip"));
    }

    static String seriesLeaf(String input) throws Failure {
        String series = Normalizer.normalize(input, Normalizer.Form.NFC);
        if (series.startsWith(".") || series.trim().isEmpty()) throw new Failure("Enter a visible series name.");
        leaf(series);
        return series;
    }

    static String destination(String name, String series) {
        return series == null ? "Documents/" + name : "Documents/Local/" + series + "/" + name;
    }

    static String inboxSubdir(long requestId) throws Failure {
        if (requestId == 0) throw new Failure("Invalid picker request.");
        return String.format(Locale.ROOT, "r%016x", requestId);
    }

    static String sanitizeMime(String mime) {
        if (mime == null || mime.isEmpty() || mime.length() > 128) return "*/*";
        int slashes = 0;
        int slashPos = -1;
        for (int i = 0; i < mime.length(); i++) {
            char c = mime.charAt(i);
            if (c < 0x21 || c > 0x7e || c == '\\' || c == '"' || c == '\'' || c == ';') return "*/*";
            if (c == '/') { slashes++; slashPos = i; }
        }
        return (slashes == 1 && slashPos > 0 && slashPos + 1 < mime.length()) ? mime : "*/*";
    }

    // Match LocalFileManager's page extensions. Reject archives of chapters,
    // even if the outer ZIP also carries a cover or README. Never unpack it.
    static boolean hasBookPage(ZipFile archive) throws Failure {
        boolean foundPage = false;
        java.util.Enumeration<? extends ZipEntry> files = archive.entries();
        while (files.hasMoreElements()) {
            ZipEntry entry;
            try {
                entry = files.nextElement();
            } catch (ZipError e) {
                // Android 14's native-backed iterator throws Error, not
                // ZipException, when it cannot read an indexed entry.
                throw new Failure("Cannot read chapter archive. Choose a valid CBZ or ZIP.");
            }
            String path = entry.getName();
            String name = path.substring(path.lastIndexOf('/') + 1);
            int dot = name.lastIndexOf('.');
            if (entry.isDirectory() || name.startsWith(".") || dot < 0) continue;
            switch (name.substring(dot + 1).toLowerCase(Locale.ROOT)) {
                case "cbz": case "zip": return false;
                case "txt": if (!path.endsWith("desc.txt")) foundPage = true; break;
                case "md": case "jpg": case "jpeg": case "png": case "webp":
                case "gif": case "heic": case "avif": foundPage = true; break;
                default: break;
            }
        }
        return foundPage;
    }

    // The caller owns an unlinked APK-private file so even a provider pipe
    // can be inspected as a seekable ZIP without leaving a cache pathname.
    static long stageBook(RandomAccessFile stage, String fdPath, InputStream source, long declared) throws IOException {
        checkSize(declared);
        long total = 0;
        byte[] buffer = new byte[32768];
        int n;
        while ((n = source.read(buffer)) != -1) {
            if (n == 0) throw new Failure("Document provider returned an empty read.");
            if (n > LIMIT - total) throw new Failure("File exceeds the 1 GiB import limit.");
            total += n;
            stage.write(buffer, 0, n);
        }
        if (declared >= 0 && declared != total) throw new Failure("Incomplete document from provider.");
        try (ZipFile archive = new ZipFile(fdPath)) {
            if (!hasBookPage(archive)) throw new Failure("Choose one chapter with supported pages, without nested chapter archives.");
        } catch (ZipException e) {
            throw new Failure("Cannot read chapter archive. Choose a valid CBZ or ZIP.");
        }
        return total;
    }

    // A 'P' response means shell could reach a root-owned directory but could
    // not create its temporary file. No source bytes have been consumed yet.
    static int send(Process helper, int app, byte[] name, byte[] series, InputStream source, long declared, Commit commit)
            throws IOException {
        return sendWithLimit(helper, app, name, series, source, declared, commit, LIMIT);
    }

    static int sendWithLimit(Process helper, int app, byte[] name, byte[] series, InputStream source, long declared,
                             Commit commit, long limit) throws IOException {
        try (DataOutputStream out = new DataOutputStream(helper.getOutputStream());
             InputStream reply = helper.getInputStream()) {
            if (declared > limit) throw new Failure("File exceeds the 1 GiB import limit.");
            for (char c : "IWC2".toCharArray()) if (reply.read() != c) return -1;
            out.writeByte(app);
            out.writeShort(name.length);
            out.write(name);
            out.writeShort(series == null ? 0 : series.length);
            if (series != null) out.write(series);
            out.flush();
            int result = reply.read();
            if (result != 'R') return result;
            byte[] buf = new byte[32768];
            long total = 0;
            for (;;) {
                int n = source.read(buf);
                if (n == -1) break;
                if (n == 0) throw new Failure("Document provider returned an empty read.");
                if (n > limit - total) throw new Failure("File exceeds the 1 GiB import limit.");
                total += n;
                out.writeInt(n);
                out.write(buf, 0, n);
            }
            out.flush();
            if (declared >= 0 && declared != total) throw new Failure("Incomplete document from provider.");
            if (!commit.allowed()) throw new Failure("Import interrupted before saving.");
            out.writeInt(0);
            out.flush();
            return reply.read();
        }
    }

    // IWC3: stage a read-only copy into home/<app>/tmp/Inbox/<subdir>/<name>
    // for a running guest's UIDocumentPickerViewController (asCopy:YES).
    static int sendInbox(Process helper, int app, String subdir, byte[] name, InputStream source, long declared, Commit commit)
            throws IOException {
        return sendInboxWithLimit(helper, app, subdir, name, source, declared, commit, LIMIT);
    }

    static int sendInboxWithLimit(Process helper, int app, String subdir, byte[] name, InputStream source, long declared,
                                  Commit commit, long limit) throws IOException {
        byte[] sub = subdir == null ? null : subdir.getBytes(StandardCharsets.US_ASCII);
        if (sub == null || sub.length != 17 || sub[0] != 'r') throw new Failure("Invalid picker staging folder.");
        try (DataOutputStream out = new DataOutputStream(helper.getOutputStream());
             InputStream reply = helper.getInputStream()) {
            if (declared > limit) throw new Failure("File exceeds the 1 GiB import limit.");
            for (char c : "IWC3".toCharArray()) if (reply.read() != c) return -1;
            out.writeByte(app);
            out.writeShort(sub.length);
            out.write(sub);
            out.writeShort(name.length);
            out.write(name);
            out.flush();
            int result = reply.read();
            if (result != 'R') return result;
            byte[] buf = new byte[32768];
            long total = 0;
            for (;;) {
                int n = source.read(buf);
                if (n == -1) break;
                if (n == 0) throw new Failure("Document provider returned an empty read.");
                if (n > limit - total) throw new Failure("File exceeds the 1 GiB import limit.");
                total += n;
                out.writeInt(n);
                out.write(buf, 0, n);
            }
            out.flush();
            if (declared >= 0 && declared != total) throw new Failure("Incomplete document from provider.");
            if (!commit.allowed()) throw new Failure("Import interrupted before saving.");
            out.writeInt(0);
            out.flush();
            return reply.read();
        }
    }

    static final int BUCKET_OUTBOX = 0; // tmp/Outbox/r<hex>: file export and share
    static final int BUCKET_MEDIA = 1;  // tmp/ioswine-media/photos-<hex>: gallery save

    static String mediaTicket(long requestId) throws Failure {
        if (requestId == 0) throw new Failure("Invalid gallery request.");
        return String.format(Locale.ROOT, "photos-%016x", requestId);
    }

    // IWC4: stream a guest-staged snapshot (tmp/Outbox or tmp/ioswine-media)
    // into sink. Returns 'D' only after exactly size bytes and a clean EOF.
    static int receiveStaged(Process helper, int app, int bucket, String ticket, byte[] leaf, long size,
                             OutputStream sink) throws IOException {
        return receiveStaged(helper, app, bucket, ticket, leaf, size, sink, null);
    }

    static int receiveStaged(Process helper, int app, int bucket, String ticket, byte[] leaf, long size,
                             OutputStream sink, Commit active) throws IOException {
        long cap = bucket == BUCKET_MEDIA ? PHOTO_LIMIT : LIMIT;
        if (size < 0 || size > cap) {
            throw new Failure(bucket == BUCKET_MEDIA ? "File exceeds the 64 MiB limit." : "File exceeds the 1 GiB limit.");
        }
        if (active != null && !active.allowed()) throw new Failure("Transfer interrupted.");
        byte[] t = ticket.getBytes(StandardCharsets.US_ASCII);
        try (DataOutputStream out = new DataOutputStream(helper.getOutputStream());
             DataInputStream reply = new DataInputStream(helper.getInputStream())) {
            for (char c : "IWC4".toCharArray()) if (reply.read() != c) return -1;
            out.writeByte(app);
            out.writeByte(bucket);
            out.writeShort(t.length);
            out.write(t);
            out.writeShort(leaf.length);
            out.write(leaf);
            out.writeLong(size);
            out.flush();
            int result = reply.read();
            if (result != 'R') return result;
            byte[] buf = new byte[32768];
            long total = 0;
            for (;;) {
                if (active != null && !active.allowed()) throw new Failure("Transfer interrupted.");
                int n = reply.readInt();
                if (n == 0) break;
                if (n < 0 || n > buf.length || n > size - total) throw new Failure("Staged file changed while reading.");
                reply.readFully(buf, 0, n);
                sink.write(buf, 0, n);
                total += n;
            }
            result = reply.read();
            return result == 'D' && total != size ? 'L' : result;
        }
    }

    // IWC5: stage spooled gallery items into tmp/Inbox/photos-<hex>/ through
    // the guest's photos_stage_picked. Nothing is published before 'C'.
    static int sendPhotos(Process helper, int app, long requestId, int[] formats, String[] leaves, File[] spools,
                          Commit commit) throws IOException {
        int count = formats.length;
        if (count < 1 || count > 8 || leaves.length != count || spools.length != count) throw new Failure("Invalid selection.");
        long sum = 0;
        for (File f : spools) sum = addSize(sum, f.length(), PHOTO_LIMIT, "Selection exceeds the 64 MiB limit.");
        try (DataOutputStream out = new DataOutputStream(helper.getOutputStream());
             InputStream reply = helper.getInputStream()) {
            for (char c : "IWC5".toCharArray()) if (reply.read() != c) return -1;
            out.writeByte(app);
            out.writeLong(requestId);
            out.writeByte(count);
            for (int i = 0; i < count; i++) {
                byte[] leaf = leaves[i].getBytes(StandardCharsets.US_ASCII);
                out.writeByte(formats[i]);
                out.writeByte(leaf.length);
                out.write(leaf);
                out.writeInt((int) spools[i].length());
            }
            out.flush();
            int result = reply.read();
            if (result != 'R') return result;
            byte[] buf = new byte[32768];
            for (File spool : spools) {
                long left = spool.length();
                try (InputStream in = new FileInputStream(spool)) {
                    int n;
                    while (left > 0 && (n = in.read(buf, 0, (int) Math.min(buf.length, left))) > 0) {
                        if (!commit.allowed()) throw new Failure("Import interrupted before saving.");
                        out.writeInt(n);
                        out.write(buf, 0, n);
                        left -= n;
                    }
                }
                if (left != 0) throw new Failure("Selection changed while staging.");
                out.writeInt(0);
            }
            out.flush();
            if (!commit.allowed()) throw new Failure("Import interrupted before saving.");
            out.writeByte('C');
            out.flush();
            return reply.read();
        }
    }

    static String resultMessage(int result) {
        switch (result) {
            case 'D': return "Copied to Documents";
            case 'E': return "Name already exists in Documents. Original kept.";
            case 'H': return "Documents unavailable. Launch the app once, then stop it.";
            case 'S': return "Local Files folder unavailable or unsafe. Check the series name and folder access.";
            case 'T': return "Cannot safely write in Documents. Check access, space and filesystem.";
            case 'L': return "File exceeds the 1 GiB import limit.";
            case 'N': return "Invalid file name or destination.";
            default: return "Copy helper unavailable or interrupted. Check Documents before retrying.";
        }
    }
}
