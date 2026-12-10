package org.ioswine.surface;

import java.io.ByteArrayInputStream;
import java.io.ByteArrayOutputStream;
import java.io.DataOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.io.RandomAccessFile;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.Paths;
import java.nio.file.attribute.PosixFilePermission;
import java.nio.file.attribute.PosixFilePermissions;
import java.util.Arrays;
import java.util.Set;
import java.util.Enumeration;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;
import java.util.concurrent.Future;
import java.util.concurrent.TimeUnit;
import java.util.zip.ZipEntry;
import java.util.zip.ZipError;
import java.util.zip.ZipOutputStream;
import java.util.zip.ZipFile;

/** Real Java writer -> POSIX pipes -> real (non-root) copy helper -> mirror of launch.sh's homes. */
public final class DocumentCopyTest {
    static Path helper, mirror, home, documents;
    static final String NAME = "Chapter 'one' $2; 本.cbz";
    static int checks;

    static void check(boolean ok) {
        checks++;
        if (!ok) throw new AssertionError("check " + checks);
    }

    static Process child() throws IOException {
        return new ProcessBuilder(helper.toString(), "shell").directory(mirror.toFile()).start();
    }

    static Process childWithEnv(String mode, String envKey, String envVal) throws IOException {
        ProcessBuilder pb = new ProcessBuilder(helper.toString(), mode).directory(mirror.toFile());
        pb.environment().put(envKey, envVal);
        return pb.start();
    }

    static Process inboxChild() throws IOException {
        return new ProcessBuilder(helper.toString(), "shell-inbox").directory(mirror.toFile()).start();
    }

    static int sendInbox(int app, String subdir, String name, InputStream in, long declared, DocumentTransfer.Commit commit)
            throws Exception {
        byte[] leaf = DocumentTransfer.leaf(name);
        Process p = inboxChild();
        try {
            return DocumentTransfer.sendInbox(p, app, subdir, leaf, in, declared, commit);
        } finally {
            p.getOutputStream().close();
            p.waitFor();
        }
    }

    static int writeInbox(int app, long reqId, String name, byte[] data) throws Exception {
        return sendInbox(app, DocumentTransfer.inboxSubdir(reqId), name, new ByteArrayInputStream(data), -1, () -> true);
    }

    static int send(int app, String name, String series, InputStream in, long declared, DocumentTransfer.Commit commit)
            throws Exception {
        byte[] leaf = DocumentTransfer.leaf(name);
        Process p = child();
        try {
            return DocumentTransfer.send(p, app, leaf, series == null ? null : DocumentTransfer.leaf(series), in, declared, commit);
        } finally {
            p.getOutputStream().close();
            p.waitFor();
        }
    }

    static int write(int app, String name, byte[] data) throws Exception {
        return write(app, name, null, data);
    }

    static int write(int app, String name, String series, byte[] data) throws Exception {
        return send(app, name, series, new ByteArrayInputStream(data), -1, () -> true);
    }

    static void interrupted(InputStream in, long declared, DocumentTransfer.Commit commit) throws Exception {
        try {
            send(0, "partial.txt", null, in, declared, commit);
            throw new AssertionError("incomplete transfer reported success");
        } catch (IOException expected) {
            check(!Files.exists(documents.resolve("partial.txt")));
        }
    }

    static byte[] archive() throws IOException {
        ByteArrayOutputStream out = new ByteArrayOutputStream();
        try (ZipOutputStream zip = new ZipOutputStream(out)) {
            zip.putNextEntry(new ZipEntry("001.txt"));
            zip.write("Test chapter".getBytes("UTF-8"));
            zip.closeEntry();
            zip.putNextEntry(new ZipEntry("binary"));
            byte[] pages = new byte[120000];
            new java.util.Random(77).nextBytes(pages);
            zip.write(pages);
        }
        return out.toByteArray();
    }

    static void invalid(byte[] leaf, int app) throws Exception {
        Process p = child();
        for (char c : "IWC2".toCharArray()) check(p.getInputStream().read() == c);
        try (DataOutputStream out = new DataOutputStream(p.getOutputStream())) {
            out.writeByte(app);
            out.writeShort(leaf.length);
            out.write(leaf);
        }
        check(p.getInputStream().read() == 'N' && p.waitFor() != 0);
    }

