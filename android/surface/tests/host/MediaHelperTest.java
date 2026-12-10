package org.ioswine.surface;

import java.io.ByteArrayOutputStream;
import java.io.DataOutputStream;
import java.io.File;
import java.io.IOException;
import java.io.InputStream;
import java.io.RandomAccessFile;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.Paths;
import java.nio.file.attribute.PosixFilePermissions;
import java.util.Arrays;

/** IWC4 (read a guest-staged file) and IWC5 (stage a gallery selection):
 *  real Java protocol -> pipes -> real unprivileged copy helper -> mirror home. */
public final class MediaHelperTest {
    static Path helper, mirror, home;
    static int checks;

    static void check(boolean ok) {
        checks++;
        if (!ok) throw new AssertionError("check " + checks);
    }

    static Process child(String mode) throws IOException {
        return new ProcessBuilder(helper.toString(), mode).directory(mirror.toFile()).start();
    }

    static Path dir(Path p) throws IOException {
        Files.createDirectories(p);
        Files.setPosixFilePermissions(p, PosixFilePermissions.fromString("rwx------"));
        return p;
    }

    static Path staged(String app, String bucket, String ticket, String leaf, byte[] data) throws IOException {
        Path t = dir(home.resolve(app).resolve("tmp").resolve(bucket).resolve(ticket));
        Path f = t.resolve(leaf);
        Files.write(f, data);
        Files.setPosixFilePermissions(f, PosixFilePermissions.fromString("r--------"));
        return f;
    }

    static final class Read {
        int result;
        byte[] data;
    }

    static Read read(int app, int bucket, String ticket, byte[] leaf, long size) throws Exception {
        Process p = child("shell-staged");
        ByteArrayOutputStream sink = new ByteArrayOutputStream();
        Read r = new Read();
        try {
            r.result = DocumentTransfer.receiveStaged(p, app, bucket, ticket, leaf, size, sink);
        } finally {
            p.getOutputStream().close();
            p.waitFor();
        }
        r.data = sink.toByteArray();
        return r;
    }

    static Read read(int app, int bucket, String ticket, String leaf, long size) throws Exception {
        return read(app, bucket, ticket, leaf.getBytes(StandardCharsets.UTF_8), size);
    }

    static byte[] bytes(int n, int seed) {
        byte[] b = new byte[n];
        for (int i = 0; i < n; i++) b[i] = (byte) (i * 31 + seed);
        return b;
    }

