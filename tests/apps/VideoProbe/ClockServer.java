package org.ioswine.tests.video;

import java.io.*;
import java.net.*;
import java.nio.charset.StandardCharsets;
import java.nio.file.*;
import java.util.*;
import java.util.regex.*;

/** No Python or installed Android service needed. Only generated table entries
 * are read, before binding IPv4 loopback; a request is never used as a path. */
public final class ClockServer {
    private static final Pattern RANGE = Pattern.compile("bytes=([0-9]*)-([0-9]*)", Pattern.CASE_INSENSITIVE);
    private final Map<String, byte[]> bodies = new HashMap<>();
    private final Map<String, String[]> routes = new HashMap<>();

    private ClockServer(Path dir) throws IOException {
        for (String line : Files.readAllLines(dir.resolve("routes"), StandardCharsets.US_ASCII)) {
            String[] fields = line.split(" ");
            Path file = dir.resolve(fields[3]);
            if (Files.size(file) > 1024 * 1024) throw new IOException("oversize fixture");
            bodies.put(fields[0], Files.readAllBytes(file));
            routes.put(fields[0], fields);
        }
    }

    private static int offset(String digits, int size) {
        int n = 0;
        for (int i = 0; i < digits.length() && n < size; i++) n = n * 10 + digits.charAt(i) - '0';
        return Math.min(n, size);
    }

    private void serve(Socket client) throws IOException {
        client.setSoTimeout(2500);
        BufferedInputStream in = new BufferedInputStream(client.getInputStream());
        // Bound memory even for a header without a terminating newline.
        StringBuilder head = new StringBuilder();
        while (head.length() < 8192) {
            int b = in.read();
            if (b < 0) return;
            head.append((char)b);
            int n = head.length();
            if (b == '\n' && n >= 4 && head.substring(n - 4).equals("\r\n\r\n")) break;
        }
        if (head.length() >= 8192) return;
        String[] lines = head.toString().split("\r\n");
        String[] request = lines[0].split(" ", 3);
        if (request.length != 3) return;
        String method = request[0], path = request[1].split("\\?", 2)[0];
        boolean get = "GET".equals(method), headersOnly = "HEAD".equals(method);
        boolean media = path.equals("/clock.mp4");
        String[] route = routes.get(path);
        int status = route == null ? 404 : Integer.parseInt(route[1]);
        String mime = route == null ? "text/plain" : route[2];
        byte[] body = route == null ? new byte[0] : bodies.get(path);
        int size = body.length, start = 0, end = size;
        String extra = media ? "Accept-Ranges: bytes\r\n" : "";
        if (!get && !headersOnly) {
            method = "OTHER"; status = 405; end = 0; extra = "Allow: GET, HEAD\r\n";
        } else if (get && media) {
            String range = "";
            int count = 0;
            boolean conditional = false;
            for (String line : lines) {
                if (line.regionMatches(true, 0, "Range:", 0, 6)) { range = line.substring(6).trim(); ++count; }
                if (line.regionMatches(true, 0, "If-Range:", 0, 9)) conditional = true;
            }
            Matcher m = RANGE.matcher(range);
            if (count == 1 && !conditional && m.matches() && !range.endsWith("=-")) {
                String first = m.group(1), last = m.group(2);
                start = first.isEmpty() ? size - offset(last, size) : offset(first, size);
                if (!first.isEmpty() && !last.isEmpty()) end = Math.min(size, offset(last, size) + 1);
                if (start >= end) {
                    status = 416; start = end = 0; mime = "text/plain"; extra += "Content-Range: bytes */" + size + "\r\n";
                } else {
                    status = 206; extra += "Content-Range: bytes " + start + "-" + (end-1) + "/" + size + "\r\n";
                }
            }
        }
        String reason;
        switch (status) {
            case 200: reason="OK"; break;
            case 206: reason="Partial Content"; break;
            case 405: reason="Method Not Allowed"; break;
            case 416: reason="Range Not Satisfiable"; break;
            default: reason="Not Found";
        }
        OutputStream out = client.getOutputStream();
        out.write(("HTTP/1.1 " + status + " " + reason + "\r\nContent-Type: " + mime + "\r\nContent-Length: " +
            (end-start) + "\r\n" + extra + "Cache-Control: no-store\r\nConnection: close\r\n\r\n").getBytes(StandardCharsets.US_ASCII));
        if (!headersOnly) out.write(body, start, end-start);
        out.flush();
        System.out.printf(Locale.ROOT, "%s %s %d %d B%s%n", method, route == null ? "other" : path, status,
            headersOnly ? 0 : end-start, status == 206 ? " bytes " + start + "-" + (end-1) + "/" + size : "");
    }

    public static void main(String[] args) throws Exception {
        ClockServer server = new ClockServer(Paths.get(args[0]));
        int port = Integer.parseInt(args[1]), connections = Integer.parseInt(args[2]), seconds = Integer.parseInt(args[3]);
        if (connections < 1 || connections > 128 || seconds < 1 || seconds > 180) throw new IllegalArgumentException();
        new Timer(true).schedule(new TimerTask() { public void run() { System.exit(0); } }, seconds * 1000L);
        try (ServerSocket listener = new ServerSocket(port, 8, InetAddress.getByName("127.0.0.1"))) {
            System.out.println("loopback port=" + listener.getLocalPort());
            for (int i=0; i<connections; i++) {
                try (Socket client = listener.accept()) { server.serve(client); }
                catch (IOException e) { System.err.println("fixture connection incomplete"); }
            }
        }
    }
}