    static void boundaries(byte[] book) throws Exception {
        for (String bad : new String[]{"", ".", "..", "sub/a", "../b", "a\\b", "tab\t", "\0x", "\u007f", "x".repeat(256)}) {
            invalid(bad.getBytes("UTF-8"), 0);
            try { DocumentTransfer.leaf(bad); throw new AssertionError(bad); }
            catch (DocumentTransfer.Failure expected) { check(true); }
        }
        invalid(new byte[]{'x'}, 255);
        try { DocumentTransfer.leaf(null); throw new AssertionError("null provider name"); }
        catch (DocumentTransfer.Failure expected) { check(true); }
        interrupted(new InputStream() {
            public int read() { throw new AssertionError("read oversized provider"); }
        }, DocumentTransfer.LIMIT + 1, () -> true);
        interrupted(new ByteArrayInputStream(book), book.length + 1, () -> true);
        interrupted(new ByteArrayInputStream(book), book.length, () -> false);
        interrupted(new InputStream() {
            int reads;
            public int read() { throw new AssertionError(); }
            public int read(byte[] block) throws IOException {
                if (++reads == 2) throw new IOException("provider disconnected");
                return block.length;
            }
        }, -1, () -> true);

        // Endless stream past cap (with bounded host cap to avoid writing 1 GiB onto scratch disk).
        final long testCap = 1024L * 1024;
        Process endlessProc = childWithEnv("shell", "IOSWINE_TEST_BYTE_LIMIT", Long.toString(testCap));
        try {
            DocumentTransfer.sendWithLimit(endlessProc, 0, DocumentTransfer.leaf("partial.txt"), null,
                    new InputStream() {
                        public int read() { throw new AssertionError(); }
                        public int read(byte[] block) { return block.length; }
                    }, -1, () -> true, testCap);
            throw new AssertionError("endless stream accepted");
        } catch (IOException expected) {
            check(!Files.exists(documents.resolve("partial.txt")));
        } finally {
            endlessProc.getOutputStream().close();
            endlessProc.waitFor();
        }

        // Bypass Java's checks: exact limit + one byte must fail in the helper too.
        Process p = childWithEnv("shell", "IOSWINE_TEST_BYTE_LIMIT", Long.toString(testCap));
        for (char c : "IWC2".toCharArray()) check(p.getInputStream().read() == c);
        try (DataOutputStream out = new DataOutputStream(p.getOutputStream())) {
            out.writeByte(0); out.writeShort(3); out.writeBytes("big"); out.writeShort(0); out.flush();
            check(p.getInputStream().read() == 'R');
            byte[] chunk = new byte[32768];
            for (long n = 0; n < testCap; n += chunk.length) {
                out.writeInt(chunk.length); out.write(chunk);
            }
            out.writeInt(1);
        }
        check(p.getInputStream().read() == 'L' && p.waitFor() != 0 && !Files.exists(documents.resolve("big")));

        // Oversized chunk header (> 32 KiB) is rejected immediately against default 1 GiB cap.
        p = child();
        for (char c : "IWC2".toCharArray()) check(p.getInputStream().read() == c);
        try (DataOutputStream out = new DataOutputStream(p.getOutputStream())) {
            out.writeByte(0); out.writeShort(5); out.writeBytes("chunk"); out.writeShort(0); out.flush();
            check(p.getInputStream().read() == 'R');
            out.writeInt(65536);
        }
        check(p.getInputStream().read() == 'L' && p.waitFor() != 0 && !Files.exists(documents.resolve("chunk")));
    }

    static void links(byte[] book) throws Exception {
        Path outside = Files.createDirectory(mirror.resolve("outside"));
        Path sentinel = Files.write(outside.resolve("original"), book);
        Files.createSymbolicLink(documents.resolve("alias"), sentinel);
        check(write(0, "alias", new byte[]{1}) == 'E' && Arrays.equals(Files.readAllBytes(sentinel), book));
        Files.createDirectory(documents.resolve("folder"));
        check(write(0, "folder", book) == 'E');
        for (Path part : new Path[]{documents, documents.getParent(), home, home.getParent()}) {
            Path renamed = part.resolveSibling(part.getFileName() + "-real");
            Files.move(part, renamed);
            Files.createSymbolicLink(part, renamed); // valid link to the correct target is still rejected
            check(write(0, "forbidden", book) == 'H');
            Files.delete(part);
            Files.move(renamed, part);
        }
        check(!Files.exists(documents.resolve("forbidden")));
    }

