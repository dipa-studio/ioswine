package org.ioswine.surface;

import java.awt.image.BufferedImage;
import java.io.ByteArrayInputStream;
import java.io.ByteArrayOutputStream;
import java.io.File;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.util.Arrays;
import java.util.zip.CRC32;
import java.util.zip.Deflater;

import javax.imageio.ImageIO;

/**
 * ApplePng (CgBI un-frying) and AppIcons bundle-name rules on the host JDK.
 * Optional real bundles: APP_ICON_BUNDLES=<dir with Payload/*.app trees or *.app dirs>.
 * Run: android/surface/tests/host/test_app_icons.sh
 */
public final class AppIconsTest {
    private static int checks;

    private static void check(boolean ok, String what) {
        checks++;
        if (!ok) throw new AssertionError(what);
    }

    public static void main(String[] args) throws Exception {
        bundleNames();
        passthrough();
        cgbi(6);
        cgbi(2);
        rejects();
        int real = realBundles(args.length > 0 ? args[0] : System.getenv("APP_ICON_BUNDLES"));
        System.out.println("AppIconsTest: " + checks + " checks, 0 failures (" + real + " real bundle icons)");
    }

    private static void bundleNames() {
        for (String ok : new String[]{"Aidoku.app", "ChatGPT.app", "Claude.app", "OpenCode.app", "my_app-2.0.app"}) {
            check(AppIcons.validBundle(ok), "accepts " + ok);
        }
        char[] longest = new char[128];
        Arrays.fill(longest, 'a');
        "x.app".getChars(0, 5, longest, 123);
        check(AppIcons.validBundle(new String(longest)), "accepts 128 bytes");
        for (String bad : new String[]{null, "", ".app", "../etc", "a/b.app", ";id;.app", "../x.app", "a..b.app",
                ".hidden.app", "-rf.app", "A pp.app", "App", "x'y.app", "$(id).app", "\u00e9.app", new String(longest) + "a"}) {
            check(!AppIcons.validBundle(bad), "rejects " + bad);
        }
    }

    private static byte[] encode(BufferedImage img) throws Exception {
        ByteArrayOutputStream out = new ByteArrayOutputStream();
        check(ImageIO.write(img, "png", out), "ImageIO png writer");
        return out.toByteArray();
    }

    private static void passthrough() throws Exception {
        BufferedImage img = new BufferedImage(7, 5, BufferedImage.TYPE_INT_ARGB);
        img.setRGB(3, 2, 0x80FF0000);
        byte[] png = encode(img);
        check(ApplePng.normalize(png) == png, "standard PNG passes through untouched");
    }

