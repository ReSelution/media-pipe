#pragma once

// Minimal Chrome DevTools Protocol client for Amazon Music's renderer (CEF 79).
//
// Event driven, no polling: the daemon calls request_snapshot() when the SMTC DLL
// reports a change, and the reply arrives through on_readable() in the daemon's
// poll() loop. Seeking inside the app makes no SMTC call at all, so after each
// snapshot a second Runtime.evaluate with awaitPromise stays pending in the page
// and only answers once the user has seeked (see kSeekWaitScript). Connecting (HTTP /json/list + WebSocket handshake) is synchronous
// with a 1 s timeout; it only talks to 127.0.0.1, where it either answers at once
// or the connection is refused.
//
// Measured with the bridge project's findings (github.com/Fuku856/Amazon-Music-SMTC-Bridge):
// only Runtime.evaluate is used. Enabling CDP domains, bindings or document-start
// scripts leaves the app stuck on its splash screen, and attaching before the
// page has routed (url without "#/") stops the UI from mounting.

#include <nlohmann/json_fwd.hpp>

#include <cstdint>
#include <functional>
#include <optional>
#include <string>

struct CdpSnapshot {
    std::string state; // player model state, e.g. "PLAYING", "PAUSED", "EMPTY"
    std::string asin;  // Amazon's track id; empty when nothing is loaded
    std::string title;
    std::string artist;
    std::string album;
    std::string art_url;
    std::optional<int64_t> duration_ms;
    std::optional<int64_t> position_ms;
};

class CdpClient {
public:
    // nullopt: the store was not found (yet) or the evaluation failed.
    using SnapshotHandler = std::function<void(std::optional<CdpSnapshot>)>;
    // Called with the new position after a seek inside the app.
    using SeekHandler = std::function<void(int64_t position_ms)>;

    CdpClient(SnapshotHandler on_snapshot, SeekHandler on_seek)
        : m_on_snapshot(std::move(on_snapshot)), m_on_seek(std::move(on_seek))
    {
    }
    ~CdpClient()
    {
        // The owner is being destroyed: do not call back into it.
        m_on_snapshot = nullptr;
        m_on_seek = nullptr;
        disconnect();
    }
    CdpClient(const CdpClient&) = delete;
    CdpClient& operator=(const CdpClient&) = delete;

    // 0 disables CDP. Changing the port drops an existing connection.
    void set_port(unsigned short port);
    unsigned short port() const { return m_port; }

    // Connects if needed and sends one evaluation of the reader script.
    // Returns false when no reply will come: CDP disabled, not reachable, or the
    // page has not finished routing yet (the caller may retry later).
    bool request_snapshot();

    bool busy() const { return m_pending_id != 0; }
    int fd() const { return m_fd; }
    // Call on POLLIN/POLLHUP/POLLERR for fd().
    void on_readable();
    void disconnect();

private:
    bool connect_page();
    bool send_frame(unsigned char opcode, const std::string& payload);
    bool send_evaluate(int id, const char* script, bool await_promise);
    void arm_seek_wait();
    void handle_message(const std::string& text);
    void handle_seek_reply(const nlohmann::json& reply);

    SnapshotHandler m_on_snapshot;
    SeekHandler m_on_seek;
    unsigned short m_port = 0;
    int m_fd = -1;
    std::string m_in;      // raw bytes not yet parsed into frames
    std::string m_message; // payload of a fragmented message
    int m_next_id = 1;
    int m_pending_id = 0;
    int m_seek_id = 0; // pending seek wait, 0 when not armed
};