    static void seriesBooks(byte[] book) throws Exception {
        String group = "Café $1; 本";
        check(DocumentTransfer.seriesLeaf("Cafe\u0301 $1; 本").equals(group));
        check(DocumentTransfer.isLocalBook(0, NAME) && DocumentTransfer.isLocalBook(0, "chapter.ZiP"));
        check(!DocumentTransfer.isLocalBook(0, "my.zip.txt") && !DocumentTransfer.isLocalBook(1, NAME));
        check(DocumentTransfer.destination(NAME, group).equals("Documents/Local/" + group + "/" + NAME));
        Path stage = Files.createTempFile(mirror, "private", ".zip");
        try (RandomAccessFile fd = new RandomAccessFile(stage.toFile(), "rw")) {
            Path pin;
            try (java.util.stream.Stream<Path> fds = Files.list(Paths.get("/proc/self/fd"))) {
                pin = fds.filter(p -> {
                    try { return Files.isSameFile(stage, p); } catch (IOException e) { return false; }
                }).findFirst().orElseThrow();
            }
            Files.delete(stage);
            check(DocumentTransfer.stageBook(fd, pin.toString(), new ByteArrayInputStream(book), -1) == book.length);
            check(Arrays.equals(Files.readAllBytes(pin), book));
        }
        Path local = documents.resolve("Local"), dir = local.resolve(group);
        check(write(0, NAME, group, book) == 'D');
        check(write(0, "2.ZIP", group, book) == 'D');
        check(write(0, NAME, group, new byte[]{42}) == 'E');
        check(Arrays.equals(Files.readAllBytes(dir.resolve(NAME)), book));
        try (ZipFile zip = new ZipFile(dir.resolve("2.ZIP").toFile())) {
            check(zip.getEntry("001.txt") != null && DocumentTransfer.hasBookPage(zip));
        }
        // Android 14 ZipFile.nextElement() uses ZipError for an unreadable
        // indexed entry. It must become a failed import, not escape the worker.
        try (ZipFile zip = new ZipFile(dir.resolve("2.ZIP").toFile()) {
            @Override public Enumeration<? extends ZipEntry> entries() {
                return new Enumeration<ZipEntry>() {
                    public boolean hasMoreElements() { return true; }
                    public ZipEntry nextElement() { throw new ZipError("unreadable entry"); }
                };
            }
        }) {
            try { DocumentTransfer.hasBookPage(zip); throw new AssertionError("unreadable chapter accepted"); }
            catch (DocumentTransfer.Failure expected) { check(expected.getMessage().contains("chapter archive")); }
        }
        try { send(0, "uncommitted.cbz", group, new ByteArrayInputStream(book), -1, () -> false);
              throw new AssertionError("cancelled import committed"); }
        catch (DocumentTransfer.Failure expected) { check(!Files.exists(dir.resolve("uncommitted.cbz"))); }
        try { send(0, NAME, group, new ByteArrayInputStream(book), book.length + 1, () -> true);
              throw new AssertionError("incomplete import committed"); }
        catch (DocumentTransfer.Failure expected) { check(Arrays.equals(Files.readAllBytes(dir.resolve(NAME)), book)); }
        for (String invalid : new String[]{"../bad", ".hidden", "a/b", "a\\b", "\u0085", " ", "x".repeat(256)}) {
            try { DocumentTransfer.seriesLeaf(invalid); throw new AssertionError("invalid series"); }
            catch (DocumentTransfer.Failure expected) { check(true); }
        }
        for (String bad : new String[]{"..", ".hidden", "a/b", "a\\b"}) {
            Process p = child();
            // Bypass managed validation to exercise the helper's nested leaf parser.
            try (DataOutputStream out = new DataOutputStream(p.getOutputStream())) {
                check(Arrays.equals(p.getInputStream().readNBytes(4), "IWC2".getBytes("UTF-8")));
                out.writeByte(0); out.writeShort(5); out.writeBytes("b.cbz");
                out.writeShort(bad.length()); out.writeBytes(bad);
            }
            check(p.getInputStream().read() == 'N' && p.waitFor() != 0);
        }
        check(write(0, ".hidden.zip", group, book) == 'N' && write(0, "not.txt", group, book) == 'N');
        check(write(1, "chapter.cbz", group, book) == 'N' && !Files.exists(home.resolve("yattee/Documents/Local")));
        Path outside = mirror.resolve("outside");
        Files.createSymbolicLink(local.resolve("alias"), outside);
        check(write(0, "escape.cbz", "alias", book) == 'S');
        Files.createSymbolicLink(dir.resolve("escape.cbz"), outside.resolve("original"));
        check(write(0, "escape.cbz", group, new byte[]{1}) == 'E');
        check(Arrays.equals(Files.readAllBytes(outside.resolve("original")), book));
        Files.move(local, documents.resolve("savedLocal"));
        Files.createSymbolicLink(local, outside);
        check(write(0, "escape.cbz", "series", book) == 'S' && !Files.exists(outside.resolve("series")));
        Files.delete(local);
        Files.move(documents.resolve("savedLocal"), local);
        ByteArrayOutputStream nested = new ByteArrayOutputStream();
        try (ZipOutputStream out = new ZipOutputStream(nested)) {
            for (String name : new String[]{"README.md", "front.jpg", "chapter.cbz", "sub/.page.jpg", "1.desc.txt", "misc.bin"}) {
                out.putNextEntry(new ZipEntry(name)); out.write(book); out.closeEntry();
            }
        }
        for (byte[] bad : new byte[][]{nested.toByteArray(), new byte[7]}) {
            try (RandomAccessFile fd = new RandomAccessFile(stage.toFile(), "rw")) {
                fd.setLength(0);
                DocumentTransfer.stageBook(fd, stage.toString(), new ByteArrayInputStream(bad), -1);
                throw new AssertionError("not a chapter archive");
            }
            catch (DocumentTransfer.Failure expected) { check(true); }
        }
    }

