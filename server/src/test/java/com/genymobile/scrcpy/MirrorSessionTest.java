package com.genymobile.scrcpy;

import org.junit.Test;

import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertTrue;

public class MirrorSessionTest {
    @Test
    public void onlyRecognizePrivateSessionFiles() {
        String name = "originpixel-123456789abcdef0123456789abcdef0/scrcpy-server.jar";
        String path = "/data/local/tmp/" + name;
        assertTrue(MirrorSession.staged(path));
        assertFalse(MirrorSession.staged(null));
        assertFalse(MirrorSession.staged("/data/local/tmp/scrcpy-server.jar"));
        assertFalse(MirrorSession.staged("/sdcard/" + name));
        assertFalse(MirrorSession.staged(path.replace(".jar", "1jar")));
        assertFalse(MirrorSession.staged(path.replace("1234", "..")));
        assertFalse(MirrorSession.staged(path.replace("1234", "123")));
        assertFalse(MirrorSession.staged(path + "/child"));
    }
}