    static void stagedReads() throws Exception {
        byte[] json = "{\"backup\":true}".getBytes(StandardCharsets.UTF_8);
        String outbox = DocumentTransfer.inboxSubdir(0x11);
        staged("aidoku", "Outbox", outbox, "Aidoku backup 本.aib", json);
        Read r = read(0, DocumentTransfer.BUCKET_OUTBOX, outbox, "Aidoku backup 本.aib", json.length);
        check(r.result == 'D' && Arrays.equals(r.data, json));

        // Larger than one 32 KiB chunk.
        byte[] big = bytes(200_000, 7);
        staged("feather", "Outbox", DocumentTransfer.inboxSubdir(0x12), "cert.p12", big);
        r = read(2, DocumentTransfer.BUCKET_OUTBOX, DocumentTransfer.inboxSubdir(0x12), "cert.p12", big.length);
        check(r.result == 'D' && Arrays.equals(r.data, big));

        // Empty file.
        staged("aidoku", "Outbox", DocumentTransfer.inboxSubdir(0x13), "empty.json", new byte[0]);
        r = read(0, DocumentTransfer.BUCKET_OUTBOX, DocumentTransfer.inboxSubdir(0x13), "empty.json", 0);
        check(r.result == 'D' && r.data.length == 0);

        // Gallery bucket.
        byte[] png = png(4000);
        String media = DocumentTransfer.mediaTicket(0xabcdefL);
        check(media.equals("photos-0000000000abcdef"));
        staged("yattee", "ioswine-media", media, "Image.png", png);
        r = read(1, DocumentTransfer.BUCKET_MEDIA, media, "Image.png", png.length);
        check(r.result == 'D' && Arrays.equals(r.data, png));

        // Declared size differs from the committed file.
        r = read(0, DocumentTransfer.BUCKET_OUTBOX, outbox, "Aidoku backup 本.aib", json.length + 1);
        check(r.result == 'L' && r.data.length == 0);
        r = read(0, DocumentTransfer.BUCKET_OUTBOX, outbox, "Aidoku backup 本.aib", json.length - 1);
        check(r.result == 'L' && r.data.length == 0);
        // Missing file / ticket / wrong bucket for the ticket.
        check(read(0, DocumentTransfer.BUCKET_OUTBOX, outbox, "missing.aib", 1).result == 'H');
        check(read(0, DocumentTransfer.BUCKET_OUTBOX, DocumentTransfer.inboxSubdir(0x99), "x.aib", 1).result == 'H');
        check(read(0, DocumentTransfer.BUCKET_MEDIA, outbox, "Image.png", 1).result == 'N');
        check(read(0, DocumentTransfer.BUCKET_OUTBOX, media, "Image.png", 1).result == 'N');
        // Bad ticket names and leaves never reach the filesystem.
        check(read(0, DocumentTransfer.BUCKET_OUTBOX, "r0000000000000000", "x", 1).result == 'N');
        check(read(0, DocumentTransfer.BUCKET_OUTBOX, "r00000000000000G1", "x", 1).result == 'N');
        check(read(0, DocumentTransfer.BUCKET_OUTBOX, "../../../../etc", "x", 1).result == 'N');
        check(read(0, DocumentTransfer.BUCKET_OUTBOX, outbox, "..", 1).result == 'N');
        check(read(0, DocumentTransfer.BUCKET_OUTBOX, outbox, "../" + outbox + "/x", 1).result == 'N');
        check(read(0, DocumentTransfer.BUCKET_OUTBOX, outbox, "a\\b", 1).result == 'N');
        check(read(0, DocumentTransfer.BUCKET_OUTBOX, outbox, new byte[]{'a', 0, 'b'}, 1).result == 'N');
        check(read(5, DocumentTransfer.BUCKET_OUTBOX, outbox, "x", 1).result == 'N');
        try {
            read(0, DocumentTransfer.BUCKET_OUTBOX, outbox, "x", DocumentTransfer.LIMIT + 1);
            throw new AssertionError("oversize read");
        } catch (DocumentTransfer.Failure expected) { check(true); }

        // Links: a symlinked leaf, a hard-linked leaf, a symlinked ticket and a symlinked Outbox.
        Path secret = Files.write(mirror.resolve("secret.txt"), "secret".getBytes(StandardCharsets.UTF_8));
        String linkTicket = DocumentTransfer.inboxSubdir(0x21);
        Path ticketDir = dir(home.resolve("aidoku/tmp/Outbox").resolve(linkTicket));
        Files.createSymbolicLink(ticketDir.resolve("link.txt"), secret);
        r = read(0, DocumentTransfer.BUCKET_OUTBOX, linkTicket, "link.txt", 6);
        check(r.result == 'S' && r.data.length == 0);
        Files.createLink(ticketDir.resolve("hard.txt"), secret);
        check(read(0, DocumentTransfer.BUCKET_OUTBOX, linkTicket, "hard.txt", 6).result == 'S');
        Path elsewhere = dir(mirror.resolve("elsewhere"));
        Files.write(elsewhere.resolve("x.txt"), "x".getBytes(StandardCharsets.UTF_8));
        Files.createSymbolicLink(home.resolve("aidoku/tmp/Outbox").resolve(DocumentTransfer.inboxSubdir(0x22)), elsewhere);
        check(read(0, DocumentTransfer.BUCKET_OUTBOX, DocumentTransfer.inboxSubdir(0x22), "x.txt", 1).result != 'D');
        dir(home.resolve("yattee/tmp"));
        Files.createSymbolicLink(home.resolve("yattee/tmp/Outbox"), home.resolve("aidoku/tmp/Outbox"));
        check(read(1, DocumentTransfer.BUCKET_OUTBOX, outbox, "Aidoku backup 本.aib", json.length).result != 'D');
        // Group-writable ticket directory, FIFO and directory leaves.
        String loose = DocumentTransfer.inboxSubdir(0x23);
        Path looseDir = dir(home.resolve("aidoku/tmp/Outbox").resolve(loose));
        Files.write(looseDir.resolve("a.txt"), "a".getBytes(StandardCharsets.UTF_8));
        Files.setPosixFilePermissions(looseDir, PosixFilePermissions.fromString("rwxrwx---"));
        check(read(0, DocumentTransfer.BUCKET_OUTBOX, loose, "a.txt", 1).result == 'S');
        Process mk = new ProcessBuilder("mkfifo", ticketDir.resolve("pipe").toString()).start();
        check(mk.waitFor() == 0);
        check(read(0, DocumentTransfer.BUCKET_OUTBOX, linkTicket, "pipe", 0).result == 'S');
        dir(ticketDir.resolve("sub"));
        check(read(0, DocumentTransfer.BUCKET_OUTBOX, linkTicket, "sub", 0).result == 'S');
        // A writable staged file is refused.
        Path writable = staged("aidoku", "Outbox", DocumentTransfer.inboxSubdir(0x24), "w.txt", new byte[]{1});
        Files.setPosixFilePermissions(writable, PosixFilePermissions.fromString("rw-rw-rw-"));
        check(read(0, DocumentTransfer.BUCKET_OUTBOX, DocumentTransfer.inboxSubdir(0x24), "w.txt", 1).result == 'S');
    }

