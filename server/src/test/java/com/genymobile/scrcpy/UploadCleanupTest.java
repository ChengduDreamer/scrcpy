package com.genymobile.scrcpy;

import org.junit.Test;

import java.io.ByteArrayInputStream;
import java.io.ByteArrayOutputStream;
import java.io.DataInputStream;
import java.io.DataOutputStream;
import java.io.EOFException;
import java.nio.charset.StandardCharsets;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertTrue;
import static org.junit.Assert.fail;

public class UploadCleanupTest {
    @Test
    public void orphanTrackingOnlyFollowsExactTemporaryFile() throws Exception {
        String path = "/sdcard/Download/测试 📁/.originpixel-aBC789";
        byte[] raw = path.getBytes(StandardCharsets.UTF_8);
        ByteArrayOutputStream bytes = new ByteArrayOutputStream();
        try {
            UploadCleanup.track(raw, 5, 8, true);
            UploadCleanup.attach(new DataOutputStream(bytes));
            UploadCleanup.track(raw, 5, 10, false);
            UploadCleanup.track((path + ".txt").getBytes(StandardCharsets.UTF_8), 5, 8, true);
            UploadCleanup.track("/sdcard/Download/original.bin".getBytes(StandardCharsets.UTF_8), 5, 8, true);
            UploadCleanup.track(raw, 5, 8, false);
        } finally {
            UploadCleanup.attach(null);
            UploadCleanup.track(raw, 5, 8, false);
        }
        UploadCleanup child = new UploadCleanup();
        DataInputStream input = new DataInputStream(new ByteArrayInputStream(bytes.toByteArray()));
        assertEquals(UploadCleanup.MESSAGE, input.read());
        child.receive(input);
        assertTrue(child.owns(path, 5, 8));
        assertFalse(child.owns(path, 6, 8));
        assertFalse(child.owns(path, 5, 10));
        assertEquals(UploadCleanup.MESSAGE, input.read());
        child.receive(input);
        assertFalse(child.owns(path, 5, 8));
        assertEquals(-1, input.read());

        // The parent died partway through the unregister record.
        input = new DataInputStream(new ByteArrayInputStream(bytes.toByteArray(), 0, bytes.size() - 1));
        assertEquals(UploadCleanup.MESSAGE, input.read());
        child.receive(input);
        assertEquals(UploadCleanup.MESSAGE, input.read());
        try {
            child.receive(input);
            fail("Truncated message accepted");
        } catch (EOFException expected) {
            assertTrue(child.owns(path, 5, 8));
        }
    }
}