    static void inboxStaging(byte[] book) throws Exception {
        Path aidokuTmp = Files.createDirectories(home.resolve("aidoku/tmp"));
        Files.setPosixFilePermissions(aidokuTmp, PosixFilePermissions.fromString("rwx------"));
        Path featherTmp = Files.createDirectories(home.resolve("feather/tmp"));
        Files.setPosixFilePermissions(featherTmp, PosixFilePermissions.fromString("rwxr-xr-x"));

        check(DocumentTransfer.inboxSubdir(1L).equals("r0000000000000001"));
        check(DocumentTransfer.sanitizeMime("application/zip").equals("application/zip"));
        check(DocumentTransfer.sanitizeMime("bad;mime").equals("*/*"));

        // Aidoku private tmp (0700) -> 0700 dirs and strictly read-only 0400 file.
        check(writeInbox(0, 1L, "Chapter-01.cbz", book) == 'D');
        Path staged1 = aidokuTmp.resolve("Inbox/r0000000000000001/Chapter-01.cbz");
        check(Arrays.equals(Files.readAllBytes(staged1), book));
        Set<PosixFilePermission> p1 = Files.getPosixFilePermissions(staged1);
        check(p1.contains(PosixFilePermission.OWNER_READ) &&
              !p1.contains(PosixFilePermission.OWNER_WRITE) &&
              !p1.contains(PosixFilePermission.GROUP_READ) &&
              !p1.contains(PosixFilePermission.GROUP_WRITE) &&
              !p1.contains(PosixFilePermission.OTHERS_READ) &&
              !p1.contains(PosixFilePermission.OTHERS_WRITE));

        // Same filename with new request ID succeeds independently without collision.
        byte[] book2 = new byte[]{1, 2, 3, 4, 5};
        check(writeInbox(0, 2L, "Chapter-01.cbz", book2) == 'D');
        check(Arrays.equals(Files.readAllBytes(aidokuTmp.resolve("Inbox/r0000000000000002/Chapter-01.cbz")), book2));
        check(Arrays.equals(Files.readAllBytes(staged1), book));
        // Duplicate publish into SAME request subdir is refused without overwrite.
        check(writeInbox(0, 1L, "Chapter-01.cbz", new byte[]{9}) == 'E');
        check(Arrays.equals(Files.readAllBytes(staged1), book));

        // Feather tmp (0755) -> strictly read-only 0444 file; cross-app isolated.
        byte[] ipa = "FAKE-IPA-BYTES".getBytes("UTF-8");
        check(writeInbox(2, 3L, "App.ipa", ipa) == 'D');
        Path stagedFeather = featherTmp.resolve("Inbox/r0000000000000003/App.ipa");
        check(Arrays.equals(Files.readAllBytes(stagedFeather), ipa));
        Set<PosixFilePermission> pf = Files.getPosixFilePermissions(stagedFeather);
        check(!pf.contains(PosixFilePermission.OWNER_WRITE) &&
              !pf.contains(PosixFilePermission.GROUP_WRITE) &&
              !pf.contains(PosixFilePermission.OTHERS_WRITE));
        check(!Files.exists(aidokuTmp.resolve("Inbox/r0000000000000003")));
        check(!Files.exists(featherTmp.resolve("Inbox/r0000000000000001")));

        // Bypass Java: malformed subdirs & leaves rejected by IWC3 helper.
        for (String badSub : new String[]{"r0000000000000000", "../Documents/xxxx", "r123", "r000000000000000A", ".hidden0123456789"}) {
            Process p = inboxChild();
            try (DataOutputStream out = new DataOutputStream(p.getOutputStream())) {
                check(Arrays.equals(p.getInputStream().readNBytes(4), "IWC3".getBytes("UTF-8")));
                byte[] sb = badSub.getBytes("UTF-8");
                out.writeByte(0); out.writeShort(sb.length); out.write(sb);
                out.writeShort(5); out.writeBytes("a.cbz");
            }
            check(p.getInputStream().read() == 'N' && p.waitFor() != 0);
        }
        // Symlinked Inbox subdir rejected and target untouched.
        Path outside = mirror.resolve("outside");
        Files.createSymbolicLink(aidokuTmp.resolve("Inbox/r0000000000000009"), outside);
        check(writeInbox(0, 9L, "escape.cbz", book) == 'S');
        check(!Files.exists(outside.resolve("escape.cbz")));
        Files.delete(aidokuTmp.resolve("Inbox/r0000000000000009"));

        // Uncommitted / cancelled transfer publishes nothing.
        try {
            sendInbox(0, DocumentTransfer.inboxSubdir(10L), "aborted.cbz",
                      new ByteArrayInputStream(book), book.length, () -> false);
            throw new AssertionError("aborted inbox transfer committed");
        } catch (IOException expected) {
            check(!Files.exists(aidokuTmp.resolve("Inbox/r000000000000000a/aborted.cbz")));
        }

        // World-writable Inbox rejected.
        Files.setPosixFilePermissions(featherTmp.resolve("Inbox"), PosixFilePermissions.fromString("rwxrwxrwx"));
        check(writeInbox(2, 11L, "unsafe.ipa", ipa) == 'S');
        Files.setPosixFilePermissions(featherTmp.resolve("Inbox"), PosixFilePermissions.fromString("rwxr-xr-x"));
    }


