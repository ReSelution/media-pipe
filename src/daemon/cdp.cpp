#include "cdp.hpp"

#include "log.hpp"

#include <nlohmann/json.hpp>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>

namespace {

using json = nlohmann::json;

// Evaluated in the page for every snapshot. Finds the Vuex store once (cached on
// window) and returns the player state as a JSON string. Store layout measured on
// Amazon Music 9.5.2.2478 (.exe) under Wine; see the CDP notes in the commit log.
constexpr const char* kReaderScript = R"JS(
(function () {
  var s = window.__mediaPipeStore;
  if (!s || !s.state || !s.state.player) {
    s = null;
    var all = document.querySelectorAll('*');
    for (var i = 0; i < all.length; i++) {
      var vm = all[i].__vue__;
      if (vm && vm.$store && vm.$store.state && vm.$store.state.player) { s = vm.$store; break; }
    }
    window.__mediaPipeStore = s;
  }
  if (!s) return JSON.stringify({ ready: false });
  function num(v) { return (typeof v === 'number' && isFinite(v)) ? v : null; }
  var p = s.state.player, m = p.model || {};
  var t = (m.currentPlayable && m.currentPlayable.track) || {};
  // model.duration is in ms once the audio has loaded, but right after a track
  // change it briefly holds seconds (measured: 192 then 191513, 232 then 232313).
  // No real track is shorter than 3.6 s, so smaller values are taken as seconds.
  var duration = num(m.duration);
  if (duration !== null && duration > 0 && duration < 3600) duration *= 1000;
  // TODO: the unit of track.duration is unmeasured; this fallback assumes seconds.
  if (!duration && num(t.duration) !== null) duration = t.duration * 1000;
  return JSON.stringify({
    ready: true,
    state: m.state || '',
    asin: t.asin || '',
    title: t.title || '',
    artist: (t.artist && t.artist.name) || '',
    album: (t.album && t.album.name) || '',
    art: (t.album && t.album.image) || '',
    duration: duration,
    position: p.progress ? num(p.progress.currentTime) : null
  });
})()
)JS";

// Evaluated with awaitPromise: resolves once a seek inside the app has finished
// and returns the new position as a JSON string. Measured on 2026-12-06 with a
// store.subscribe() recorder: every seek is a run of "player/updateModel"
// mutations, first with seekToPosition set (and isSeeking true), then one with
// seekToPosition null and isSeeking false, after which progress.currentTime holds
// the target. Play, pause and track changes never set either field.
// One shared promise per page: a wait left over from an earlier connection is
// reused instead of stacking up subscribers.
constexpr const char* kSeekWaitScript = R"JS(
(function () {
  var s = window.__mediaPipeStore;
  if (!s || !s.state || !s.state.player) return Promise.reject(new Error('store not cached'));
  if (window.__mediaPipeSeekWait) return window.__mediaPipeSeekWait;
  window.__mediaPipeSeekWait = new Promise(function (resolve) {
    var seeking = false, unsubscribe = null;
    unsubscribe = s.subscribe(function (mutation, state) {
      if (mutation.type !== 'player/updateModel') return;
      var m = state.player.model || {};
      if (m.isSeeking || (m.seekToPosition !== null && m.seekToPosition !== undefined)) { seeking = true; return; }
      if (!seeking) return;
      if (typeof unsubscribe === 'function') unsubscribe();
      window.__mediaPipeSeekWait = null;
      var p = state.player.progress;
      resolve(JSON.stringify({ position: p && typeof p.currentTime === 'number' ? p.currentTime : null }));
    });
  });
  return window.__mediaPipeSeekWait;
})()
)JS";

int connect_local(unsigned short port)
{
    int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0)
        return -1;
    timeval timeout{1, 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof timeout);
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof timeout);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof addr) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

bool send_all(int fd, const std::string& data)
{
    size_t sent = 0;
    while (sent < data.size()) {
        ssize_t n = send(fd, data.data() + sent, data.size() - sent, MSG_NOSIGNAL);
        if (n <= 0)
            return false;
        sent += static_cast<size_t>(n);
    }
    return true;
}

