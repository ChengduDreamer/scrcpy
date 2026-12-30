package com.genymobile.scrcpy;

/**
 * JNI bridge into native C++ code (libscrcpy_native.so).
 * Test methods for verifying NDK/CMake integration.
 */
public final class NativeBridge {

    public static boolean tryStart(Options options, int port) {
        String path = options.getMirrorNativePath();
        String session = options.getMirrorSession();
        if (path == null || !path.startsWith("/") || session == null || !session.matches("[0-9a-f]{160}")) {
            return false;
        }
        try {
            System.load(path);
            return startWebSocketServerV3(port, session, options.getMirrorNotifications());
        } catch (LinkageError | RuntimeException e) {
            return false; // optional extension, including wrong ABI or stale JNI version
        }
    }

    // Echo the input string back
    public static native String echo(String input);

    // Return the native library version
    public static native String getVersion();

    // Add two integers (native side)
    public static native int add(int a, int b);

    // Process string: convert to uppercase
    public static native String process(String input);

    // Start the test HTTP server on given port
    public static native boolean startHttpServer(int port);

    // Stop the test HTTP server
    public static native void stopHttpServer();

    // Check if HTTP server is running
    public static native boolean isHttpServerRunning();

    // Poco WebSocket server (binary/text echo; for QtScrcpy channel)
    private static native boolean startWebSocketServerV3(int port, String session, boolean notifications);

    public static native void stopWebSocketServer();

    public static native boolean isWebSocketServerRunning();

    private NativeBridge() {}
}
