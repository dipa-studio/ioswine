package org.ioswine.tests.surface;

import java.io.File;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.HashSet;
import java.util.List;
import java.util.Set;

/** Host-only regression suite for TabBarRequestGate and gutter layout math. */
public final class TabBarRequestGateTest {
    private static void check(boolean ok, String msg) {
        if (!ok) throw new AssertionError(msg);
    }

    private static final class FakeImage {
        final String name;
        final int reqSeq;
        final boolean validMark;
        final String content;

        FakeImage(String name, int reqSeq, boolean validMark, String content) {
            this.name = name;
            this.reqSeq = reqSeq;
            this.validMark = validMark;
            this.content = content;
        }
    }

    private static void testGutterGeometryAndColors() {
        check(TabBarRequestGate.REQ_BAND_H == 3, "request band height");
        check(TabBarRequestGate.REQ_SAMPLE_Y == 1, "request sample row centered in 0..2");
        check(TabBarRequestGate.REQ_SAMPLE_Y > 0 && TabBarRequestGate.REQ_SAMPLE_Y < TabBarRequestGate.REQ_BAND_H - 1,
            "request sample row has 1px margin above and below");
        check(TabBarRequestGate.MARK_SAMPLE_Y >= TabBarRequestGate.REQ_BAND_H + 2
            && TabBarRequestGate.MARK_SAMPLE_Y <= TabBarRequestGate.GUTTER - 3,
            "watermark sample row has >=2px vertical margin");
        check(TabBarRequestGate.cellLeft(0) == 0, "first cell starts at 0");
        check(TabBarRequestGate.cellRight(TabBarRequestGate.CELLS - 1) == TabBarRequestGate.W,
            "last cell ends at W");
        for (int i = 0; i < TabBarRequestGate.CELLS; ++i) {
            int left = TabBarRequestGate.cellLeft(i);
            int right = TabBarRequestGate.cellRight(i);
            int sample = TabBarRequestGate.cellSampleX(i);
            check(sample - left >= 5 && (right - 1) - sample >= 5,
                "cell " + i + " horizontal margin");
            if (i + 1 < TabBarRequestGate.CELLS) {
                check(right == TabBarRequestGate.cellLeft(i + 1), "contiguous cells");
            }
        }
        Set<Integer> colors = new HashSet<>();
        colors.add(0xff000000);
        colors.add(TabBarRequestGate.cellColor(0, 0));
        colors.add(TabBarRequestGate.cellColor(1, 0));
        for (int seq = 0; seq <= TabBarRequestGate.LIMIT; ++seq) {
            check(colors.add(TabBarRequestGate.requestColor(seq)), "distinct requestColor " + seq);
        }
        check(TabBarRequestGate.retryTickColor(1) != TabBarRequestGate.retryTickColor(2),
            "distinct retry tick colors");
    }

