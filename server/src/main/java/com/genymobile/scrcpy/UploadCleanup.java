package com.genymobile.scrcpy;

import com.genymobile.scrcpy.util.Ln;

import android.system.ErrnoException;
import android.system.Os;
import android.system.OsConstants;
import android.system.StructStat;

import java.io.DataInputStream;
import java.io.DataOutputStream;
import java.io.File;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.util.Arrays;
import java.util.HashMap;
import java.util.Map;
import java.util.regex.Pattern;

/** Send the identity of open upload staging files to the detached cleanup process over its private pipe. */
final class UploadCleanup {
    static final int MESSAGE = 5;
    private static final int PATH_LIMIT = 4096;
    private static final Pattern NAME = Pattern.compile("\\.originpixel-[A-Za-z0-9]{6}");

    private static final UploadCleanup LOCAL = new UploadCleanup();
    private static DataOutputStream sink;
    private final Map<String, Entry> pending = new HashMap<>();

    private static final class Entry {
        final long device;
        final long inode;

        Entry(long device, long inode) {
            this.device = device;
            this.inode = inode;
        }

        void send(byte[] raw, boolean add) throws IOException {
            synchronized (sink) {
                sink.writeByte(MESSAGE);
                sink.writeBoolean(add);
                sink.writeLong(device);
                sink.writeLong(inode);
                sink.writeShort(raw.length);
                sink.write(raw);
                sink.flush();
            }
        }
    }

    // Called from JNI once at mkstemp and once on commit/cancellation, never per packet.
    static synchronized void track(byte[] raw, long device, long inode, boolean add) {
        Entry entry = new Entry(device, inode);
        if (!LOCAL.update(raw, entry, add) || sink == null) {
            return;
        }
        try {
            entry.send(raw, add);
        } catch (IOException e) {
            sink = null;
            Ln.w("Upload cleanup pipe unavailable");
        }
    }

    static synchronized void attach(DataOutputStream out) throws IOException {
        sink = out;
        if (out != null) {
            // The first upload may have started while app_process was launching.
            for (Map.Entry<String, Entry> file : LOCAL.pending.entrySet()) {
                file.getValue().send(file.getKey().getBytes(StandardCharsets.UTF_8), true);
            }
        }
    }

    private boolean update(byte[] raw, Entry entry, boolean add) {
        if (raw.length == 0 || raw.length >= PATH_LIMIT || raw[0] != '/') {
            return false;
        }
        String path = new String(raw, StandardCharsets.UTF_8);
        if (!Arrays.equals(raw, path.getBytes(StandardCharsets.UTF_8)) || path.indexOf(0) >= 0
                || !NAME.matcher(new File(path).getName()).matches()) {
            return false;
        }
        if (add) {
            pending.put(path, entry);
        } else {
            Entry current = pending.get(path);
            if (current == null || current.inode != entry.inode || current.device != entry.device) {
                return false;
            }
            pending.remove(path);
        }
        return true;
    }

    void receive(DataInputStream in) throws IOException {
        boolean add = in.readBoolean();
        Entry entry = new Entry(in.readLong(), in.readLong());
        int length = in.readUnsignedShort();
        if (length == 0 || length >= PATH_LIMIT) {
            throw new IOException("Invalid cleanup message");
        }
        byte[] raw = new byte[length];
        in.readFully(raw);
        update(raw, entry, add);
    }

    boolean owns(String path, long device, long inode) {
        Entry entry = pending.get(path);
        return entry != null && entry.device == device && entry.inode == inode;
    }

    void removeOrphans() {
        for (String path : pending.keySet()) {
            try {
                StructStat info = Os.lstat(path);
                if (OsConstants.S_ISREG(info.st_mode) && owns(path, info.st_dev, info.st_ino)) {
                    Os.remove(path);
                }
            } catch (ErrnoException | SecurityException ignored) {
                // A rename or an unlink may have completed just before the pipe closed.
            }
        }
        pending.clear();
    }
}
