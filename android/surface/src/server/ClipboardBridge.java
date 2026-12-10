package org.ioswine.surface;

import android.app.Activity;
import android.content.ClipData;
import android.content.ClipDescription;
import android.content.ClipboardManager;
import android.content.Context;
import android.content.Intent;
import android.net.Credentials;
import android.net.LocalServerSocket;
import android.net.LocalSocket;
import android.net.LocalSocketAddress;
import android.net.Uri;
import android.os.Handler;
import android.os.Looper;
import android.os.PersistableBundle;
import android.os.Process;
import android.util.Log;

import java.io.Closeable;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.nio.charset.StandardCharsets;
import java.util.concurrent.Callable;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicReference;

/**
 * Opt-in Android ClipboardManager bridge speaking the IWPB v1 binary protocol
 * over a dedicated peer-authenticated abstract Unix socket ("@ioswine-clipboard").
 *
 * PresenterActivity owns one instance while Clipboard Sync is eligible:
 *   start(); onForegroundChanged(started); onWindowFocusChanged(focused && viewer shown);
 *   close() on teardown (Activity destroyed or the setting turned off).
 *
 * Security & privacy model:
 *   - Peer UID verified via SO_PEERCRED (LocalSocket.getPeerCredentials() or native getsockopt):
 *     only presenter UID, shell (2000), and root (0) are accepted.
 *   - Foreground only: while the Activity is stopped every request is UNAVAILABLE, guest
 *     writes are refused and the cached text is wiped.
 *   - Android 10+ focus compliance: ClipboardManager.getPrimaryClip() is ONLY called
 *     while the guest viewer has window focus; unfocused reads serve the in-memory focus
 *     cache (IWPB_FLAG_CACHED) or return IWPB_STATUS_UNAVAILABLE if unpopulated.
 *   - Android 13+ ClipDescription.EXTRA_IS_SENSITIVE: the description is checked before
 *     getPrimaryClip(); such a clip is answered UNAUTHORIZED + IWPB_FLAG_SENSITIVE and its
 *     text is never read into the bridge, cached or sent.
 *   - Android 12+ toast hygiene: ClipDescription.getTimestamp() avoids redundant
 *     getPrimaryClip() reads when clipboard content has not changed.
 *   - Activity callbacks never wait for a socket worker (see ClipboardBridgeCore).
 *   - Strict privacy: clipboard text is NEVER logged anywhere, and cached bytes are
 *     zeroed when overwritten, backgrounded or closed.
 */
public final class ClipboardBridge implements Closeable {
    public static final String EXTRA_ENABLE = "ioswine.clipboardBridge";
    public static final String EXTRA_SOCKET = "ioswine.clipboardSocket";
    public static final String EXTRA_USE_NATIVE = "ioswine.clipboardBridgeNative";
    public static final String DEFAULT_SOCKET_NAME = "ioswine-clipboard";

    private static final String TAG = "ioswine-clipboard";
    private static final int CLIENT_IO_TIMEOUT_MS = 2000;
    private static final long MAIN_THREAD_CALL_TIMEOUT_MS = 1000L;

    private final Context appContext;
    private final ClipboardManager clipboardManager;
    private final Handler mainHandler;
    private final String socketName;
    private final boolean useNativeServer;
    private final ClipboardBridgeCore core;

    private final ClipboardManager.OnPrimaryClipChangedListener clipListener =
        new ClipboardManager.OnPrimaryClipChangedListener() {
            @Override
            public void onPrimaryClipChanged() {
                core.onPrimaryClipChanged();
            }
        };

    private volatile boolean started;
    private volatile boolean stopped;
    private LocalServerSocket serverSocket;
    private Thread acceptThread;
    private LocalSocket activeClient;
    private long nativeHandle;

    private static final ClipboardBridgeCore.Logger ANDROID_LOGGER =
        new ClipboardBridgeCore.Logger() {
            @Override
            public void log(String event, int op, int status, int payloadLen,
                            long changeCount, boolean focused, int peerUid) {
                // Metadata only; clipboard text is never passed or logged.
                Log.i(TAG, event + " op=0x" + Integer.toHexString(op)
                        + " status=" + status
                        + " len=" + payloadLen
                        + " count=" + changeCount
                        + " focused=" + focused
                        + " uid=" + peerUid);
            }
        };

    /**
     * Opt-in factory for PresenterActivity.onCreate(). Returns null unless the
     * launching Intent explicitly sets boolean extra "ioswine.clipboardBridge"=true.
     */
    public static ClipboardBridge createIfEnabled(Activity activity) {
        if (activity == null) return null;
        Intent intent = activity.getIntent();
        if (intent == null || !intent.getBooleanExtra(EXTRA_ENABLE, false)) {
            return null;
        }
        String name = sanitizeSocketName(intent.getStringExtra(EXTRA_SOCKET));
        boolean useNative = intent.getBooleanExtra(EXTRA_USE_NATIVE, false);
        return new ClipboardBridge(activity.getApplicationContext(), name, useNative);
    }