    /** Edge cases a user reaches through the Android picker. */
    static void pickerEdges(byte[] book) throws Exception {
        // Invalid app targets: refused by both helpers before any directory is touched.
        for (int app : new int[]{3, 0x7f, 0x80, 0xff}) {
            invalid(new byte[]{'x'}, app);
            Process p = inboxChild();
            try (DataOutputStream out = new DataOutputStream(p.getOutputStream())) {
                check(Arrays.equals(p.getInputStream().readNBytes(4), "IWC3".getBytes("UTF-8")));
                out.writeByte(app); out.writeShort(17); out.writeBytes("r0000000000000001");
                out.writeShort(5); out.writeBytes("a.ipa");
            }
            check(p.getInputStream().read() == 'N' && p.waitFor() != 0);
        }
        // A negative Java app index is written as an out-of-range byte.
        check(send(-1, "neg.txt", null, new ByteArrayInputStream(book), -1, () -> true) == 'N');
        check(!Files.exists(documents.resolve("neg.txt")));

        // Accented and emoji names; a second file with the same name never overwrites the first.
        String accented = "árvíztűrő tükörfúrógép 😀.txt";
        check(write(0, accented, book) == 'D');
        check(write(0, accented, new byte[]{7}) == 'E');
        check(Arrays.equals(Files.readAllBytes(documents.resolve(accented)), book));
        String nfd = "a\u0301rvi\u0301ztu\u030br\u0151 tu\u0308ko\u0308rfu\u0301ro\u0301ge\u0301p \ud83d\ude00.txt";
        check(write(0, nfd, new byte[]{8}) == 'D'); // a different byte name is a different file
        check(Arrays.equals(Files.readAllBytes(documents.resolve(accented)), book));
        check(DocumentTransfer.resultMessage('E').equals("Name already exists in Documents. Original kept."));
        check(DocumentTransfer.resultMessage('L').contains("1 GiB") && DocumentTransfer.resultMessage('N').contains("Invalid"));
        check(DocumentTransfer.resultMessage(-1).startsWith("Copy helper unavailable"));

        // Verify 1 GiB cap + integer-overflow rejection without buffering in RAM.
        final long limit = DocumentTransfer.LIMIT;
        check(limit == 1024L * 1024 * 1024);
        try {
            DocumentTransfer.checkSize(limit);
            DocumentTransfer.checkSize(-1);
            check(true);
        } catch (DocumentTransfer.Failure e) { throw new AssertionError("limit refused"); }
        for (long badSize : new long[]{limit + 1, Long.MAX_VALUE}) {
            try { DocumentTransfer.checkSize(badSize); throw new AssertionError("over limit accepted: " + badSize); }
            catch (DocumentTransfer.Failure expected) { check(expected.getMessage().contains("1 GiB")); }
        }
        // Overflow-safe multi-item size accumulation.
        check(DocumentTransfer.addSize(600L * 1024 * 1024, 400L * 1024 * 1024, limit, "cap") == 1000L * 1024 * 1024);
        for (long[] pair : new long[][]{{Long.MAX_VALUE, 1L}, {Long.MAX_VALUE, Long.MAX_VALUE},
                                        {700L * 1024 * 1024, 400L * 1024 * 1024}, {0L, -1L}}) {
            try { DocumentTransfer.addSize(pair[0], pair[1], limit, "cap"); throw new AssertionError("overflow accepted"); }
            catch (DocumentTransfer.Failure expected) { check(true); }
        }

        // Stream >64 MiB (65 MiB) end-to-end through IWC2 and IWC3 under default 1 GiB cap!
        final long over64MiB = 65L * 1024 * 1024;
        InputStream stream65 = new InputStream() {
            long left = over64MiB;
            public int read() { throw new AssertionError(); }
            public int read(byte[] b, int off, int len) {
                if (left == 0) return -1;
                int n = (int) Math.min(len, left);
                left -= n;
                return n;
            }
        };
        check(send(1, "over-64m-vol.cbz", null, stream65, -1, () -> true) == 'D');
        Path over64File = home.resolve("yattee/Documents/over-64m-vol.cbz");
        check(Files.size(over64File) == over64MiB);
        Files.delete(over64File);

        InputStream inbox65 = new InputStream() {
            long left = over64MiB;
            public int read() { throw new AssertionError(); }
            public int read(byte[] b, int off, int len) {
                if (left == 0) return -1;
                int n = (int) Math.min(len, left);
                left -= n;
                return n;
            }
        };
        check(sendInbox(0, DocumentTransfer.inboxSubdir(19L), "big-chapter.cbz", inbox65, over64MiB, () -> true) == 'D');
        Path inbox65File = home.resolve("aidoku/tmp/Inbox/r0000000000000013/big-chapter.cbz");
        check(Files.size(inbox65File) == over64MiB);
        Files.delete(inbox65File);

        // Exact cap boundary: unknown size streams up to exact cap and commits.
        final long testCap = 1024L * 1024;
        Process exactProc = childWithEnv("shell", "IOSWINE_TEST_BYTE_LIMIT", Long.toString(testCap));
        try {
            InputStream exact = new InputStream() {
                long left = testCap;
                public int read() { throw new AssertionError(); }
                public int read(byte[] b, int off, int len) {
                    if (left == 0) return -1;
                    int n = (int) Math.min(len, left);
                    left -= n;
                    return n;
                }
            };
            check(DocumentTransfer.sendWithLimit(exactProc, 1, DocumentTransfer.leaf("exact-unknown.bin"),
                    null, exact, -1, () -> true, testCap) == 'D');
        } finally {
            exactProc.getOutputStream().close();
            exactProc.waitFor();
        }
        Path exactFile = home.resolve("yattee/Documents/exact-unknown.bin");
        check(Files.size(exactFile) == testCap);
        Files.delete(exactFile);

        // The guest-picker path enforces the same 1 GiB cap without reading an oversized source.
        try {
            sendInbox(0, DocumentTransfer.inboxSubdir(20L), "huge.cbz", new InputStream() {
                public int read() { throw new AssertionError("read oversized provider"); }
            }, limit + 1, () -> true);
            throw new AssertionError("oversized inbox accepted");
        } catch (DocumentTransfer.Failure expected) {
            check(!Files.exists(home.resolve("aidoku/tmp/Inbox/r0000000000000014")));
        }
        // A provider that keeps returning zero bytes is an error, not an endless loop or an empty file.
        try {
            sendInbox(0, DocumentTransfer.inboxSubdir(21L), "stuck.cbz", new InputStream() {
                public int read() { throw new AssertionError(); }
                public int read(byte[] b, int off, int len) { return 0; }
            }, -1, () -> true);
            throw new AssertionError("zero-byte reads accepted");
        } catch (DocumentTransfer.Failure expected) {
            check(!Files.exists(home.resolve("aidoku/tmp/Inbox/r0000000000000015/stuck.cbz")));
        }
        // Unknown-size inbox stream past the cap is refused and publishes nothing.
        Process endlessInbox = childWithEnv("shell-inbox", "IOSWINE_TEST_BYTE_LIMIT", Long.toString(testCap));
        try {
            DocumentTransfer.sendInboxWithLimit(endlessInbox, 2, DocumentTransfer.inboxSubdir(22L),
                    DocumentTransfer.leaf("endless.ipa"), new InputStream() {
                        public int read() { throw new AssertionError(); }
                        public int read(byte[] b, int off, int len) { return len; }
                    }, -1, () -> true, testCap);
            throw new AssertionError("endless inbox accepted");
        } catch (DocumentTransfer.Failure expected) {
            check(!Files.exists(home.resolve("feather/tmp/Inbox/r0000000000000016/endless.ipa")));
        } finally {
            endlessInbox.getOutputStream().close();
            endlessInbox.waitFor();
        }
        // Invalid request IDs never reach a helper.
        try { DocumentTransfer.inboxSubdir(0L); throw new AssertionError("zero request id"); }
        catch (DocumentTransfer.Failure expected) { check(true); }
    }