// Reads an HTTP response head; returns it and leaves any bytes after it in rest.
std::optional<std::string> read_http_head(int fd, std::string& rest)
{
    std::string buf;
    char chunk[4096];
    while (buf.find("\r\n\r\n") == std::string::npos) {
        ssize_t n = recv(fd, chunk, sizeof chunk, 0);
        if (n <= 0 || buf.size() > 65536)
            return std::nullopt;
        buf.append(chunk, static_cast<size_t>(n));
    }
    size_t end = buf.find("\r\n\r\n") + 4;
    rest = buf.substr(end);
    return buf.substr(0, end);
}

std::optional<std::string> http_get(unsigned short port, const std::string& path)
{
    int fd = connect_local(port);
    if (fd < 0)
        return std::nullopt;
    std::string request = "GET " + path + " HTTP/1.1\r\nHost: 127.0.0.1:" + std::to_string(port) + "\r\n\r\n";
    std::string body;
    std::optional<std::string> head;
    if (send_all(fd, request))
        head = read_http_head(fd, body);
    if (head) {
        // Chromium's DevTools HTTP server always sends Content-Length.
        size_t length = 0;
        if (size_t p = head->find("Content-Length:"); p != std::string::npos)
            length = std::strtoul(head->c_str() + p + 15, nullptr, 10);
        char chunk[4096];
        while (body.size() < length) {
            ssize_t n = recv(fd, chunk, sizeof chunk, 0);
            if (n <= 0)
                break;
            body.append(chunk, static_cast<size_t>(n));
        }
        if (body.size() < length || head->compare(0, 12, "HTTP/1.1 200") != 0)
            head.reset();
    }
    close(fd);
    if (!head)
        return std::nullopt;
    return body;
}

std::string base64(const unsigned char* data, size_t size)
{
    static const char table[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    for (size_t i = 0; i < size; i += 3) {
        uint32_t v = static_cast<uint32_t>(data[i]) << 16;
        if (i + 1 < size)
            v |= static_cast<uint32_t>(data[i + 1]) << 8;
        if (i + 2 < size)
            v |= data[i + 2];
        out += table[(v >> 18) & 63];
        out += table[(v >> 12) & 63];
        out += i + 1 < size ? table[(v >> 6) & 63] : '=';
        out += i + 2 < size ? table[v & 63] : '=';
    }
    return out;
}

void random_bytes(unsigned char* out, size_t size)
{
    // getrandom without flags blocks only before the entropy pool is initialised.
    if (getrandom(out, size, 0) != static_cast<ssize_t>(size))
        for (size_t i = 0; i < size; ++i)
            out[i] = static_cast<unsigned char>(std::rand());
}

std::optional<int64_t> optional_int(const json& j, const char* key)
{
    auto it = j.find(key);
    if (it == j.end() || !it->is_number())
        return std::nullopt;
    return static_cast<int64_t>(it->get<double>());
}

} // namespace

void CdpClient::set_port(unsigned short port)
{
    if (port == m_port)
        return;
    disconnect();
    m_port = port;
    log("cdp: port %u%s", port, port == 0 ? " (disabled)" : "");
}