    public ClipboardBridge(Context context, String socketName) {
        this(context, socketName, false);
    }

    public ClipboardBridge(Context context, String socketName, boolean useNativeServer) {
        if (context == null) throw new NullPointerException("context");
        this.appContext = context.getApplicationContext();
        this.clipboardManager = this.appContext.getSystemService(ClipboardManager.class);
        this.mainHandler = new Handler(Looper.getMainLooper());
        this.socketName = sanitizeSocketName(socketName);
        this.useNativeServer = useNativeServer;
        this.core = new ClipboardBridgeCore(new AndroidBackend(), Process.myUid(), ANDROID_LOGGER);
    }

    private static String sanitizeSocketName(String raw) {
        if (raw == null) return DEFAULT_SOCKET_NAME;
        String name = raw.startsWith("@") ? raw.substring(1) : raw;
        if (name.isEmpty() || name.length() > 96) return DEFAULT_SOCKET_NAME;
        for (int i = 0; i < name.length(); i++) {
            char c = name.charAt(i);
            boolean ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')
                    || (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.';
            if (!ok) return DEFAULT_SOCKET_NAME;
        }
        return name;
    }

    public synchronized void start() {
        if (started || stopped) return;
        started = true;
        if (clipboardManager != null) {
            runOnMainVoid(new Runnable() {
                @Override
                public void run() {
                    try {
                        clipboardManager.addPrimaryClipChangedListener(clipListener);
                    } catch (RuntimeException ignored) {
                        ANDROID_LOGGER.log("listener_register_failed", 0,
                                ClipboardBridgeCore.STATUS_UNAVAILABLE, 0, 0L,
                                core.isWindowFocused(), Process.myUid());
                    }
                }
            });
        }

        if (useNativeServer) {
            try {
                nativeHandle = nativeStartServer("@" + socketName, CLIENT_IO_TIMEOUT_MS);
                if (nativeHandle != 0L) {
                    ANDROID_LOGGER.log("native_server_started", 0,
                            ClipboardBridgeCore.STATUS_OK, 0, 0L,
                            core.isWindowFocused(), Process.myUid());
                    return;
                }
            } catch (UnsatisfiedLinkError ignored) {
                ANDROID_LOGGER.log("native_server_unavailable_fallback", 0,
                        ClipboardBridgeCore.STATUS_UNAVAILABLE, 0, 0L,
                        core.isWindowFocused(), Process.myUid());
            }
        }

        try {
            serverSocket = new LocalServerSocket(socketName);
        } catch (IOException e) {
            ANDROID_LOGGER.log("socket_bind_failed", 0,
                    ClipboardBridgeCore.STATUS_UNAVAILABLE, 0, 0L,
                    core.isWindowFocused(), Process.myUid());
            return;
        }

        acceptThread = new Thread(new Runnable() {
            @Override
            public void run() {
                acceptLoop();
            }
        }, "ioswine-clipboard-bridge");
        acceptThread.setDaemon(true);
        acceptThread.start();
    }

    public void onWindowFocusChanged(boolean hasFocus) {
        core.onWindowFocusChanged(hasFocus);
    }

    /** Activity onStart (true) / onStop (false). */
    public void onForegroundChanged(boolean started) {
        core.onForegroundChanged(started);
    }

    ClipboardBridgeCore core() { return core; }

    synchronized boolean isListening() { return !stopped && (serverSocket != null || nativeHandle != 0L); }

    @Override
    public void close() {
        LocalServerSocket sock;
        LocalSocket client;
        Thread worker;
        long handle;
        synchronized (this) {
            if (stopped) return;
            stopped = true;
            sock = serverSocket;
            serverSocket = null;
            worker = acceptThread;
            acceptThread = null;
            client = activeClient;
            activeClient = null;
            handle = nativeHandle;
            nativeHandle = 0L;
        }

        core.close();
        // A connected guest must not keep the old worker (and its socket) alive past teardown.
        if (client != null) {
            try {
                client.shutdownInput();
            } catch (IOException | RuntimeException ignored) {
            }
            closeQuietly(client);
        }

        if (handle != 0L) {
            try {
                nativeStopServer(handle);
            } catch (UnsatisfiedLinkError ignored) {
            }
        }

        if (sock != null) {
            try {
                sock.close();
            } catch (IOException ignored) {
            }
            // Wake blocked LocalServerSocket.accept() on kernels where close() does not interrupt it.
            if (worker != null && worker.isAlive()) {
                wakeAcceptSocket();
                try {
                    worker.join(1000L);
                } catch (InterruptedException e) {
                    Thread.currentThread().interrupt();
                }
            }
        }

        if (clipboardManager != null) {
            runOnMainVoid(new Runnable() {
                @Override
                public void run() {
                    try {
                        clipboardManager.removePrimaryClipChangedListener(clipListener);
                    } catch (RuntimeException ignored) {
                    }
                }
            });
        }
    }

    private void wakeAcceptSocket() {
        try (LocalSocket wake = new LocalSocket()) {
            wake.connect(new LocalSocketAddress(socketName, LocalSocketAddress.Namespace.ABSTRACT));
        } catch (IOException ignored) {
        }
    }

    private void acceptLoop() {
        while (!stopped) {
            LocalServerSocket sock = serverSocket;
            if (sock == null) break;
            LocalSocket client;
            try {
                client = sock.accept();
            } catch (IOException e) {
                if (!stopped) {
                    ANDROID_LOGGER.log("accept_error", 0,
                            ClipboardBridgeCore.STATUS_INTERNAL, 0,
                            core.getChangeCount(), core.isWindowFocused(), Process.myUid());
                }
                break;
            }
            synchronized (this) {
                if (stopped) {
                    closeQuietly(client);
                    break;
                }
                activeClient = client;
            }
            handleClient(client);
            synchronized (this) {
                if (activeClient == client) activeClient = null;
            }
        }
    }

    private void handleClient(LocalSocket client) {
        try {
            client.setSoTimeout(CLIENT_IO_TIMEOUT_MS);
            Credentials creds = client.getPeerCredentials();
            int peerUid = (creds != null) ? creds.getUid() : -1;
            InputStream in = client.getInputStream();
            OutputStream out = client.getOutputStream();
            core.serveStream(peerUid, in, out);
        } catch (IOException | RuntimeException ignored) {
            // Never log exception messages that might wrap external input.
            ANDROID_LOGGER.log("client_io_closed", 0,
                    ClipboardBridgeCore.STATUS_INTERNAL, 0,
                    core.getChangeCount(), core.isWindowFocused(), -1);
        } finally {
            closeQuietly(client);
        }
    }

    private static void closeQuietly(Closeable c) {
        if (c == null) return;
        try {
            c.close();
        } catch (IOException ignored) {
        }
    }

    /** Called by optional native JNI server (clipboard_bridge_jni.c). */
    @SuppressWarnings("unused")
    private byte[] dispatchFromNative(int op, byte[] payload) {
        return core.dispatchNativeOp(op, payload);
    }

    private native long nativeStartServer(String socketPath, int timeoutMs);
    private static native void nativeStopServer(long handle);

    private void runOnMainVoid(Runnable r) {
        if (Looper.myLooper() == Looper.getMainLooper()) {
            r.run();
        } else {
            mainHandler.post(r);
        }
    }

    /**
     * Runs a ClipboardManager call on the UI thread. A busy or blocked UI
     * thread is reported as BackendUnavailable, never as an empty clipboard.
     */
    private <T> T runOnMainSync(final Callable<T> call) {
        if (Looper.myLooper() == Looper.getMainLooper()) {
            try {
                return call.call();
            } catch (Exception e) {
                throw new ClipboardBridgeCore.BackendUnavailable();
            }
        }
        final CountDownLatch latch = new CountDownLatch(1);
        final AtomicReference<T> result = new AtomicReference<T>();
        final AtomicReference<Boolean> failed = new AtomicReference<Boolean>(Boolean.FALSE);
        boolean posted = mainHandler.post(new Runnable() {
            @Override
            public void run() {
                try {
                    result.set(call.call());
                } catch (Exception ignored) {
                    failed.set(Boolean.TRUE);
                } finally {
                    latch.countDown();
                }
            }
        });
        if (!posted) throw new ClipboardBridgeCore.BackendUnavailable();
        try {
            if (!latch.await(MAIN_THREAD_CALL_TIMEOUT_MS, TimeUnit.MILLISECONDS)) {
                throw new ClipboardBridgeCore.BackendUnavailable();
            }
        } catch (InterruptedException e) {
            Thread.currentThread().interrupt();
            throw new ClipboardBridgeCore.BackendUnavailable();
        }
        if (failed.get()) throw new ClipboardBridgeCore.BackendUnavailable();
        return result.get();
    }

    private final class AndroidBackend implements ClipboardBridgeCore.ClipboardBackend {
        @Override
        public boolean isAvailable() {
            return clipboardManager != null;
        }

        @Override
        public ClipboardBridgeCore.ClipSnapshot readPrimaryClip() {
            if (clipboardManager == null) {
                return ClipboardBridgeCore.ClipSnapshot.unavailable();
            }
            try {
                return runOnMainSync(new Callable<ClipboardBridgeCore.ClipSnapshot>() {
                    @Override
                    public ClipboardBridgeCore.ClipSnapshot call() {
                        return readPrimaryClipOnMain();
                    }
                });
            } catch (ClipboardBridgeCore.BackendUnavailable e) {
                return ClipboardBridgeCore.ClipSnapshot.unavailable();
            }
        }

        private ClipboardBridgeCore.ClipSnapshot readPrimaryClipOnMain() {
            try {
                if (!clipboardManager.hasPrimaryClip()) {
                    return ClipboardBridgeCore.ClipSnapshot.empty(-1L);
                }
                // The description alone neither shows the Android 12+ paste toast
                // nor exposes the text: a sensitive clip is refused before getPrimaryClip().
                ClipDescription peek = clipboardManager.getPrimaryClipDescription();
                if (isSensitive(peek)) {
                    return ClipboardBridgeCore.ClipSnapshot.sensitive(peek.getTimestamp());
                }
                ClipData clip = clipboardManager.getPrimaryClip();
                if (clip == null || clip.getItemCount() <= 0) {
                    return ClipboardBridgeCore.ClipSnapshot.empty(-1L);
                }
                ClipDescription desc = clip.getDescription();
                long ts = (desc != null) ? desc.getTimestamp() : -1L;
                if (isSensitive(desc)) {
                    return ClipboardBridgeCore.ClipSnapshot.sensitive(ts);
                }
                return snapshot(clip.getItemAt(0), desc, ts);
            } catch (RuntimeException ignored) {
                return ClipboardBridgeCore.ClipSnapshot.unavailable();
            }
        }

        private boolean isSensitive(ClipDescription desc) {
            if (desc == null) return false;
            PersistableBundle extras = desc.getExtras();
            return extras != null && extras.getBoolean(ClipDescription.EXTRA_IS_SENSITIVE, false);
        }

        @Override
        public long peekClipTimestamp() {
            if (clipboardManager == null) return -1L;
            return runOnMainSync(new Callable<Long>() {
                @Override
                public Long call() {
                    ClipDescription desc = clipboardManager.getPrimaryClipDescription();
                    return (desc != null) ? desc.getTimestamp() : -1L;
                }
            });
        }

        @Override
        public boolean hasPrimaryClip() {
            if (clipboardManager == null) return false;
            return runOnMainSync(new Callable<Boolean>() {
                @Override
                public Boolean call() {
                    return clipboardManager.hasPrimaryClip();
                }
            });
        }

        @Override
        public boolean writePrimaryClip(final String text) {
            if (clipboardManager == null) return false;
            try {
                return runOnMainSync(new Callable<Boolean>() {
                    @Override
                    public Boolean call() {
                        clipboardManager.setPrimaryClip(ClipData.newPlainText("ioswine", text));
                        return true;
                    }
                });
            } catch (ClipboardBridgeCore.BackendUnavailable e) {
                return false;
            }
        }

        @Override
        public boolean clearPrimaryClip() {
            if (clipboardManager == null) return false;
            try {
                return runOnMainSync(new Callable<Boolean>() {
                    @Override
                    public Boolean call() {
                        clipboardManager.clearPrimaryClip();
                        return true;
                    }
                });
            } catch (ClipboardBridgeCore.BackendUnavailable e) {
                return false;
            }
        }
    }

    /**
     * Plain text of the first item; http(s) URI items as their URL; HTML only when
     * no text exists. Content/file URIs, intents and empty items are non-text.
     */
    static ClipboardBridgeCore.ClipSnapshot snapshot(ClipData.Item item, ClipDescription desc, long ts) {
        if (item == null) return ClipboardBridgeCore.ClipSnapshot.nonText(ts);
        CharSequence cs = item.getText();
        if (cs == null) {
            Uri uri = item.getUri();
            if (uri != null) {
                String scheme = uri.getScheme();
                if ("http".equalsIgnoreCase(scheme) || "https".equalsIgnoreCase(scheme)) {
                    cs = uri.toString();
                }
            }
        }
        if (cs == null && desc != null && (desc.hasMimeType(ClipDescription.MIMETYPE_TEXT_PLAIN)
                || desc.hasMimeType(ClipDescription.MIMETYPE_TEXT_HTML))) {
            cs = item.getHtmlText();
        }
        if (cs == null) {
            return ClipboardBridgeCore.ClipSnapshot.nonText(ts);
        }
        if (cs.length() == 0) {
            return ClipboardBridgeCore.ClipSnapshot.empty(ts);
        }
        // Early upper-bound check before UTF-8 encoding giant strings.
        if (cs.length() > ClipboardBridgeCore.MAX_TEXT_BYTES) {
            return ClipboardBridgeCore.ClipSnapshot.tooLarge(ts);
        }
        byte[] utf8 = cs.toString().getBytes(StandardCharsets.UTF_8);
        return ClipboardBridgeCore.ClipSnapshot.text(utf8, false, ts);
    }
}