    /** A synthetic CgBI PNG: premultiplied BGR(A), every filter type, raw deflate, split IDAT. */
    private static void cgbi(int color) throws Exception {
        int w = 9, h = 10, bpp = color == 6 ? 4 : 3, stride = w * bpp;
        int[] argb = new int[w * h];
        for (int y = 0; y < h; y++) {
            for (int x = 0; x < w; x++) {
                int a = color == 2 ? 255 : (x == 0 ? 0 : x == 1 ? 128 : x == 2 ? 200 : 255);
                argb[y * w + x] = a << 24 | (x * 29 + y * 7) % 256 << 16 | (y * 23 + 40) % 256 << 8 | (x * y * 11 + 5) % 256;
            }
        }
        byte[] px = new byte[h * stride];
        for (int i = 0; i < argb.length; i++) {
            int a = argb[i] >>> 24, r = argb[i] >> 16 & 0xff, g = argb[i] >> 8 & 0xff, b = argb[i] & 0xff;
            int o = i * bpp;
            px[o] = (byte) (b * a / 255); // BGR order, premultiplied
            px[o + 1] = (byte) (g * a / 255);
            px[o + 2] = (byte) (r * a / 255);
            if (bpp == 4) px[o + 3] = (byte) a;
        }
        byte[] raw = new byte[h * (stride + 1)];
        for (int y = 0; y < h; y++) {
            int f = y % 5;
            raw[y * (stride + 1)] = (byte) f;
            for (int x = 0; x < stride; x++) {
                int cur = px[y * stride + x] & 0xff;
                int a = x >= bpp ? px[y * stride + x - bpp] & 0xff : 0;
                int b = y > 0 ? px[(y - 1) * stride + x] & 0xff : 0;
                int c = x >= bpp && y > 0 ? px[(y - 1) * stride + x - bpp] & 0xff : 0;
                int pred = f == 0 ? 0 : f == 1 ? a : f == 2 ? b : f == 3 ? (a + b) >>> 1 : paeth(a, b, c);
                raw[y * (stride + 1) + 1 + x] = (byte) (cur - pred);
            }
        }
        Deflater d = new Deflater(Deflater.DEFAULT_COMPRESSION, true);
        d.setInput(raw);
        d.finish();
        ByteArrayOutputStream z = new ByteArrayOutputStream();
        byte[] buf = new byte[256];
        while (!d.finished()) z.write(buf, 0, d.deflate(buf));
        d.end();
        byte[] zd = z.toByteArray();
        byte[] ihdr = {0, 0, 0, (byte) w, 0, 0, 0, (byte) h, 8, (byte) color, 0, 0, 0};
        ByteArrayOutputStream png = new ByteArrayOutputStream();
        png.write(new byte[]{(byte) 0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n'});
        chunk(png, "CgBI", new byte[]{0x50, 0, 0x20, 2});
        chunk(png, "IHDR", ihdr);
        chunk(png, "iDOT", new byte[28]);
        chunk(png, "IDAT", Arrays.copyOfRange(zd, 0, zd.length / 2));
        chunk(png, "IDAT", Arrays.copyOfRange(zd, zd.length / 2, zd.length));
        chunk(png, "IEND", new byte[0]);
        byte[] fixed = ApplePng.normalize(png.toByteArray());
        check(fixed != null, "CgBI color " + color + " un-fried");
        checkChunks(fixed);
        check(!new String(fixed, StandardCharsets.ISO_8859_1).contains("CgBI"), "no CgBI chunk left");
        BufferedImage img = ImageIO.read(new ByteArrayInputStream(fixed));
        check(img != null && img.getWidth() == w && img.getHeight() == h, "standard decoder reads it");
        for (int y = 0; y < h; y++) {
            for (int x = 0; x < w; x++) {
                int want = argb[y * w + x], got = img.getRGB(x, y);
                int a = want >>> 24;
                check(got >>> 24 == a, "alpha at " + x + "," + y);
                if (a == 0) continue;
                int tolerance = a == 255 ? 0 : 255 / a + 1; // premultiplication lost precision
                for (int s = 0; s <= 16; s += 8) {
                    int dw = want >> s & 0xff, dg = got >> s & 0xff;
                    check(Math.abs(dw - dg) <= tolerance,
                            String.format("pixel %d,%d channel %d: want %02x got %02x", x, y, s, dw, dg));
                }
            }
        }
    }

    private static void rejects() throws Exception {
        check(ApplePng.normalize(null) == null, "null");
        check(ApplePng.normalize(new byte[40]) == null, "not a PNG");
        BufferedImage img = new BufferedImage(4, 4, BufferedImage.TYPE_INT_RGB);
        byte[] png = encode(img);
        check(ApplePng.normalize(Arrays.copyOf(png, png.length - 6)) == null, "truncated (no IEND)");
        check(ApplePng.normalize(Arrays.copyOf(png, ApplePng.MAX_BYTES + 1)) == null, "over 256 KiB");
        byte[] bad = png.clone();
        bad[11] = 0x7f; // IHDR length
        check(ApplePng.normalize(bad) == null, "chunk length past the end");
        ByteArrayOutputStream p = new ByteArrayOutputStream();
        p.write(Arrays.copyOf(png, 8));
        chunk(p, "CgBI", new byte[4]);
        chunk(p, "IHDR", new byte[]{0, 0, 0, 4, 0, 0, 0, 4, 16, 6, 0, 0, 0});
        chunk(p, "IDAT", new byte[]{3, 0});
        chunk(p, "IEND", new byte[0]);
        check(ApplePng.normalize(p.toByteArray()) == null, "16-bit CgBI is not supported");
        p.reset();
        p.write(Arrays.copyOf(png, 8));
        chunk(p, "CgBI", new byte[4]);
        chunk(p, "IHDR", new byte[]{0, 0, 0, 4, 0, 0, 0, 4, 8, 6, 0, 0, 0});
        chunk(p, "IDAT", new byte[]{1, 2, 3, 4});
        chunk(p, "IEND", new byte[0]);
        check(ApplePng.normalize(p.toByteArray()) == null, "corrupt deflate");
    }

    /** Every PNG icon in local bundles decodes after normalize; CgBI ones keep their colors. */
    private static int realBundles(String root) throws Exception {
        if (root == null || !new File(root).isDirectory()) return 0;
        int n = 0;
        for (File app : findApps(new File(root), 0)) {
            // Telegram ships notification and camera glyphs containing "Icon";
            // YouTube's home icon doesn't contain that word at all.
            File[] files = app.listFiles((dir, name) -> name.endsWith("60x60@3x.png") ||
                    name.endsWith("60x60@2x.png") || name.endsWith("76x76@2x~ipad.png"));
            if (files == null) continue;
            int[] reference = null, unfried = null;
            for (File f : files) {
                byte[] in = Files.readAllBytes(f.toPath());
                if (in.length > ApplePng.MAX_BYTES) continue;
                boolean fried = in.length > 16 && new String(in, 12, 4, StandardCharsets.US_ASCII).equals("CgBI");
                byte[] out = ApplePng.normalize(in);
                check(out != null, f + " normalizes");
                checkChunks(out);
                BufferedImage img = ImageIO.read(new ByteArrayInputStream(out));
                check(img != null && img.getWidth() >= 40 && img.getWidth() == img.getHeight(), f + " decodes");
                if (!fried) check(out == in, f + " passes through");
                int[] avg = average(img);
                if (fried) unfried = avg; else reference = avg;
                System.out.println("  " + app.getName() + "/" + f.getName() + (fried ? " CgBI -> " : " png ")
                        + img.getWidth() + "px avg " + Arrays.toString(avg));
                n++;
            }
            if (reference != null && unfried != null) { // same artwork at two sizes: a channel swap would show
                for (int c = 0; c < 3; c++) check(Math.abs(reference[c] - unfried[c]) <= 24, app + " CgBI colors match");
            }
        }
        return n;
    }

    /** <root>/<name>.app or, as in vendor-local, <root>/<pkg>/x/Payload/<name>.app. */
    private static java.util.List<File> findApps(File dir, int depth) {
        java.util.List<File> apps = new java.util.ArrayList<>();
        File[] kids = dir.listFiles();
        if (kids == null) return apps;
        Arrays.sort(kids);
        for (File k : kids) {
            if (!k.isDirectory()) continue;
            if (k.getName().endsWith(".app")) apps.add(k);
            else if (depth < 3) apps.addAll(findApps(k, depth + 1));
        }
        return apps;
    }

    private static int[] average(BufferedImage img) {
        long[] sum = new long[3];
        long count = 0;
        for (int y = 0; y < img.getHeight(); y++) {
            for (int x = 0; x < img.getWidth(); x++) {
                int p = img.getRGB(x, y);
                if (p >>> 24 < 128) continue;
                sum[0] += p >> 16 & 0xff;
                sum[1] += p >> 8 & 0xff;
                sum[2] += p & 0xff;
                count++;
            }
        }
        return count == 0 ? new int[3] : new int[]{(int) (sum[0] / count), (int) (sum[1] / count), (int) (sum[2] / count)};
    }

    private static void checkChunks(byte[] png) {
        int pos = 8;
        String last = "";
        while (pos + 12 <= png.length) {
            int len = readInt(png, pos);
            CRC32 crc = new CRC32();
            crc.update(png, pos + 4, len + 4);
            check((int) crc.getValue() == readInt(png, pos + 8 + len), "CRC of chunk at " + pos);
            last = new String(png, pos + 4, 4, StandardCharsets.US_ASCII);
            pos += 12 + len;
        }
        check(pos == png.length && last.equals("IEND"), "chunks end with IEND");
    }

    private static int paeth(int a, int b, int c) {
        int p = a + b - c, pa = Math.abs(p - a), pb = Math.abs(p - b), pc = Math.abs(p - c);
        return pa <= pb && pa <= pc ? a : pb <= pc ? b : c;
    }

    private static int readInt(byte[] b, int at) {
        return (b[at] & 0xff) << 24 | (b[at + 1] & 0xff) << 16 | (b[at + 2] & 0xff) << 8 | (b[at + 3] & 0xff);
    }

    private static void chunk(ByteArrayOutputStream out, String type, byte[] data) {
        byte[] t = type.getBytes(StandardCharsets.US_ASCII);
        CRC32 crc = new CRC32();
        crc.update(t);
        crc.update(data);
        writeInt(out, data.length);
        out.write(t, 0, 4);
        out.write(data, 0, data.length);
        writeInt(out, (int) crc.getValue());
    }

    private static void writeInt(ByteArrayOutputStream out, int v) {
        out.write(v >>> 24);
        out.write(v >>> 16);
        out.write(v >>> 8);
        out.write(v);
    }
}
