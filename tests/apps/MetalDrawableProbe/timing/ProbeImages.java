package org.ioswine.tests.surface;

import android.graphics.Bitmap;
import android.graphics.Color;
import android.graphics.PixelFormat;
import android.hardware.display.VirtualDisplay;
import android.media.Image;
import android.media.ImageReader;
import android.os.Process;
import android.view.Display;
import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.nio.ByteBuffer;

/** Consumer for the test harness's own, nonmirrored, undecorated VirtualDisplay.
 * Pass the reader that was used to create that display. There is deliberately
 * no API to capture an existing display, or take a device-wide screenshot. */
public final class ProbeImages {
    private final ImageReader reader;
    private final File out;
    private int count, lastSeq;

    public ProbeImages(VirtualDisplay owned, ImageReader reader, File stage) throws IOException {
        Display d = owned.getDisplay();
        out = stage.getCanonicalFile();
        if (Process.myUid() != 2000 || !out.isDirectory() || !"/data/local/tmp/ioswine".equals(out.getParent())
                || d.getDisplayId() == Display.DEFAULT_DISPLAY || (d.getFlags() & Display.FLAG_PRIVATE) == 0
                || !d.getName().equals("ioswine-private-" + Process.myPid()) || owned.getSurface() != reader.getSurface())
            throw new IllegalArgumentException("Not our private test display / consumer");
        this.reader = reader;
    }

    private static int argb(ByteBuffer pixels, int i) {
        return Color.argb(pixels.get(i+3)&255, pixels.get(i)&255, pixels.get(i+1)&255, pixels.get(i+2)&255);
    }

    /** Call only for a separate visual run; PNG encoding is outside the timed run.
     * Returns true after three identifiable images. Caller owns timeout/cleanup. */
    public boolean onImage() throws IOException {
        try (Image image = reader.acquireLatestImage()) {
            if (count == 3 || image == null) return count == 3;
            if (image.getFormat() != PixelFormat.RGBA_8888 || image.getPlanes().length != 1) return false;
            int w = image.getWidth(), h = image.getHeight();
            if (w < 240 || w >= h || h > 3200 || w > 1440) return false;
            Image.Plane p = image.getPlanes()[0];
            ByteBuffer data = p.getBuffer();
            int row = p.getRowStride(), base = data.position(), word = 0;
            if (p.getPixelStride() != 4 || row < 4*w || (long)(h-1)*row + 4*w > data.remaining()) return false;
            for (int bit = 0; bit < 20; bit++) {
                int x = (int)((.12+.04*bit)*w), y = (int)(.743*h);
                int c = argb(data, base + y*row + 4*x);
                boolean black = Color.red(c)<40 && Color.green(c)<40 && Color.blue(c)<40;
                boolean white = Color.red(c)>215 && Color.green(c)>215 && Color.blue(c)>215;
                if (!black && !white) return false;
                word = (word << 1) | (black ? 1 : 0);
            }
            if ((word >> 18) != 2 || (word & 3) != 1) return false;
            int seq = (word >> 2) & 0xffff;
            int phase = (seq-lastSeq) & 63;
            if (seq <= lastSeq || (count > 0 && (phase < 8 || phase > 56))) return false;
            int[] rgba = new int[w*h];
            for (int y = 0; y < h; y++)
                for (int x = 0; x < w; x++) rgba[y*w+x] = argb(data, base + y*row + 4*x);
            Bitmap bitmap = Bitmap.createBitmap(rgba, w, h, Bitmap.Config.ARGB_8888);
            File file = new File(out, "classic-" + (count+1) + ".png");
            if (!file.createNewFile()) throw new IOException("Reused capture path");
            try (FileOutputStream stream = new FileOutputStream(file)) {
                if (!bitmap.compress(Bitmap.CompressFormat.PNG, 100, stream)) throw new IOException("PNG encode failed");
            } finally { bitmap.recycle(); }
            System.out.println("private image=" + file.getName() + " content=" + seq);
            lastSeq = seq;
            return ++count == 3;
        }
    }
}
