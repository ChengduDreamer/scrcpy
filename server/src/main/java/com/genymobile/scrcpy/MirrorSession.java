package com.genymobile.scrcpy;

import com.genymobile.scrcpy.util.Ln;

import android.net.LocalServerSocket;
import android.os.SystemClock;

import java.io.File;
import java.io.IOException;
import java.util.Timer;
import java.util.TimerTask;
import java.util.concurrent.atomic.AtomicBoolean;

/** Guards only OriginPixel sessions. Other scrcpy clients keep their normal multi-display behavior. */
final class MirrorSession {

    private static final String LEASE_NAME = "originpixel_mirror_active_v2";
    private static final int OPEN_TIMEOUT_MS = 12000;
    private static final String STAGED_JAR = "/data/local/tmp/originpixel-[0-9a-f]{32}/scrcpy-server\\.jar";

    private MirrorSession() {
    }

    static boolean staged(String path) {
        return path != null && path.matches(STAGED_JAR);
    }

    static boolean managed(Options options) {
        return options.getControlKeepAlive() || options.getMirrorSession() != null || staged(Server.SERVER_PATH);
    }

    // Reserve a process-scoped abstract socket before changing any phone setting.
    // A USB serial and a TCP address can both point to this same Android instance.
    static LocalServerSocket acquire() throws InterruptedException {
        long deadline = SystemClock.uptimeMillis() + 1000;
        for (;;) {
            try {
                return new LocalServerSocket(LEASE_NAME);
            } catch (IOException e) {
                if (SystemClock.uptimeMillis() >= deadline) {
                    Ln.e("ORIGINPIXEL_SESSION_BUSY");
                    return null;
                }
                Thread.sleep(100); // allow the previous session to finish a quick reconnect
            }
        }
    }

    // A forward tunnel may disappear while the server is waiting in accept().
    // There is no Controller to enforce the heartbeat until the sockets exist.
    static final class Opening implements AutoCloseable {
        private final AtomicBoolean pending = new AtomicBoolean(true);
        private final Timer timer = new Timer("desktop-handshake", true);

        Opening() {
            timer.schedule(new TimerTask() {
                @Override
                public void run() {
                    if (pending.compareAndSet(true, false)) {
                        Ln.w("Desktop handshake timed out");
                        removeStagedFiles(true);
                        System.exit(1);
                    }
                }
            }, OPEN_TIMEOUT_MS);
        }

        @Override
        public void close() {
            pending.set(false);
            timer.cancel();
        }
    }

    // Only touch the two fixed filenames inside the private staging directory.
    // Never delete a library supplied in a caller's custom mirror_native_path.
    static void removeStagedFiles(boolean includeJar) {
        if (!staged(Server.SERVER_PATH)) {
            return;
        }
        File jar = new File(Server.SERVER_PATH);
        File directory = jar.getParentFile();
        new File(directory, "libscrcpy_native.so").delete();
        if (includeJar) {
            jar.delete();
        }
        directory.delete(); // succeeds only when empty
    }
}
