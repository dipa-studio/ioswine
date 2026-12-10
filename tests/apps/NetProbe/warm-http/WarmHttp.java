import java.io.*;
import java.net.*;
import java.nio.charset.StandardCharsets;
import java.util.*;
import java.util.concurrent.TimeUnit;

/** Platform HttpURLConnection client and a loopback-only HTTP/1.1 fixture. */
public final class WarmHttp {
    static final int BLOCK = 15; // 4 open/warmup + 10 measured + 1 explicitly closed response
    static final String[] ARMS = {"n1", "g1", "g2", "n2"};

    static void require(boolean condition, String reason) throws IOException {
        if (!condition) throw new IOException(reason);
    }

    static String body(String tag, String arm, int seq) {
        return "warm-http " + tag + " " + arm + " " + seq + "\n";
    }

    // Keep arrival order across accepted sockets, even if an old socket remains open.
    static final List<String> receipts = new ArrayList<>();
    static int arrival;

    static synchronized void receipt(String tag, String arm, int seq, int id, int ordinal, int total) throws IOException {
        require(arrival < ARMS.length * total && arm.equals(ARMS[arrival / total]) && seq == arrival % total,
                "extra, missing or reordered GET at " + arm + "/" + seq);
        arrival++;
        receipts.add("WH GET " + tag + " " + arm + " " + seq + " " + id + " " + ordinal);
    }

    static synchronized void flushReceipts() {
        for (String line : receipts) System.out.println(line);
        receipts.clear();
    }

    static void serveConnection(Socket s, String tag, int id, Set<String> finished, boolean blocks) throws IOException {
        int total = blocks ? 10 * BLOCK : 105;
        int ordinal = 0, last = -1;
        String end = "io-error", arm = "none";
        boolean armComplete = false;
        long lastRequest = System.nanoTime();
        try (Socket conn = s) {
            conn.setTcpNoDelay(true);
            conn.setSoTimeout(30000);
            BufferedReader in = new BufferedReader(new InputStreamReader(conn.getInputStream(), StandardCharsets.US_ASCII));
            OutputStream out = conn.getOutputStream();
            while (true) {
                String request;
                try { request = in.readLine(); }
                catch (SocketException e) { end = "between-requests:" + e.getMessage(); return; }
                if (request == null) { end = "peer-eof"; return; }
                lastRequest = System.nanoTime();
                String prefix = "GET /warm/" + tag + "/";
                require(request.startsWith(prefix) && request.endsWith(" HTTP/1.1"), "unexpected HTTP request");
                String[] path = request.substring(prefix.length(), request.length() - 9).split("/", -1);
                require(path.length == 2 && Arrays.asList(ARMS).contains(path[0]), "bad arm");
                arm = path[0];
                int seq = Integer.parseInt(path[1]);
                require(seq >= 0 && seq < total && Integer.toString(seq).equals(path[1]), "bad sequence");
                String header;
                boolean host = false, bypass = false;
                boolean peerClose = false;
                int headers = 0;
                while ((header = in.readLine()) != null && !header.isEmpty()) {
                    require(++headers <= 64 && header.length() <= 8192, "bad headers");
                    int colon = header.indexOf(':');
                    require(colon > 0, "bad header");
                    String field = header.substring(0, colon), value = header.substring(colon + 1).trim();
                    if (field.equalsIgnoreCase("Connection"))
                        for (String token : value.split(",")) peerClose |= token.trim().equalsIgnoreCase("close");
                    if (field.equalsIgnoreCase("Host")) host |= value.equals("127.0.0.1:" + conn.getLocalPort());
                    if (field.equalsIgnoreCase("Cache-Control")) {
                        for (String directive : value.split(",")) {
                            String d = directive.trim();
                            bypass |= d.equalsIgnoreCase("no-cache") || d.equalsIgnoreCase("no-store") || d.equalsIgnoreCase("max-age=0");
                        }
                    }
                }
                require(header != null && host && bypass, "missing endpoint or cache bypass");
                boolean boundary = blocks && (seq + 1) % BLOCK == 0;
                boolean close = boundary || peerClose || seq + 1 == total;
                String policy = close ? "Connection: close\r\n" :
                        "Connection: keep-alive\r\nKeep-Alive: timeout=30, max=" + (blocks ? BLOCK : 256) + "\r\n";
                String text = body(tag, arm, seq);
                String response = "HTTP/1.1 200 OK\r\nCache-Control: no-store\r\nContent-Type: text/plain\r\n" +
                        policy +
                        "X-Warm-Connection: " + id + "\r\nX-Warm-Ordinal: " + ordinal + "\r\n" +
                        "Content-Length: " + text.length() + "\r\n\r\n" + text;
                receipt(tag, arm, seq, id, ordinal, total);
                out.write(response.getBytes(StandardCharsets.US_ASCII));
                if (ordinal == 0) System.out.println("WHX FIRST tNs=" + lastRequest + " id=" + id + " peerPort=" + conn.getPort() +
                        " arm=" + arm + " seq=" + seq + " requestClose=" + peerClose + " replyClose=" + close);
                ordinal++;
                last = seq;
                if (seq == total - 1) {
                    flushReceipts();
                    armComplete = true;
                }
                if (close) { end = peerClose ? "request-close" : (boundary ? "planned-block" : "arm-complete"); return; }
            }
        } catch (SocketTimeoutException idle) {
            end = "idle-timeout";
        } finally {
            flushReceipts();
            System.out.println("WHX CLOSE tNs=" + System.nanoTime() + " id=" + id + " arm=" + arm + " last=" + last + " requests=" + ordinal +
                    " reason=" + end + " sinceRequestMs=" + (System.nanoTime() - lastRequest) / 1000000);
            if (armComplete) finished.add(arm);
        }
    }