bool CdpClient::connect_page()
{
    std::optional<std::string> list = http_get(m_port, "/json/list");
    if (!list) {
        log("cdp: no DevTools server on 127.0.0.1:%u", m_port);
        return false;
    }

    std::string ws_url;
    try {
        for (const json& target : json::parse(*list)) {
            if (target.value("type", "") == "page" && target.value("url", "").find("#/") != std::string::npos) {
                ws_url = target.value("webSocketDebuggerUrl", "");
                break;
            }
        }
    } catch (const json::exception& e) {
        log("cdp: /json/list: %s", e.what());
        return false;
    }
    if (ws_url.empty()) {
        log("cdp: page not routed yet");
        return false;
    }

    // ws://127.0.0.1:PORT/devtools/page/ID -> /devtools/page/ID
    size_t path_start = ws_url.find('/', std::strlen("ws://"));
    if (ws_url.compare(0, 5, "ws://") != 0 || path_start == std::string::npos) {
        log("cdp: unexpected websocket url %s", ws_url.c_str());
        return false;
    }
    std::string path = ws_url.substr(path_start);

    int fd = connect_local(m_port);
    if (fd < 0)
        return false;
    unsigned char key[16];
    random_bytes(key, sizeof key);
    // Sec-WebSocket-Accept is not verified: that needs SHA-1 and guards only
    // against a server that is not speaking WebSocket, which a 101 already rules out.
    std::string request = "GET " + path + " HTTP/1.1\r\nHost: 127.0.0.1:" + std::to_string(m_port) +
                          "\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Key: " +
                          base64(key, sizeof key) + "\r\nSec-WebSocket-Version: 13\r\n\r\n";
    std::string rest;
    std::optional<std::string> head;
    if (send_all(fd, request))
        head = read_http_head(fd, rest);
    if (!head || head->compare(0, 12, "HTTP/1.1 101") != 0) {
        log("cdp: websocket handshake failed");
        close(fd);
        return false;
    }
    m_fd = fd;
    m_in = rest;
    m_message.clear();
    log("cdp: connected to %s", path.c_str());
    return true;
}

bool CdpClient::request_snapshot()
{
    if (m_port == 0)
        return false;
    if (m_pending_id != 0)
        return true; // the reply in flight will do
    if (m_fd < 0 && !connect_page())
        return false;

    m_pending_id = m_next_id++;
    return send_evaluate(m_pending_id, kReaderScript, false);
}

bool CdpClient::send_evaluate(int id, const char* script, bool await_promise)
{
    json params = {{"expression", script}, {"returnByValue", true}};
    if (await_promise)
        params["awaitPromise"] = true;
    json command = {{"id", id}, {"method", "Runtime.evaluate"}, {"params", std::move(params)}};
    if (!send_frame(0x1, command.dump())) {
        log("cdp: send failed");
        disconnect();
        return false;
    }
    return true;
}

void CdpClient::arm_seek_wait()
{
    if (m_seek_id != 0 || m_fd < 0)
        return;
    m_seek_id = m_next_id++;
    if (!send_evaluate(m_seek_id, kSeekWaitScript, true))
        m_seek_id = 0;
}

void CdpClient::handle_seek_reply(const json& reply)
{
    m_seek_id = 0;
    std::optional<int64_t> position;
    try {
        if (reply.contains("error")) {
            log("cdp: seek wait error %s", reply["error"].dump().c_str());
        } else if (reply["result"].contains("exceptionDetails")) {
            // E.g. the page reloaded; the next snapshot arms a new wait.
            log("cdp: seek wait ended %s", reply["result"]["exceptionDetails"].dump().c_str());
        } else {
            position = optional_int(json::parse(reply["result"]["result"].value("value", "{}")), "position");
        }
    } catch (const json::exception& e) {
        log("cdp: unexpected seek reply: %s", e.what());
    }
    if (!position)
        return;
    arm_seek_wait();
    if (m_on_seek)
        m_on_seek(*position);
}

bool CdpClient::send_frame(unsigned char opcode, const std::string& payload)
{
    // Client frames must be masked (RFC 6455, 5.3).
    std::string frame;
    frame += static_cast<char>(0x80 | opcode); // FIN
    const size_t size = payload.size();
    if (size < 126) {
        frame += static_cast<char>(0x80 | size);
    } else if (size <= 0xFFFF) {
        frame += static_cast<char>(0x80 | 126);
        frame += static_cast<char>(size >> 8);
        frame += static_cast<char>(size & 0xFF);
    } else {
        frame += static_cast<char>(0x80 | 127);
        for (int shift = 56; shift >= 0; shift -= 8)
            frame += static_cast<char>((static_cast<uint64_t>(size) >> shift) & 0xFF);
    }
    unsigned char mask[4];
    random_bytes(mask, sizeof mask);
    frame.append(reinterpret_cast<const char*>(mask), sizeof mask);
    for (size_t i = 0; i < size; ++i)
        frame += static_cast<char>(payload[i] ^ mask[i % 4]);
    return send_all(m_fd, frame);
}

