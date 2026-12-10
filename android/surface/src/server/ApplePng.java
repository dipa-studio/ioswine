package org.ioswine.surface;

import java.io.ByteArrayOutputStream;
import java.nio.charset.StandardCharsets;
import java.util.Arrays;
import java.util.zip.CRC32;
import java.util.zip.DataFormatException;
import java.util.zip.Deflater;
import java.util.zip.Inflater;

/**
 * Bundle icons for BitmapFactory. Standard PNGs pass through unchanged; Apple
 * "CgBI" PNGs (Xcode's iPhone optimization: raw deflate, BGRA, premultiplied
 * alpha) become a standard 8-bit RGBA/RGB PNG. Plain Java, host-testable.
 */
final class ApplePng {
    static final int MAX_BYTES = 256 * 1024;
    static final int MAX_SIDE = 1024;
    private static final byte[] SIGNATURE = {(byte) 0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n'};

    private ApplePng() { }

    static boolean isPng(byte[] b) {
        return b != null && b.length >= SIGNATURE.length + 12 &&
                Arrays.equals(Arrays.copyOf(b, SIGNATURE.length), SIGNATURE);
    }

    /** A PNG Android can decode, or null when the input is not a complete PNG this can handle. */
    static byte[] normalize(byte[] png) {
        if (png == null || png.length > MAX_BYTES || !isPng(png)) return null;
        boolean cgbi = false;
        byte[] ihdr = null;
        ByteArrayOutputStream idat = new ByteArrayOutputStream();
        int pos = SIGNATURE.length;
        while (true) {
            if (pos > png.length - 12) return null; // no IEND: truncated
            int len = readInt(png, pos);
            if (len < 0 || len > png.length - pos - 12) return null;
            String type = new String(png, pos + 4, 4, StandardCharsets.US_ASCII);
            int data = pos + 8;
            if (type.equals("CgBI")) {
                cgbi = true;
            } else if (type.equals("IHDR")) {
                if (len != 13 || ihdr != null) return null;
                ihdr = Arrays.copyOfRange(png, data, data + len);
            } else if (type.equals("IDAT")) {
                idat.write(png, data, len);
            } else if (type.equals("IEND")) {
                break;
            }
            pos = data + len + 4;
        }
        if (ihdr == null) return null;
        return cgbi ? unfry(ihdr, idat.toByteArray()) : png;
    }

    private static byte[] unfry(byte[] ihdr, byte[] idat) {
        int w = readInt(ihdr, 0), h = readInt(ihdr, 4);
        int depth = ihdr[8] & 0xff, color = ihdr[9] & 0xff, interlace = ihdr[12] & 0xff;
        if (w <= 0 || h <= 0 || w > MAX_SIDE || h > MAX_SIDE || depth != 8 || interlace != 0 ||
                (color != 6 && color != 2)) return null;
        int bpp = color == 6 ? 4 : 3, stride = w * bpp;
        byte[] raw = inflate(idat, h * (stride + 1), true);
        if (raw == null) raw = inflate(idat, h * (stride + 1), false); // some tools keep the zlib header
        if (raw == null) return null;

        byte[] px = new byte[h * stride];
        for (int y = 0; y < h; y++) {
            int filter = raw[y * (stride + 1)] & 0xff, src = y * (stride + 1) + 1, dst = y * stride;
            if (filter > 4) return null;
            for (int x = 0; x < stride; x++) {
                int a = x >= bpp ? px[dst + x - bpp] & 0xff : 0;
                int b = y > 0 ? px[dst - stride + x] & 0xff : 0;
                int c = x >= bpp && y > 0 ? px[dst - stride + x - bpp] & 0xff : 0;
                int v = raw[src + x] & 0xff;
                switch (filter) {
                    case 1: v += a; break;
                    case 2: v += b; break;
                    case 3: v += (a + b) >>> 1; break;
                    case 4: v += paeth(a, b, c); break;
                    default: break;
                }
                px[dst + x] = (byte) v;
            }
        }
        for (int i = 0; i < px.length; i += bpp) {
            byte blue = px[i];
            px[i] = px[i + 2];
            px[i + 2] = blue;
            if (bpp == 4) {
                int alpha = px[i + 3] & 0xff;
                if (alpha != 0 && alpha != 255) {
                    for (int k = 0; k < 3; k++) {
                        px[i + k] = (byte) Math.min(255, ((px[i + k] & 0xff) * 255 + alpha / 2) / alpha);
                    }
                }
            }
        }

        byte[] rows = new byte[h * (stride + 1)]; // filter 0 (None) on every row
        for (int y = 0; y < h; y++) System.arraycopy(px, y * stride, rows, y * (stride + 1) + 1, stride);
        Deflater deflater = new Deflater(Deflater.BEST_COMPRESSION);
        ByteArrayOutputStream z = new ByteArrayOutputStream(rows.length / 2 + 64);
        try {
            deflater.setInput(rows);
            deflater.finish();
            byte[] chunk = new byte[16384];
            while (!deflater.finished()) z.write(chunk, 0, deflater.deflate(chunk));
        } finally {
            deflater.end();
        }

        ByteArrayOutputStream out = new ByteArrayOutputStream(z.size() + 64);
        out.write(SIGNATURE, 0, SIGNATURE.length);
        chunk(out, "IHDR", ihdr);
        chunk(out, "IDAT", z.toByteArray());
        chunk(out, "IEND", new byte[0]);
        return out.toByteArray();
    }

    private static byte[] inflate(byte[] data, int size, boolean raw) {
        Inflater inflater = new Inflater(raw);
        try {
            inflater.setInput(data);
            byte[] out = new byte[size];
            int n = 0;
            while (n < size) {
                int got = inflater.inflate(out, n, size - n);
                if (got == 0 && (inflater.finished() || inflater.needsInput() || inflater.needsDictionary())) break;
                n += got;
            }
            return n == size ? out : null;
        } catch (DataFormatException e) {
            return null;
        } finally {
            inflater.end();
        }
    }

    private static int paeth(int a, int b, int c) {
        int p = a + b - c, pa = Math.abs(p - a), pb = Math.abs(p - b), pc = Math.abs(p - c);
        return pa <= pb && pa <= pc ? a : pb <= pc ? b : c;
    }

    private static int readInt(byte[] b, int at) {
        return (b[at] & 0xff) << 24 | (b[at + 1] & 0xff) << 16 | (b[at + 2] & 0xff) << 8 | (b[at + 3] & 0xff);
    }

    private static void writeInt(ByteArrayOutputStream out, int v) {
        out.write(v >>> 24);
        out.write(v >>> 16);
        out.write(v >>> 8);
        out.write(v);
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
}