    static byte[] jpeg(int n) {
        byte[] b = bytes(n, 3);
        b[0] = (byte) 0xff; b[1] = (byte) 0xd8; b[2] = (byte) 0xff;
        return b;
    }

    static byte[] png(int n) {
        byte[] b = bytes(n, 5);
        byte[] magic = {(byte) 137, 80, 78, 71, 13, 10, 26, 10};
        System.arraycopy(magic, 0, b, 0, magic.length);
        return b;
    }

    static byte[] mp4(int n) {
        byte[] b = bytes(n, 9);
        byte[] head = {0, 0, 0, 24, 'f', 't', 'y', 'p', 'i', 's', 'o', 'm', 0, 0, 2, 0, 'i', 's', 'o', 'm', 'm', 'p', '4', '1'};
        System.arraycopy(head, 0, b, 0, head.length);
        return b;
    }

    static File spool(String name, byte[] data) throws IOException {
        return Files.write(mirror.resolve("spool-" + name), data).toFile();
    }

    static int stage(int app, long id, int[] formats, String[] leaves, File[] spools, DocumentTransfer.Commit commit)
            throws Exception {
        Process p = child("shell-photos");
        try {
            return DocumentTransfer.sendPhotos(p, app, id, formats, leaves, spools, commit);
        } finally {
            p.getOutputStream().close();
            p.waitFor();
        }
    }

    static Path inbox(String app, long id) {
        return home.resolve(app).resolve("tmp/Inbox").resolve(String.format("photos-%016x", id));
    }

