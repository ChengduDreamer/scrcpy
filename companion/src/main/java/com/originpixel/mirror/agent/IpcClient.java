package com.originpixel.mirror.agent;

import android.os.SystemClock;

import java.io.BufferedInputStream;
import java.io.BufferedOutputStream;
import java.io.DataInputStream;
import java.io.DataOutputStream;
import java.io.IOException;
import java.net.InetSocketAddress;
import java.net.Socket;
import java.util.concurrent.ArrayBlockingQueue;
import java.util.concurrent.ThreadPoolExecutor;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.RejectedExecutionException;

import tc.MirrorMessage.Message;
import tc.MirrorMessage.MessageType;
import tc.MirrorMessage.NotificationHandshake;

/** A control revision and an output stream both belong to a single authenticated session. */
final class IpcClient {
    interface ControlListener {
        void onNotificationControl(boolean enabled, long revision, long epoch);
    }

    interface TokenRefresher {
        String refreshToken();
    }

    private static final int MAX_FRAME_BYTES = 64 * 1024;
    private final ControlListener listener;
    private final TokenRefresher refresher;
    private final ThreadPoolExecutor writer = new ThreadPoolExecutor(1, 1, 0, TimeUnit.SECONDS,
            new ArrayBlockingQueue<>(128));
    private Thread thread;
    private Socket socket;
    private DataOutputStream output;
    private long generation;
    private long epoch;
    private long revision;

    IpcClient(ControlListener listener, TokenRefresher refresher) {
        this.listener = listener;
        this.refresher = refresher;
    }

    synchronized void start() {
        if (thread != null && thread.isAlive()) return;
        final long gen = ++generation;
        thread = new Thread(() -> runIoLoop(gen), "OriginPixelAgent-Ipc");
        thread.start();
    }

    synchronized void reconnect() {
        stop();
        start();
    }

    synchronized void stop() {
        generation++;
        closeLocked();
        if (thread != null) thread.interrupt();
        thread = null;
    }

    synchronized void release() {
        stop();
        writer.shutdownNow();
    }

    synchronized boolean isConnected() {
        return output != null;
    }

    synchronized boolean isCurrent(long expectedEpoch, long expectedRevision) {
        return epoch == expectedEpoch && revision == expectedRevision;
    }

    synchronized boolean send(Message message, long expectedEpoch) {
        final DataOutputStream target = output;
        final long expectedRevision = message.getSendIndex();
        if (target == null || !isCurrent(expectedEpoch, expectedRevision)) return false;
        // A local pause has the same revision as the last desktop request.
        // Drop waiting notifications before acknowledging it.
        if (message.getType() == MessageType.kNotificationControl) writer.getQueue().clear();
        final byte[] payload = message.toByteArray();
        if (payload.length > MAX_FRAME_BYTES) return false;
        try {
            writer.execute(() -> {
                synchronized (this) {
                    if (target != output || !isCurrent(expectedEpoch, expectedRevision)) return;
                }
                try {
                    writeFrame(target, payload);
                } catch (IOException e) {
                    synchronized (this) {
                        if (target == output) closeLocked();
                    }
                }
            });
            return true;
        } catch (RejectedExecutionException e) {
            // Reconnect to clear the desktop view if a removal or control could be lost.
            if (message.getType() == MessageType.kNotificationControl
                    || (message.hasNotificationEvent() && message.getNotificationEvent().getAction()
                    == tc.MirrorMessage.NotificationAction.kNotifRemoved)) closeLocked();
            return false;
        }
    }

    private static void writeFrame(DataOutputStream out, byte[] payload) throws IOException {
        out.writeInt(payload.length);
        out.write(payload);
        out.flush();
    }

    private void runIoLoop(long gen) {
        long backoff = 1000;
        while (isActive(gen)) {
            long connectedAt = 0;
            try {
                String token = refresher.refreshToken();
                if (token != null && token.matches("[0-9a-f]{96}")) {
                    try (Socket next = new Socket()) {
                        synchronized (this) {
                            if (generation != gen) return;
                            socket = next;
                        }
                        next.connect(new InetSocketAddress("127.0.0.1", 29748), 3000);
                        connectedAt = SystemClock.elapsedRealtime();
                        next.setTcpNoDelay(true);
                        DataOutputStream out = new DataOutputStream(new BufferedOutputStream(next.getOutputStream()));
                        Message handshake = Message.newBuilder()
                                .setType(MessageType.kNotificationHandshake)
                                .setNotificationHandshake(NotificationHandshake.newBuilder()
                                        .setToken(token.substring(32, 64)).setAgentVersion(BuildConfig.VERSION_NAME).setCapabilities(3))
                                .build();
                        next.setSoTimeout(3000);
                        writeFrame(out, handshake.toByteArray());
                        readControls(next, gen, out, token.substring(64));
                    }
                }
            } catch (IOException | RuntimeException ignored) {
                // The relay only exists while the computer is connected and has opted in.
            } finally {
                synchronized (this) {
                    if (generation == gen) closeLocked();
                }
            }
            if (!isActive(gen)) return;
            if (connectedAt != 0 && SystemClock.elapsedRealtime() - connectedAt >= 5000) backoff = 1000;
            try {
                Thread.sleep(backoff);
            } catch (InterruptedException e) {
                if (!isActive(gen)) return;
            }
            backoff = Math.min(backoff * 2, 30000);
        }
    }

    private synchronized boolean isActive(long gen) {
        return generation == gen;
    }

    private void readControls(Socket current, long gen, DataOutputStream out, String proof) throws IOException {
        DataInputStream in = new DataInputStream(new BufferedInputStream(current.getInputStream()));
        while (isActive(gen)) {
            int length = in.readInt();
            if (length <= 0 || length > MAX_FRAME_BYTES) throw new IOException("Invalid IPC frame");
            byte[] payload = new byte[length];
            in.readFully(payload);
            Message message = Message.parseFrom(payload);
            // Do not expose any notification content until the relay has
            // proved possession of the independent, private reply value.
            if (message.getType() != MessageType.kNotificationControl || !message.hasNotificationControl()
                    || !proof.equals(message.getExtra())) throw new IOException("Invalid relay");
            if (current.getSoTimeout() != 0) current.setSoTimeout(0);
            synchronized (this) {
                if (generation != gen || current != socket) return;
                if (output == null) {
                    epoch++;
                    output = out;
                }
                revision = message.getSendIndex();
                writer.getQueue().clear();
                listener.onNotificationControl(message.getNotificationControl().getEnable(), revision, epoch);
            }
        }
    }

    private void closeLocked() {
        boolean connected = output != null;
        output = null;
        revision = 0;
        epoch++;
        writer.getQueue().clear();
        if (socket != null) {
            try { socket.close(); } catch (IOException ignored) {}
            socket = null;
        }
        if (connected) listener.onNotificationControl(false, 0, epoch);
    }
}