    /** G3/G7: IWC4 >64 MiB sparse streaming, 64-bit overflow rejection, and fail-fast disconnect. */
    static void largeStagedAndDisconnect() throws Exception {
        Path outboxTicket = Files.createDirectories(home.resolve("aidoku/tmp/Outbox/r0000000000000099"));
        Files.setPosixFilePermissions(home.resolve("aidoku/tmp/Outbox"), PosixFilePermissions.fromString("rwx------"));
        Files.setPosixFilePermissions(outboxTicket, PosixFilePermissions.fromString("rwx------"));
        Path sparse65 = outboxTicket.resolve("volume.cbz");
        final long size65 = 65L * 1024 * 1024;
        try (RandomAccessFile raf = new RandomAccessFile(sparse65.toFile(), "rw")) {
            raf.setLength(size65);
        }
        Files.setPosixFilePermissions(sparse65, PosixFilePermissions.fromString("r--------"));

        // Stream 65 MiB through IWC4 into a counting sink (zero RAM buffering).
        final long[] seen = {0};
        OutputStream counter = new OutputStream() {
            @Override public void write(int b) { seen[0]++; }
            @Override public void write(byte[] b, int off, int len) { seen[0] += len; }
        };
        Process p = new ProcessBuilder(helper.toString(), "shell-staged").directory(mirror.toFile()).start();
        try {
            int rc = DocumentTransfer.receiveStaged(p, 0, DocumentTransfer.BUCKET_OUTBOX,
                    "r0000000000000099", DocumentTransfer.leaf("volume.cbz"), size65, counter);
            check(rc == 'D' && seen[0] == size65);
        } finally {
            p.getOutputStream().close();
            p.waitFor();
        }

        // Mid-stream disconnect (Commit returns false after 2 chunks) aborts fast without reading all 65 MiB.
        final long[] partial = {0};
        OutputStream partialCounter = new OutputStream() {
            @Override public void write(int b) { partial[0]++; }
            @Override public void write(byte[] b, int off, int len) { partial[0] += len; }
        };
        p = new ProcessBuilder(helper.toString(), "shell-staged").directory(mirror.toFile()).start();
        try {
            final int[] checksSeen = {0};
            DocumentTransfer.receiveStaged(p, 0, DocumentTransfer.BUCKET_OUTBOX,
                    "r0000000000000099", DocumentTransfer.leaf("volume.cbz"), size65, partialCounter,
                    () -> ++checksSeen[0] <= 3);
            throw new AssertionError("disconnected receiveStaged completed");
        } catch (DocumentTransfer.Failure expected) {
            check(partial[0] < size65);
        } finally {
            p.destroy();
            p.waitFor(2, TimeUnit.SECONDS);
        }
        Files.delete(sparse65);

        // Bypass Java: raw IWC4 rejects >1 GiB and 64-bit overflow sizes immediately with 'L'.
        for (long bad : new long[]{DocumentTransfer.LIMIT + 1, (1L << 32) + 1, Long.MAX_VALUE}) {
            p = new ProcessBuilder(helper.toString(), "shell-staged").directory(mirror.toFile()).start();
            try (DataOutputStream out = new DataOutputStream(p.getOutputStream());
                 InputStream in = p.getInputStream()) {
                check(Arrays.equals(in.readNBytes(4), "IWC4".getBytes(StandardCharsets.US_ASCII)));
                out.writeByte(0);
                out.writeByte(DocumentTransfer.BUCKET_OUTBOX);
                out.writeShort(17); out.writeBytes("r0000000000000099");
                out.writeShort(10); out.writeBytes("volume.cbz");
                out.writeLong(bad);
                out.flush();
                check(in.read() == 'L');
            } finally {
                check(p.waitFor(2, TimeUnit.SECONDS) && p.exitValue() != 0);
            }
        }

        // G7: closing reply stdout while stdin remains open causes helper to exit fast (POLLERR), not stall.
        p = child();
        try {
            check(Arrays.equals(p.getInputStream().readNBytes(4), "IWC2".getBytes(StandardCharsets.US_ASCII)));
            p.getInputStream().close(); // simulate presenter disconnect while stdin is still held open
            check(p.waitFor(2, TimeUnit.SECONDS) && p.exitValue() != 0);
        } finally {
            p.getOutputStream().close();
            p.destroy();
        }

        // G7: idle peer timeout aborts cleanly without leaving a partial file.
        p = childWithEnv("shell", "IOSWINE_TEST_IO_TIMEOUT_MS", "200");
        try {
            check(Arrays.equals(p.getInputStream().readNBytes(4), "IWC2".getBytes(StandardCharsets.US_ASCII)));
            DataOutputStream out = new DataOutputStream(p.getOutputStream());
            out.writeByte(0); out.writeShort(9); out.writeBytes("stall.cbz"); out.writeShort(0); out.flush();
            check(p.getInputStream().read() == 'R');
            // Stall without sending chunks or EOF: helper must time out and exit quickly.
            check(p.waitFor(3, TimeUnit.SECONDS) && p.exitValue() != 0);
            check(!Files.exists(documents.resolve("stall.cbz")));
        } finally {
            p.getOutputStream().close();
            p.destroy();
        }
    }