    static void photoStaging() throws Exception {
        dir(home.resolve("aidoku/tmp"));
        byte[] one = jpeg(70_000);
        check(stage(0, 0x51, new int[]{1}, new String[]{"Selection-1.jpg"}, new File[]{spool("a", one)}, () -> true) == 'D');
        Path ticket = inbox("aidoku", 0x51);
        check(Arrays.equals(Files.readAllBytes(ticket.resolve("Selection-1.jpg")), one));
        check(!Files.getPosixFilePermissions(ticket).contains(java.nio.file.attribute.PosixFilePermission.GROUP_WRITE));
        check(((Number) Files.getAttribute(ticket.resolve("Selection-1.jpg"), "unix:nlink")).intValue() == 1);

        byte[] p = png(10), v = mp4(5000), j = jpeg(4);
        check(stage(0, 0x52, new int[]{2, 3, 1}, new String[]{"Selection-1.png", "Selection-2.mp4", "Selection-3.jpg"},
                new File[]{spool("p", p), spool("v", v), spool("j", j)}, () -> true) == 'D');
        check(Arrays.equals(Files.readAllBytes(inbox("aidoku", 0x52).resolve("Selection-1.png")), p));
        check(Arrays.equals(Files.readAllBytes(inbox("aidoku", 0x52).resolve("Selection-2.mp4")), v));
        check(Arrays.equals(Files.readAllBytes(inbox("aidoku", 0x52).resolve("Selection-3.jpg")), j));

        // The same ticket is never overwritten.
        check(stage(0, 0x51, new int[]{1}, new String[]{"Selection-1.jpg"}, new File[]{spool("b", jpeg(9))}, () -> true) == 'T');
        check(Arrays.equals(Files.readAllBytes(ticket.resolve("Selection-1.jpg")), one));
        // A bad signature in the second item rolls back the whole ticket.
        check(stage(0, 0x53, new int[]{1, 2}, new String[]{"Selection-1.jpg", "Selection-2.png"},
                new File[]{spool("c", jpeg(100)), spool("d", jpeg(100))}, () -> true) == 'T');
        check(!Files.exists(inbox("aidoku", 0x53)));
        // Names and formats are checked by the guest's own codec.
        check(stage(0, 0x54, new int[]{1}, new String[]{"../x.jpg"}, new File[]{spool("e", jpeg(9))}, () -> true) == 'N');
        check(stage(0, 0x54, new int[]{1}, new String[]{"Selection-1.png"}, new File[]{spool("e", jpeg(9))}, () -> true) == 'N');
        check(stage(0, 0x54, new int[]{1, 1}, new String[]{"A.jpg", "a.JPG"},
                new File[]{spool("e", jpeg(9)), spool("f", jpeg(9))}, () -> true) == 'N');
        check(stage(0, 0, new int[]{1}, new String[]{"A.jpg"}, new File[]{spool("e", jpeg(9))}, () -> true) == 'N');
        check(stage(0, 0x54, new int[]{1}, new String[]{"A.jpg"}, new File[]{spool("z", new byte[0])}, () -> true) == 'N');
        check(!Files.exists(inbox("aidoku", 0x54)));
        // A refused commit (guest gone) publishes nothing.
        try {
            stage(0, 0x55, new int[]{1}, new String[]{"Selection-1.jpg"}, new File[]{spool("g", jpeg(9))}, () -> false);
            throw new AssertionError("commit ignored");
        } catch (DocumentTransfer.Failure expected) {
            check(!Files.exists(inbox("aidoku", 0x55)));
        }
        // More than 64 MiB in total never reaches the helper ...
        File sparse = mirror.resolve("spool-huge").toFile();
        try (RandomAccessFile f = new RandomAccessFile(sparse, "rw")) { f.setLength(DocumentTransfer.LIMIT + 1); }
        try {
            stage(0, 0x56, new int[]{1}, new String[]{"A.jpg"}, new File[]{sparse}, () -> true);
            throw new AssertionError("oversize selection");
        } catch (DocumentTransfer.Failure expected) { check(true); }
        // ... and a forged declaration is refused by the helper before any byte.
        Process raw = child("shell-photos");
        try (DataOutputStream out = new DataOutputStream(raw.getOutputStream()); InputStream in = raw.getInputStream()) {
            check(Arrays.equals(in.readNBytes(4), "IWC5".getBytes(StandardCharsets.US_ASCII)));
            out.writeByte(0);
            out.writeLong(0x57);
            out.writeByte(2);
            for (int i = 0; i < 2; i++) {
                out.writeByte(1);
                out.writeByte(5);
                out.write(("A" + i + ".jpg").getBytes(StandardCharsets.US_ASCII));
                out.writeInt(40 * 1024 * 1024);
            }
            out.flush();
            check(in.read() == 'N');
        }
        raw.waitFor();
        check(!Files.exists(inbox("aidoku", 0x57)));
        // A stream longer than declared is refused and leaves nothing.
        raw = child("shell-photos");
        try (DataOutputStream out = new DataOutputStream(raw.getOutputStream()); InputStream in = raw.getInputStream()) {
            check(Arrays.equals(in.readNBytes(4), "IWC5".getBytes(StandardCharsets.US_ASCII)));
            out.writeByte(0);
            out.writeLong(0x58);
            out.writeByte(1);
            out.writeByte(1);
            out.writeByte(5);
            out.write("A.jpg".getBytes(StandardCharsets.US_ASCII));
            out.writeInt(4);
            out.flush();
            check(in.read() == 'R');
            out.writeInt(8);
            out.write(jpeg(8));
            out.flush();
            check(in.read() == 'L');
        }
        raw.waitFor();
        check(!Files.exists(inbox("aidoku", 0x58)));
        // A container whose tmp is a link is refused; so is an unknown app.
        Files.move(home.resolve("feather/tmp"), home.resolve("feather/real-tmp"));
        Files.createSymbolicLink(home.resolve("feather/tmp"), home.resolve("feather/real-tmp"));
        check(stage(2, 0x59, new int[]{1}, new String[]{"A.jpg"}, new File[]{spool("h", jpeg(9))}, () -> true) == 'H');
        check(!Files.exists(home.resolve("feather/real-tmp/Inbox")));
        check(stage(3, 0x59, new int[]{1}, new String[]{"A.jpg"}, new File[]{spool("h", jpeg(9))}, () -> true) == 'N');
    }

    public static void main(String[] args) throws Exception {
        helper = Paths.get(args[0]).toAbsolutePath();
        mirror = Paths.get(args[1]).toAbsolutePath();
        home = mirror.resolve("ioswine/home");
        for (String app : new String[]{"aidoku", "yattee"}) dir(home.resolve(app));
        stagedReads();
        photoStaging();
        System.out.println("media helper: " + checks + " checks passed (IWC4/IWC5 -> unprivileged C helper)");
    }
}
