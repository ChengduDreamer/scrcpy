#ifndef NOTIFICATION_RELAY_H
#define NOTIFICATION_RELAY_H

#include <atomic>
#include <cstdint>
#include <cstddef>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include <Poco/Net/ServerSocket.h>
#include <Poco/Net/StreamSocket.h>

namespace scrcpy {

// The APK authenticates on loopback. A separate PC session receives sanitized
// status and confirmed events only. The control reader serializes Start/Stop.
class NotificationRelay {
public:
    using SendToPcHandler = std::function<bool(const uint8_t*, size_t, uint64_t, bool)>;

    static constexpr int kDefaultPort = 29748;
    static constexpr size_t kMaxFrameSize = 64 * 1024;  // single frame cap
    static constexpr const char* kTokenFilePath = "/data/local/tmp/originpixel_agent_token";

    NotificationRelay();
    ~NotificationRelay();

    bool Start(int port = kDefaultPort);
    void Stop();
    bool IsRunning() const;

    // True once an agent APK is connected AND handshake-verified.
    bool HasAgent() const;

    void SetSessionToken(std::string token);
    void ClearSession();
    void SetChannel(uint64_t generation);
    void SetEnabled(bool enabled, uint64_t request);

    void SetSendToPcHandler(SendToPcHandler handler);

private:
    void AcceptLoop();
    void ClientLoop(Poco::Net::StreamSocket socket);

    bool ReadExact(Poco::Net::StreamSocket& socket, uint8_t* buf, size_t len);
    bool ReadFrame(Poco::Net::StreamSocket& socket, std::vector<uint8_t>& out);
    bool VerifyHandshake(const uint8_t* data, size_t len, std::string& agentVersionOut);
    std::string ReadTokenFile();

    void PublishStateLocked();
    void SendControlLocked();

    std::atomic<bool> m_running{false};

    std::unique_ptr<Poco::Net::ServerSocket> m_listenSocket;
    std::thread m_acceptThread;

    mutable std::mutex m_clientMutex;
    std::optional<Poco::Net::StreamSocket> m_clientSocket;
    std::atomic<bool> m_clientAuthed{false};

    SendToPcHandler m_sendToPc;

    std::string m_sessionToken;
    std::string m_agentVersion;
    uint64_t m_pcGeneration = 0;
    uint64_t m_pcRequest = 0;
    uint64_t m_revision = 0;      // last command sent to the APK
    uint64_t m_stateRevision = 0; // each transition, including an APK-local pause
    bool m_enabled = false;
    bool m_confirmed = false;
    bool m_reporting = false;
    bool m_appOnly = false;
};

}  // namespace scrcpy

#endif  // NOTIFICATION_RELAY_H
