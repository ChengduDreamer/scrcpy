#include "notification_relay.h"

#include <android/log.h>

#include <Poco/Net/NetException.h>
#include <Poco/Net/SocketAddress.h>

#include <fstream>
#include <cstdio>

#include "mirror_message.pb.h"

#define TAG "scrcpy-notif-relay"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, TAG, __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, TAG, __VA_ARGS__)
#define LOGD(...) __android_log_print(ANDROID_LOG_DEBUG, TAG, __VA_ARGS__)

namespace scrcpy {

NotificationRelay::NotificationRelay() {}

NotificationRelay::~NotificationRelay() { Stop(); }

void NotificationRelay::SetSessionToken(std::string token) {
    m_sessionToken = std::move(token);
}

void NotificationRelay::ClearSession() {
    Stop();
    if (m_sessionToken.size() == 96 && ReadTokenFile() == m_sessionToken.substr(0, 32)) {
        std::remove(kTokenFilePath);
    }
    m_sessionToken.clear();
}

bool NotificationRelay::Start(int port) {
    if (m_running) return true;
    if (m_sessionToken.size() != 96) return false;
    try {
        m_listenSocket = std::make_unique<Poco::Net::ServerSocket>(
            Poco::Net::SocketAddress("127.0.0.1", static_cast<Poco::UInt16>(port)));
        m_running = true;
        m_acceptThread = std::thread(&NotificationRelay::AcceptLoop, this);
        return true;
    } catch (const std::exception&) {
        m_running = false;
        m_listenSocket.reset();
        LOGW("Notification relay unavailable");
        return false;
    }
}

void NotificationRelay::Stop() {
    m_running = false;
    {
        std::lock_guard lock(m_clientMutex);
        m_enabled = false;
        m_reporting = false;
        if (m_clientSocket) {
            try { m_clientSocket->shutdown(); } catch (...) {}
        }
    }
    if (m_acceptThread.joinable()) m_acceptThread.join();
    m_listenSocket.reset();
}

bool NotificationRelay::IsRunning() const { return m_running; }
bool NotificationRelay::HasAgent() const { return m_clientAuthed; }

void NotificationRelay::SetSendToPcHandler(SendToPcHandler handler) {
    m_sendToPc = std::move(handler);
}

void NotificationRelay::SetChannel(uint64_t generation) {
    std::lock_guard lock(m_clientMutex);
    m_pcGeneration = generation;
    m_pcRequest = 0;
    m_enabled = false; // every PC connection must opt in again
    SendControlLocked();
    PublishStateLocked();
}

void NotificationRelay::SetEnabled(bool enabled, uint64_t request) {
    if (enabled && !Start()) {
        std::lock_guard lock(m_clientMutex);
        m_pcRequest = request;
        PublishStateLocked();
        return;
    }
    {
        std::lock_guard lock(m_clientMutex);
        m_pcRequest = request;
        m_enabled = enabled && m_pcGeneration != 0;
        SendControlLocked();
        PublishStateLocked();
    }
    if (!enabled) Stop();
}

void NotificationRelay::AcceptLoop() {
    // Only a disconnected agent can be replaced. A failed local handshake
    // must not evict a verified assistant.
    while (m_running) {
        try {
            if (!m_listenSocket->poll(Poco::Timespan(0, 200000), Poco::Net::Socket::SELECT_READ)) continue;
            auto socket = m_listenSocket->acceptConnection();
            socket.setSendTimeout(Poco::Timespan(0, 500000));
            socket.setReceiveTimeout(Poco::Timespan(2, 0));
            {
                std::lock_guard lock(m_clientMutex);
                if (!m_running) return;
                m_clientSocket = socket;
            }
            ClientLoop(socket);
        } catch (const std::exception&) {
            if (m_running) LOGW("Assistant disconnected");
        }
        std::lock_guard lock(m_clientMutex);
        m_clientAuthed = false;
        m_agentVersion.clear();
        m_confirmed = m_reporting = m_appOnly = false;
        m_clientSocket.reset();
        PublishStateLocked();
    }
}

void NotificationRelay::ClientLoop(Poco::Net::StreamSocket socket) {
    std::vector<uint8_t> frame;
    std::string version;
    if (!ReadFrame(socket, frame) || !VerifyHandshake(frame.data(), frame.size(), version)) return;
    {
        std::lock_guard lock(m_clientMutex);
        if (!m_running) return;
        m_clientAuthed = true;
        m_agentVersion = version;
        SendControlLocked(); // also covers APK connecting after PC
        PublishStateLocked();
    }
    while (m_running) {
        if (!socket.poll(Poco::Timespan(0, 200000), Poco::Net::Socket::SELECT_READ)) continue;
        if (!ReadFrame(socket, frame)) break;
        tc::Message msg;
        if (!msg.ParseFromArray(frame.data(), static_cast<int>(frame.size()))) break;
        std::lock_guard lock(m_clientMutex);
        if (msg.send_index() != m_revision || !m_pcGeneration) continue;
        if (msg.type() == tc::kNotificationControl && msg.has_notification_control()) {
            m_confirmed = true;
            m_reporting = m_enabled && msg.notification_control().enable();
            m_appOnly = m_reporting && msg.extra() == "app-only";
            PublishStateLocked();
        } else if (msg.type() == tc::kNotificationEvent && msg.has_notification_event()
                   && m_reporting && m_enabled && m_sendToPc) {
            // Build a fresh envelope. No token or additional payload can leak to the PC.
            tc::Message event;
            event.set_type(tc::kNotificationEvent);
            event.set_send_index(m_stateRevision);
            const auto &source = msg.notification_event();
            // Current helpers replace the Android tag/key with an opaque
            // numeric handle. Do not forward arbitrary tags or unknown fields.
            if (source.key().empty() || source.key().size() > 20
                || source.key().find_first_not_of("0123456789") != std::string::npos) continue;
            auto *result = event.mutable_notification_event();
            result->set_key(source.key());
            result->set_action(source.action());
            if (source.action() == tc::kNotifPosted) {
                result->set_post_time(source.post_time());
                result->set_app_name(source.app_name());
                result->set_package_name(source.package_name());
                if (!m_appOnly) {
                    result->set_title(source.title());
                    result->set_text(source.text());
                }
            } else if (source.action() != tc::kNotifRemoved) {
                continue;
            }
            const auto data = event.SerializeAsString();
            m_sendToPc(reinterpret_cast<const uint8_t*>(data.data()), data.size(), m_pcGeneration, false);
        }
    }
}

void NotificationRelay::PublishStateLocked() {
    if (!m_pcGeneration || !m_sendToPc) return;
    tc::Message status;
    status.set_type(tc::kNotificationHandshake);
    // Control frames can overtake queued events on the WebSocket. Echo the
    // desktop request, and invalidate events from before the last pause.
    status.set_stream_id(std::to_string(m_pcRequest));
    status.set_send_index(++m_stateRevision);
    const char *mode = m_appOnly ? "app-only" : "syncing";
    status.set_extra(!m_clientAuthed ? "offline" : !m_confirmed ? "pending" : m_reporting ? mode : "paused");
    status.mutable_notification_handshake()->set_agent_version(m_agentVersion);
    const auto bytes = status.SerializeAsString();
    m_sendToPc(reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size(), m_pcGeneration, true);
}

void NotificationRelay::SendControlLocked() {
    ++m_revision;
    m_confirmed = m_reporting = m_appOnly = false;
    if (!m_clientAuthed || !m_clientSocket) return;
    tc::Message control;
    control.set_type(tc::kNotificationControl);
    control.set_send_index(m_revision);
    // Only IPC peers see this reply. PublishStateLocked builds fresh
    // messages for the PC and never includes either proof.
    control.set_extra(m_sessionToken.substr(64));
    control.mutable_notification_control()->set_enable(m_enabled);
    const auto data = control.SerializeAsString();
    const auto len = static_cast<uint32_t>(data.size());
    const uint8_t header[] = {uint8_t(len >> 24), uint8_t(len >> 16), uint8_t(len >> 8), uint8_t(len)};
    try {
        if (m_clientSocket->sendBytes(header, 4) == 4
            && m_clientSocket->sendBytes(data.data(), static_cast<int>(len)) == static_cast<int>(len)) return;
    } catch (const std::exception&) {}
    try { m_clientSocket->shutdown(); } catch (...) {}
}

bool NotificationRelay::ReadExact(Poco::Net::StreamSocket& socket, uint8_t* buf, size_t len) {
    size_t received = 0;
    while (received < len) {
        int n = 0;
        try {
            n = socket.receiveBytes(buf + received, static_cast<int>(len - received));
        } catch (const std::exception& e) {
            if (m_running) {
                LOGD("receiveBytes failed: %s", e.what());
            }
            return false;
        }
        if (n <= 0) {
            return false;  // orderly shutdown by peer
        }
        received += static_cast<size_t>(n);
    }
    return true;
}

bool NotificationRelay::ReadFrame(Poco::Net::StreamSocket& socket, std::vector<uint8_t>& out) {
    uint8_t header[4];
    if (!ReadExact(socket, header, sizeof(header))) {
        return false;
    }
    const uint32_t len = (static_cast<uint32_t>(header[0]) << 24) |
                         (static_cast<uint32_t>(header[1]) << 16) |
                         (static_cast<uint32_t>(header[2]) << 8) |
                         (static_cast<uint32_t>(header[3]));
    if (len == 0 || len > kMaxFrameSize) {
        LOGE("Invalid frame length %u (max %zu), closing connection", len, kMaxFrameSize);
        return false;
    }
    out.resize(len);
    return ReadExact(socket, out.data(), len);
}

// ---------------------------------------------------------------------------
// Handshake / token
// ---------------------------------------------------------------------------

std::string NotificationRelay::ReadTokenFile() {
    std::ifstream in(kTokenFilePath, std::ios::binary);
    if (!in) {
        return {};
    }
    char buffer[65];
    in.read(buffer, sizeof buffer);
    std::string token(buffer, static_cast<size_t>(in.gcount()));
    // Tolerate a trailing newline if the token was written with `echo` instead
    // of `echo -n`.
    while (!token.empty() && (token.back() == '\n' || token.back() == '\r')) {
        token.pop_back();
    }
    return token;
}

bool NotificationRelay::VerifyHandshake(const uint8_t* data, size_t len,
                                        std::string& agentVersionOut) {
    tc::Message msg;
    if (!msg.ParseFromArray(data, static_cast<int>(len))) {
        LOGE("First frame is not a valid tc::Message");
        return false;
    }
    if (msg.type() != tc::kNotificationHandshake || !msg.has_notification_handshake()) {
        LOGE("First frame must be kNotificationHandshake, got type=%d",
             static_cast<int>(msg.type()));
        return false;
    }

    const auto &hello = msg.notification_handshake();
    if (m_sessionToken.size() != 96 || hello.token() != m_sessionToken.substr(32, 32)
        || ReadTokenFile() != m_sessionToken.substr(0, 32) || (hello.capabilities() & 3) != 3) return false;
    agentVersionOut = hello.agent_version().substr(0, 32);
    return true;
}

} // namespace scrcpy