    public static void main(String[] args) throws Exception {
        helper = Paths.get(args[0]).toAbsolutePath();
        mirror = Paths.get(args[1]).toAbsolutePath();
        home = mirror.resolve("ioswine/home");
        documents = Files.createDirectories(home.resolve("aidoku/Documents"));
        Files.createDirectories(home.resolve("yattee/Documents"));
        byte[] book = archive();
        check(write(0, "notes.txt", book) == 'D');
        check(write(0, "notes.txt", new byte[]{0}) == 'E' && Arrays.equals(Files.readAllBytes(documents.resolve("notes.txt")), book));
        check(!Files.exists(home.resolve("yattee/Documents").resolve(NAME)));
        check(write(1, NAME, new byte[0]) == 'D' && Files.size(home.resolve("yattee/Documents").resolve(NAME)) == 0);
        check(write(2, NAME, book) == 'H');
        boundaries(book);
        links(book);
        seriesBooks(book);
        inboxStaging(book);
        pickerEdges(book);
        largeStagedAndDisconnect();
        check(!Files.exists(documents.resolve(NAME)));
        ExecutorService workers = Executors.newFixedThreadPool(2);
        try {
            Future<Integer> a = workers.submit(() -> write(0, "race", book));
            Future<Integer> b = workers.submit(() -> write(0, "race", new byte[]{42}));
            int first = a.get(), second = b.get();
            check(first == 'D' && second == 'E' || first == 'E' && second == 'D');
            check(Arrays.equals(Files.readAllBytes(documents.resolve("race")), first == 'D' ? book : new byte[]{42}));
        } finally { workers.shutdownNow(); }
        System.out.println("document copy: " + checks + " checks passed (Java -> pipe -> unprivileged C helper)");
    }
}