void CdpClient::on_readable()
{
    char chunk[65536];
    for (;;) {
        ssize_t n = recv(m_fd, chunk, sizeof chunk, MSG_DONTWAIT);
        if (n > 0) {
            m_in.append(chunk, static_cast<size_t>(n));
            continue;
        }
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
            break;
        log("cdp: connection closed");
        disconnect();
        return;
    }

    // Parse complete frames. Server frames are never masked.
    for (;;) {
        if (m_in.size() < 2)
            return;
        const auto* b = reinterpret_cast<const unsigned char*>(m_in.data());
        const bool fin = b[0] & 0x80;
        const unsigned char opcode = b[0] & 0x0F;
        uint64_t size = b[1] & 0x7F;
        size_t header = 2;
        if (size == 126) {
            if (m_in.size() < 4)
                return;
            size = (static_cast<uint64_t>(b[2]) << 8) | b[3];
            header = 4;
        } else if (size == 127) {
            if (m_in.size() < 10)
                return;
            size = 0;
            for (int i = 0; i < 8; ++i)
                size = (size << 8) | b[2 + i];
            header = 10;
        }
        if (b[1] & 0x80)
            header += 4; // a masked server frame violates the RFC; skip the key anyway
        if (m_in.size() < header + size)
            return;
        std::string payload = m_in.substr(header, size);
        m_in.erase(0, header + size);

        switch (opcode) {
        case 0x0: // continuation
        case 0x1: // text
        case 0x2: // binary
            m_message += payload;
            if (fin) {
                std::string message;
                message.swap(m_message);
                handle_message(message);
                if (m_fd < 0)
                    return; // handler disconnected
            }
            break;
        case 0x8:
            log("cdp: server closed the websocket");
            disconnect();
            return;
        case 0x9:
            send_frame(0xA, payload); // pong
            break;
        default:
            break;
        }
    }
}

void CdpClient::handle_message(const std::string& text)
{
    json reply;
    try {
        reply = json::parse(text);
    } catch (const json::exception& e) {
        log("cdp: bad message: %s", e.what());
        return;
    }
    const int id = reply.value("id", 0);
    if (id != 0 && id == m_seek_id) {
        handle_seek_reply(reply);
        return;
    }
    if (id != m_pending_id || m_pending_id == 0)
        return; // events or stale replies; we enable no domains, so rarely any
    m_pending_id = 0;

    std::optional<CdpSnapshot> snapshot;
    try {
        if (reply.contains("error")) {
            log("cdp: evaluate error %s", reply["error"].dump().c_str());
        } else if (reply["result"].contains("exceptionDetails")) {
            log("cdp: script exception %s", reply["result"]["exceptionDetails"].dump().c_str());
        } else {
            json data = json::parse(reply["result"]["result"].value("value", "{}"));
            if (data.value("ready", false)) {
                CdpSnapshot s;
                s.state = data.value("state", "");
                s.asin = data.value("asin", "");
                s.title = data.value("title", "");
                s.artist = data.value("artist", "");
                s.album = data.value("album", "");
                s.art_url = data.value("art", "");
                s.duration_ms = optional_int(data, "duration");
                s.position_ms = optional_int(data, "position");
                snapshot = std::move(s);
                arm_seek_wait(); // the store is cached on window now
            }
        }
    } catch (const json::exception& e) {
        log("cdp: unexpected reply: %s", e.what());
    }
    m_on_snapshot(std::move(snapshot));
}

void CdpClient::disconnect()
{
    if (m_fd < 0)
        return;
    close(m_fd);
    m_fd = -1;
    m_in.clear();
    m_message.clear();
    const bool was_pending = m_pending_id != 0;
    m_pending_id = 0;
    m_seek_id = 0; // the promise stays in the page and is reused on reconnect
    if (was_pending && m_on_snapshot)
        m_on_snapshot(std::nullopt);
}
