package org.ioswine.tests.surface;

import java.io.File;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.List;

/** Host-only callback order regression. Strings stand in for acquired images. */
public final class RequestedImageTest {
    private static void check(boolean ok) { if (!ok) throw new AssertionError(); }

    public static void main(String[] args) throws Exception {
        File stage = new File(args[0]);
        List<String> closed = new ArrayList<>(), receipts = new ArrayList<>();
        RequestedImage<String> images = new RequestedImage<>(stage, true, closed::add, (image, seq, stamp) -> {
            if (image.equals("unowned")) return false;
            receipts.add(seq+":"+stamp+":"+image);
            return true;
        });
        check(new File(stage,"request-1").mkdir());
        images.update("blank", 100);
        // A later compositor frame arrives when there is NO request. The
        // display stops changing and there will be no further image callback.
        images.update("transient", 130);
        images.update("static-home", 150);
        check(closed.equals(Arrays.asList("blank","transient")));
        check(new File(stage,"request-2").mkdir());
        images.update(null, 0);  // FileObserver, not an ImageReader notification
        check(receipts.equals(Arrays.asList("1:100:blank","2:150:static-home")));
        check(new File(stage,"request-3").mkdir());
        images.update(null, 0);
        images.update("same-stamp", 150);
        images.update("regressed", 140);
        images.update("unowned", 190);
        check(receipts.size()==2);
        images.update("settings", 200);
        check(receipts.get(2).equals("3:200:settings"));
        images.update("held", 250);
        check(new File(stage,"granted-once").mkdir());
        images.update(null, 0);
        check(new File(stage,"request-4").mkdir());
        images.update("during-timing", 300);
        images.close();
        check(receipts.size()==3);
        check(closed.equals(Arrays.asList("blank","transient","static-home","same-stamp","regressed","unowned",
                                          "settings","held","during-timing")));
    }
}
