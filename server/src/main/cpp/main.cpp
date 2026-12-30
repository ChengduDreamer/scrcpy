#include <android/log.h>
#include <jni.h>

#include "http_server.h"
#include "jni_helper.h"
#include "poco_websocket_server.h"
#include "test_native.h"
#include "file_transfer_plugin.h"
#include "mirror_message.pb.h"
#include "notification/notification_relay.h"

#define TAG "scrcpy-native"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, TAG, __VA_ARGS__)

JavaVM *g_jvm = nullptr;

static scrcpy::HttpServer g_httpServer;
// Connection callbacks are serialized with data callbacks by the WS server.
// Each connection owns a fresh plugin, its worker queues and response sender.
static std::unique_ptr<tc::FileTransferPlugin> g_filePlugin;
static scrcpy::NotificationRelay g_notificationRelay;
static scrcpy::PocoWebsocketServer g_wsServer;

JNIEXPORT jint JNICALL JNI_OnLoad(JavaVM *vm, void * /* reserved */) {
    g_jvm = vm;
    LOGI("JNI_OnLoad: scrcpy_native library loaded");

    // Cache the MediaScanner bridge here: at load time the calling Java
    // thread's class loader sees the server classes.
    if (JNIEnv *env = GetJniEnv()) {
        CacheMediaScannerJni(env);
        CacheUploadCleanupJni(env);
    }

    g_wsServer.SetOnBinaryMessage([](const uint8_t* data, size_t len) {
        auto *plugin = g_filePlugin.get();
        auto msg = std::make_shared<tc::Message>();
        if (!msg->ParseFromArray(data, static_cast<int>(len))) {
            LOGE("Failed to parse proto message");
            return;
        }
        const auto type = msg->type();

        // Application-layer heartbeat. Avoids POCO WebSocket PING/PONG which has
        // been observed to put some clients into a tight receive-loop spin.
        if (type == tc::kNotificationControl && msg->has_notification_control()) {
            g_notificationRelay.SetEnabled(msg->notification_control().enable(), msg->send_index());
            return;
        }
        if (!plugin) return;
        if (type == tc::kHeartBeat) {
            auto resp = std::make_shared<tc::Message>();
            resp->set_type(tc::kOnHeartBeat);
            resp->set_stream_id(msg->stream_id());
            if (msg->has_heartbeat()) {
                auto* on = resp->mutable_on_heartbeat();
                on->set_index(msg->heartbeat().index());
            }
            plugin->SendProtoMessage(msg->stream_id(), resp);
            return;
        }

        // File transfer messages: enum 260-320 (// file transfer begin ~ end)
        if (type >= tc::kFileOperationEvent && type <= tc::kFileTransSaveFileException) {
            plugin->OnMessage(msg);
        } else {
            LOGI("Ignored non-file-transfer message type: %d", static_cast<int>(type));
        }
    });

    g_wsServer.SetOnConnectionStateChanged([](bool connected) {
        g_notificationRelay.SetChannel(connected ? g_wsServer.Generation() : 0);
        if (!connected) {
            if (g_filePlugin) g_filePlugin->OnConnectionLost();
            g_filePlugin.reset();
            return;
        }
        auto plugin = std::make_unique<tc::FileTransferPlugin>();
        const auto generation = g_wsServer.Generation();
        if (plugin->Create([generation](const std::string& data, bool priority) {
                return g_wsServer.SendBinary(data.data(), data.size(), generation, priority);
            })) g_filePlugin = std::move(plugin);
    });

    g_notificationRelay.SetSendToPcHandler([](const uint8_t* data, size_t len, uint64_t generation, bool status) {
        return g_wsServer.SendBinary(data, len, generation, status);
    });

    return JNI_VERSION_1_6;
}

// ---------------------------------------------------------------------------
// com.genymobile.scrcpy.NativeBridge
// ---------------------------------------------------------------------------

extern "C" JNIEXPORT jstring JNICALL
Java_com_genymobile_scrcpy_NativeBridge_echo(JNIEnv *env, jclass /* clazz */,
                                              jstring input) {
    std::string s = JniHelper::AsString(env, input);
    std::string result = scrcpy::TestNative::Echo(s);
    LOGI("echo: '%s' -> '%s'", s.c_str(), result.c_str());
    return JniHelper::FromString(env, result);
}