    static void server(String tag, boolean blocks) throws Exception {
        Set<String> finished = Collections.synchronizedSet(new HashSet<String>());
        try (ServerSocket listener = new ServerSocket(0, 8, InetAddress.getByAddress(new byte[]{127, 0, 0, 1}))) {
            listener.setSoTimeout(500);
            System.out.println("WH READY " + tag + " 127.0.0.1 " + listener.getLocalPort());
            System.out.println("WH PLAN " + tag + " " + (blocks ? "blocks" : "stress"));
            int accepted = 0;
            long start = System.nanoTime();
            while (finished.size() != ARMS.length) {
                require(System.nanoTime() - start < TimeUnit.MINUTES.toNanos(8), "server deadline");
                Socket conn;
                try { conn = listener.accept(); } catch (SocketTimeoutException idle) { continue; }
                final int id = ++accepted;
                require(id <= 1024, "too many connections");
                Thread worker = new Thread(() -> {
                    try { serveConnection(conn, tag, id, finished, blocks); }
                    catch (Exception e) { System.err.println("WH FAIL server " + id + " " + e); }
                });
                worker.setDaemon(true);
                worker.start();
            }
            System.out.println("WH DONE " + tag);
        }
    }

    static void client(String tag, String arm, int port, boolean blocks) throws Exception {
        boolean android = "Dalvik".equals(System.getProperty("java.vm.name"));
        require(Arrays.asList(ARMS).contains(arm) && (!android || arm.startsWith("n")), "bad client arm");
        String impl = android ? "android" : "jdk";
        System.out.println("WH START " + impl + " " + tag + " " + arm + " 127.0.0.1 " + port + " " + (blocks ? "blocks" : "stress"));
        int total = blocks ? 10 * BLOCK : 105;
        long[] times = new long[total];
        int[] ids = new int[total], ordinals = new int[total];
        for (int i = 0; i < total; i++) {
            URL url = new URL("http://127.0.0.1:" + port + "/warm/" + tag + "/" + arm + "/" + i);
            HttpURLConnection c = (HttpURLConnection)url.openConnection(Proxy.NO_PROXY);
            c.setConnectTimeout(10000);
            c.setReadTimeout(10000);
            c.setInstanceFollowRedirects(false);
            c.setUseCaches(false);
            c.setRequestProperty("Cache-Control", "no-cache, no-store");
            c.setRequestProperty("Accept-Encoding", "identity");
            byte[] data = new byte[128];
            int size = 0;
            long start = System.nanoTime();
            int status = c.getResponseCode();
            try (InputStream in = c.getInputStream()) {
                for (int n; (n = in.read(data, size, data.length - size)) != -1;) {
                    size += n;
                    require(size < data.length, "oversize body");
                }
                times[i] = System.nanoTime() - start;
            } // Consuming/closing the stream makes the connection reusable; don't disconnect it.
            int id = c.getHeaderFieldInt("X-Warm-Connection", -1);
            ids[i] = id;
            ordinals[i] = c.getHeaderFieldInt("X-Warm-Ordinal", -1);
            require(status == 200 && id > 0 && ordinals[i] >= 0 &&
                    new String(data, 0, size, StandardCharsets.US_ASCII).equals(body(tag, arm, i)), "invalid response at " + i);
        }
        for (int i = 0; i < total; i++) System.out.println("WH SAMPLE " + tag + " " + arm + " " + i + " " + ids[i] + " " + ordinals[i] + " " + times[i]);
        System.out.println("WH END " + tag + " " + arm);
    }

    public static void main(String[] args) throws Exception {
        require(args.length >= 2 && args[1].matches("[a-z0-9]{1,24}"), "expected run tag");
        boolean serving = args[0].equals("server");
        int base = serving ? 2 : 4;
        require((serving || args[0].equals("client")) && (args.length == base || args.length == base + 1), "server TAG [PLAN] | client TAG ARM PORT [PLAN]");
        String plan = args.length == base ? "stress" : args[base];
        require(plan.equals("stress") || plan.equals("blocks"), "unknown plan");
        if (serving) server(args[1], plan.equals("blocks"));
        else client(args[1], args[2], Integer.parseInt(args[3]), plan.equals("blocks"));
    }
}