    private static void testStaticFrameBeforeRequestAndTapAndRetries(File stage) throws Exception {
        List<String> closed = new ArrayList<>();
        List<String> posts = new ArrayList<>();
        List<String> receipts = new ArrayList<>();

        // Simulated static compositor state: guest content stays fixed until updated.
        final String[] currentGuest = new String[]{"black"};
        final int[] currentGutterSeq = new int[]{0};

        TabBarRequestGate<FakeImage> gate = new TabBarRequestGate<>(
            stage,
            TabBarRequestGate.LIMIT,
            250L,
            img -> closed.add(img.name),
            (seq, attempt) -> {
                posts.add(seq + "@" + attempt);
                currentGutterSeq[0] = seq;
            },
            (img, seq, stamp) -> {
                if (!img.validMark || img.reqSeq != seq) return false;
                receipts.add(seq + ":" + stamp + ":" + img.content);
                return true;
            }
        );

        // 1. Startup black + static Feather frame 1 arrive BEFORE request-1 exists.
        //    Both must be drained and released immediately so ImageReader never stalls.
        gate.onImage(new FakeImage("startup-black", 0, true, "black"), 100L, 10L);
        currentGuest[0] = "feather-sources-static";
        gate.onImage(new FakeImage("pre-req-sources", 0, true, currentGuest[0]), 200L, 20L);
        check(receipts.isEmpty(), "no capture before request-1");
        check(posts.isEmpty(), "no gutter post before request-1");
        check(closed.equals(Arrays.asList("startup-black", "pre-req-sources")),
            "pre-request images drained and closed");

        // 2. Guest is now completely IDLE (zero more guest draws). Host creates request-1.
        //    Missed FileObserver is recovered by poll -> onImage(null, 0, nowMs).
        check(new File(stage, "request-1").mkdir(), "mkdir request-1");
        gate.onImage(null, 0L, 1000L);
        check(posts.equals(Arrays.asList("1@0")), "request-1 posts gutter 1@0");
        check(gate.waitingMs(1100L) == 100L, "waitingMs tracks wait duration");

        // Poll at +50ms and +200ms must NOT spam postGutter.
        gate.onImage(null, 0L, 1050L);
        gate.onImage(null, 0L, 1200L);
        check(posts.equals(Arrays.asList("1@0")), "no premature gutter retry");

        // Simulate dropped first gutter composition: at +250ms, gate retries 1@1.
        gate.onImage(null, 0L, 1250L);
        check(posts.equals(Arrays.asList("1@0", "1@1")), "bounded gutter retry at +250ms");

        // SurfaceFlinger now composites gutter=1 with the still-static Feather frame 1.
        gate.onImage(new FakeImage("sf-static-1", currentGutterSeq[0], true, currentGuest[0]), 1266L, 1266L);
        check(receipts.equals(Arrays.asList("1:1266:feather-sources-static")),
            "static frame captured for request-1");
        check(gate.next() == 2 && gate.waitingMs(1500L) == 0L, "advanced to seq 2");

        // 3. Second request while STILL static (zero new guest frames).
        check(new File(stage, "request-2").mkdir(), "mkdir request-2");
        gate.onImage(null, 0L, 1500L);
        check(posts.equals(Arrays.asList("1@0", "1@1", "2@0")), "request-2 posts gutter 2@0");

        // Stale / regressed / wrong-gutter / wrong-watermark images must ALL be rejected and closed.
        gate.onImage(new FakeImage("stale-gutter-1", 1, true, currentGuest[0]), 1510L, 1510L);
        gate.onImage(new FakeImage("bad-watermark", 2, false, currentGuest[0]), 1512L, 1512L);
        gate.onImage(new FakeImage("equal-stamp", 2, true, currentGuest[0]), 1266L, 1514L);
        gate.onImage(new FakeImage("regressed-stamp", 2, true, currentGuest[0]), 1200L, 1515L);
        gate.onImage(new FakeImage("zero-stamp", 2, true, currentGuest[0]), 0L, 1516L);
        check(receipts.size() == 1, "all stale/invalid candidates rejected");
        check(gate.rejectedNonMatch() == 2 && gate.rejectedStaleStamp() == 3,
            "rejection counters recorded");

        // Fresh composition while static succeeds with strictly newer timestamp.
        gate.onImage(new FakeImage("sf-static-2", currentGutterSeq[0], true, currentGuest[0]), 1520L, 1520L);
        check(receipts.equals(Arrays.asList("1:1266:feather-sources-static", "2:1520:feather-sources-static")),
            "second static capture succeeded with newer timestamp");

        // 4. Tap occurs! A stale pre-tap frame with gutter=2 arrives right after request-3
        //    appeared on disk (before FileObserver ran). Gate MUST NOT publish the pre-tap frame;
        //    it must arm gutter=3 immediately and wait for the post-request composition.
        check(new File(stage, "request-3").mkdir(), "mkdir request-3");
        gate.onImage(new FakeImage("pre-tap-sources", 2, true, "feather-sources-static"), 1800L, 1800L);
        check(receipts.size() == 2, "pre-tap frame rejected before postGutter(3)");
        check(posts.get(posts.size() - 1).equals("3@0"), "onImage armed gutter 3@0 immediately");

        // Guest renders new Library frame after tap; SF composites gutter=3 + Library.
        currentGuest[0] = "feather-library";
        gate.onImage(new FakeImage("post-tap-library", currentGutterSeq[0], true, currentGuest[0]), 1850L, 1850L);
        check(receipts.get(2).equals("3:1850:feather-library"), "post-tap Library captured");

        // 5. Pre-existing next request: request-4 and request-5 exist simultaneously.
        //    Completing request-4 immediately arms gutter 5@0 without waiting for FileObserver.
        check(new File(stage, "request-4").mkdir(), "mkdir request-4");
        check(new File(stage, "request-5").mkdir(), "mkdir request-5");
        gate.onImage(null, 0L, 2000L);
        check(posts.get(posts.size() - 1).equals("4@0"), "armed 4@0");
        gate.onImage(new FakeImage("sf-4", currentGutterSeq[0], true, currentGuest[0]), 2016L, 2016L);
        check(receipts.get(3).equals("4:2016:feather-library"), "captured 4");
        check(posts.get(posts.size() - 1).equals("5@0"), "immediately armed pre-existing request-5");
        gate.onImage(new FakeImage("sf-5", currentGutterSeq[0], true, currentGuest[0]), 2032L, 2032L);
        check(receipts.get(4).equals("5:2032:feather-library"), "captured 5");

        // 6. Drive through LIMIT=24 on a frozen screen (VideoProbe compatibility) and verify
        //    request-25 is ignored while images still drain and close cleanly.
        long ts = 2100L;
        for (int seq = 6; seq <= TabBarRequestGate.LIMIT; ++seq) {
            check(new File(stage, "request-" + seq).mkdir(), "mkdir request-" + seq);
            gate.onImage(null, 0L, ts);
            ts += 16L;
            gate.onImage(new FakeImage("sf-" + seq, currentGutterSeq[0], true, currentGuest[0]), ts, ts);
            ts += 100L;
        }
        check(receipts.size() == TabBarRequestGate.LIMIT, "all 24 captures published");
        check(gate.next() == TabBarRequestGate.LIMIT + 1, "next past LIMIT");

        int postsAtLimit = posts.size();
        check(new File(stage, "request-25").mkdir(), "mkdir request-25");
        gate.onImage(null, 0L, ts);
        gate.onImage(new FakeImage("post-limit", 24, true, currentGuest[0]), ts + 16L, ts + 16L);
        check(posts.size() == postsAtLimit, "no gutter posts past LIMIT");
        check(receipts.size() == TabBarRequestGate.LIMIT, "no captures past LIMIT");
        check(closed.get(closed.size() - 1).equals("post-limit"), "post-limit image still closed");

        gate.close();
        gate.onImage(new FakeImage("after-close", 24, true, currentGuest[0]), ts + 32L, ts + 32L);
        check(closed.get(closed.size() - 1).equals("after-close"), "after-close image still closed");
        check(closed.size() == gate.framesSeen(), "every single acquired image was released");
    }

    private static void testReleaseOnWriterException(File stage) throws Exception {
        File sub = new File(stage, "ex");
        check(sub.mkdir() && new File(sub, "request-1").mkdir(), "setup exception stage");
        List<String> closed = new ArrayList<>();
        TabBarRequestGate<FakeImage> gate = new TabBarRequestGate<>(
            sub, 4, 250L,
            img -> closed.add(img.name),
            (seq, attempt) -> {},
            (img, seq, stamp) -> { throw new IllegalStateException("unowned"); }
        );
        gate.onImage(null, 0L, 100L);
        boolean threw = false;
        try {
            gate.onImage(new FakeImage("boom", 1, true, "x"), 110L, 110L);
        } catch (IllegalStateException expected) {
            threw = true;
        }
        check(threw, "writer exception propagated");
        check(closed.equals(Arrays.asList("boom")), "image released even when writer throws");
    }

    public static void main(String[] args) throws Exception {
        testGutterGeometryAndColors();
        testStaticFrameBeforeRequestAndTapAndRetries(new File(args[0]));
        testReleaseOnWriterException(new File(args[0]));
        System.out.println("PASS TabBarRequestGateTest");
    }
}