extern "C" JNIEXPORT jstring JNICALL
Java_com_genymobile_scrcpy_NativeBridge_getVersion(JNIEnv *env,
                                                    jclass /* clazz */) {
    std::string version = scrcpy::TestNative::GetVersion();
    LOGI("getVersion: %s", version.c_str());
    return JniHelper::FromString(env, version);
}

extern "C" JNIEXPORT jint JNICALL
Java_com_genymobile_scrcpy_NativeBridge_add(JNIEnv * /* env */,
                                             jclass /* clazz */, jint a,
                                             jint b) {
    int result = scrcpy::TestNative::Add(a, b);
    LOGI("add: %d + %d = %d", a, b, result);
    return result;
}

extern "C" JNIEXPORT jstring JNICALL
Java_com_genymobile_scrcpy_NativeBridge_process(JNIEnv *env,
                                                 jclass /* clazz */,
                                                 jstring input) {
    std::string s = JniHelper::AsString(env, input);
    std::string result = scrcpy::TestNative::Process(s);
    LOGI("process: '%s' -> '%s'", s.c_str(), result.c_str());
    return JniHelper::FromString(env, result);
}

// ---------------------------------------------------------------------------
// HTTP server
// ---------------------------------------------------------------------------

extern "C" JNIEXPORT jboolean JNICALL
Java_com_genymobile_scrcpy_NativeBridge_startHttpServer(JNIEnv * /*env*/,
                                                         jclass /*clazz*/,
                                                         jint port) {
    bool ok = g_httpServer.Start(port);
    LOGI("startHttpServer(%d): %s", port, ok ? "started" : "failed");
    return ok ? JNI_TRUE : JNI_FALSE;
}

extern "C" JNIEXPORT void JNICALL
Java_com_genymobile_scrcpy_NativeBridge_stopHttpServer(JNIEnv * /*env*/,
                                                        jclass /*clazz*/) {
    LOGI("stopHttpServer");
    g_httpServer.Stop();
}

extern "C" JNIEXPORT jboolean JNICALL
Java_com_genymobile_scrcpy_NativeBridge_isHttpServerRunning(
    JNIEnv * /*env*/, jclass /*clazz*/) {
    return g_httpServer.IsRunning() ? JNI_TRUE : JNI_FALSE;
}

// ---------------------------------------------------------------------------
// Poco WebSocket server
// ---------------------------------------------------------------------------

extern "C" JNIEXPORT jboolean JNICALL
Java_com_genymobile_scrcpy_NativeBridge_startWebSocketServerV3(
        JNIEnv *env, jclass, jint port, jstring session, jboolean notifications) {
    if (!session) return JNI_FALSE;
    const char *chars = env->GetStringUTFChars(session, nullptr);
    if (!chars) return JNI_FALSE;
    std::string secret(chars);
    env->ReleaseStringUTFChars(session, chars);
    if (secret.size() != 160 || g_wsServer.IsRunning()) return JNI_FALSE;
    g_notificationRelay.SetSessionToken(secret.substr(64));
    if (notifications) g_notificationRelay.Start();
    if (!g_wsServer.Start(port, secret.substr(0, 64))) {
        g_notificationRelay.ClearSession();
        return JNI_FALSE;
    }
    return JNI_TRUE;
}

extern "C" JNIEXPORT void JNICALL
Java_com_genymobile_scrcpy_NativeBridge_stopWebSocketServer(
    JNIEnv * /*env*/, jclass /*clazz*/) {
    LOGI("stopWebSocketServer");
    g_wsServer.Stop();
    g_notificationRelay.ClearSession();
}

extern "C" JNIEXPORT jboolean JNICALL
Java_com_genymobile_scrcpy_NativeBridge_isWebSocketServerRunning(
    JNIEnv * /*env*/, jclass /*clazz*/) {
    return g_wsServer.IsRunning() ? JNI_TRUE : JNI_FALSE;
}
