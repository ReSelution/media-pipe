// media-pipe daemon: bridges the SMTC DLL inside the Amazon Music bottle to MPRIS.
//
// Listens on 127.0.0.1:47821 (MEDIA_PIPE_PORT overrides) for the DLL's line
// protocol (see src/smtc/dllmain.cpp, IpcClient) and exposes the state as
// org.mpris.MediaPlayer2.amazonmusic on the session bus. MPRIS commands go back
// to the DLL as "button" lines.
//
// Sources: SMTC (through the DLL) is reliable for playback status, buttons and the
// fact that something changed, but its title/artist are often empty or swapped
// (measured: about 4 of 13 updates correct). When the app runs with
// --remote-debugging-port, every SMTC change triggers one CDP read of the app's
// player store, which supplies the metadata, cover URL, length and position.
// Without CDP the SMTC values are published as they are.
//
// One thread, one poll() loop over the listening socket, the client sockets, the
// CDP websocket, the D-Bus connection and a signalfd; no locks.
//
// Launcher mode, "media-pipe-daemon -- <command...>": the daemon picks a free
// DevTools port, starts <command...> with "--remote-debugging-port=N" appended
// and exits once the command has ended and the app's DLL is gone, so nothing
// keeps running without the app. If another instance already listens, the
// command is just exec'd unchanged (the app forwards a second start to its
// running instance).

#include "cdp.hpp"
#include "log.hpp"
#include "mpris-adaptor.h"

#include <sdbus-c++/sdbus-c++.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace {

using Clock = std::chrono::steady_clock;

constexpr const char* kBusName = "org.mpris.MediaPlayer2.amazonmusic";
constexpr const char* kObjectPath = "/org/mpris/MediaPlayer2";
constexpr unsigned short kDefaultPort = 47821;

// After an SMTC update the store may still show the previous track. Measured
// reaction of SMTC to a button: ~100 ms; the store timing is not measured yet.
constexpr std::chrono::milliseconds kSameTrackRetry{300};
constexpr std::chrono::milliseconds kUnreachableRetry{1000};
constexpr int kMaxRetries = 3;
// A position jump larger than this (store vs. extrapolated) is reported as Seeked.
constexpr int64_t kSeekThresholdMs = 2000;
// Launcher mode: how long to wait for the DLL after the command has ended
// before giving up (e.g. the app failed to start, or the DLL is not installed).
constexpr std::chrono::seconds kNoClientGrace{60};

// Inverse of escape_field() in the DLL: \\ \t \r \n.
std::string unescape_field(const std::string& in)
{
    std::string out;
    out.reserve(in.size());
    for (size_t i = 0; i < in.size(); ++i) {
        if (in[i] != '\\' || i + 1 == in.size()) {
            out += in[i];
            continue;
        }
        switch (in[++i]) {
        case 't': out += '\t'; break;
        case 'r': out += '\r'; break;
        case 'n': out += '\n'; break;
        default: out += in[i]; break;
        }
    }
    return out;
}

std::vector<std::string> split_tabs(const std::string& line)
{
    std::vector<std::string> fields;
    size_t start = 0;
    for (;;) {
        size_t tab = line.find('\t', start);
        fields.push_back(unescape_field(line.substr(start, tab - start)));
        if (tab == std::string::npos)
            return fields;
        start = tab + 1;
    }
}

// Object path elements allow only [A-Za-z0-9_]. ASINs are alphanumeric.
bool valid_path_element(const std::string& s)
{
    return !s.empty() && std::all_of(s.begin(), s.end(), [](char c) {
        return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_';
    });
}

// ---------------------------------------------------------------------------
// Player state as published over MPRIS

struct Metadata {
    std::string title;
    std::string artist;
    std::string album;
    std::string album_artist;
    std::string art_url;
    std::string asin;
    std::optional<int64_t> length_ms;

    bool operator==(const Metadata&) const = default;
};

struct PlayerState {
    std::string status = "Stopped"; // MPRIS spelling: Playing, Paused, Stopped
    bool can_play = false;
    bool can_pause = false;
    bool can_stop = false;
    bool can_previous = false;
    bool can_next = false;
    Metadata meta;
    unsigned track_number = 0; // trackid when there is no ASIN (SMTC-only)

    // Position as last read from the store, and when; extrapolated while playing.
    std::optional<int64_t> position_ms;
    Clock::time_point position_at{};

    int64_t current_position_ms(Clock::time_point now) const
    {
        if (!position_ms)
            return 0;
        int64_t ms = *position_ms;
        if (status == "Playing")
            ms += std::chrono::duration_cast<std::chrono::milliseconds>(now - position_at).count();
        if (meta.length_ms)
            ms = std::min(ms, *meta.length_ms);
        return std::max<int64_t>(ms, 0);
    }
};

// ---------------------------------------------------------------------------
// MPRIS object

class Mpris final
    : public sdbus::AdaptorInterfaces<org::mpris::MediaPlayer2_adaptor, org::mpris::MediaPlayer2::Player_adaptor,
                                      sdbus::Properties_adaptor> {
public:
    using SendButton = std::function<void(const char*)>;

    Mpris(sdbus::IConnection& connection, const PlayerState& state, SendButton send_button)
        : AdaptorInterfaces(connection, sdbus::ObjectPath{kObjectPath}),
          m_state(state),
          m_send_button(std::move(send_button))
    {
        registerAdaptor();
    }
    ~Mpris() { unregisterAdaptor(); }

    void player_changed(const std::vector<sdbus::PropertyName>& names)
    {
        emitPropertiesChangedSignal(org::mpris::MediaPlayer2::Player_adaptor::INTERFACE_NAME, names);
    }

    using Player_adaptor::emitSeeked;

private:
    // org.mpris.MediaPlayer2
    void Raise() override {}
    void Quit() override {}
    bool CanQuit() override { return false; }
    bool CanRaise() override { return false; }
    bool HasTrackList() override { return false; }
    std::string Identity() override { return "Amazon Music"; }
    std::vector<std::string> SupportedUriSchemes() override { return {}; }
    std::vector<std::string> SupportedMimeTypes() override { return {}; }

    // org.mpris.MediaPlayer2.Player
    void Next() override { send("next", m_state.can_next); }
    void Previous() override { send("previous", m_state.can_previous); }
    void Pause() override { send("pause", m_state.can_pause); }
    void Play() override { send("play", m_state.can_play); }
    void Stop() override { send("stop", m_state.can_stop); }
    void PlayPause() override
    {
        if (m_state.status == "Playing")
            Pause();
        else
            Play();
    }
    // TODO: seeking would need a write into the app's store (model.seekToPosition
    // exists but its use is not measured); CanSeek stays false until then.
    void Seek(const int64_t&) override {}
    void SetPosition(const sdbus::ObjectPath&, const int64_t&) override {}
    void OpenUri(const std::string&) override {}

    std::string PlaybackStatus() override { return m_state.status; }
    double Rate() override { return 1.0; }
    void Rate(const double&) override {}
    std::map<std::string, sdbus::Variant> Metadata() override
    {
        const auto& m = m_state.meta;
        std::map<std::string, sdbus::Variant> out;
        std::string id = valid_path_element(m.asin) ? m.asin : std::to_string(m_state.track_number);
        out["mpris:trackid"] = sdbus::Variant{sdbus::ObjectPath{"/org/mpris/MediaPlayer2/track/" + id}};
        if (!m.title.empty())
            out["xesam:title"] = sdbus::Variant{m.title};
        if (!m.artist.empty())
            out["xesam:artist"] = sdbus::Variant{std::vector<std::string>{m.artist}};
        if (!m.album_artist.empty())
            out["xesam:albumArtist"] = sdbus::Variant{std::vector<std::string>{m.album_artist}};
        if (!m.album.empty())
            out["xesam:album"] = sdbus::Variant{m.album};
        if (!m.art_url.empty())
            out["mpris:artUrl"] = sdbus::Variant{m.art_url};
        if (m.length_ms && *m.length_ms > 0)
            out["mpris:length"] = sdbus::Variant{static_cast<int64_t>(*m.length_ms * 1000)};
        return out;
    }
    double Volume() override { return 1.0; }
    void Volume(const double&) override {}
    // MPRIS clients read Position on demand and extrapolate with Rate themselves.
    int64_t Position() override { return m_state.current_position_ms(Clock::now()) * 1000; }
    double MinimumRate() override { return 1.0; }
    double MaximumRate() override { return 1.0; }
    bool CanGoNext() override { return m_state.can_next; }
    bool CanGoPrevious() override { return m_state.can_previous; }
    bool CanPlay() override { return m_state.can_play; }
    bool CanPause() override { return m_state.can_pause; }
    bool CanSeek() override { return false; }
    bool CanControl() override { return true; }

    void send(const char* button, bool allowed)
    {
        // MPRIS says a disabled command is a no-op, not an error.
        if (!allowed) {
            log("mpris: %s ignored (disabled by the app)", button);
            return;
        }
        m_send_button(button);
    }

    const PlayerState& m_state;
    SendButton m_send_button;
};

// ---------------------------------------------------------------------------
// Daemon

struct Client {
    int fd = -1;
    std::string in;
    std::string out;
    std::string kind; // from "hello", e.g. "smtc"
};

class Daemon {
public:
    Daemon(sdbus::IConnection& bus, int listen_fd, int signal_fd, unsigned short default_cdp_port)
        : m_bus(bus),
          m_listen_fd(listen_fd),
          m_signal_fd(signal_fd),
          m_default_cdp_port(default_cdp_port),
          m_mpris(bus, m_state, [this](const char* button) { send_button(button); }),
          m_cdp([this](std::optional<CdpSnapshot> s) { on_snapshot(std::move(s)); },
                [this](int64_t position_ms) { on_seek(position_ms); })
    {
        m_cdp.set_port(m_default_cdp_port);
    }

    // Launcher mode: quit once the started command has ended and no DLL is connected.
    void watch_child(pid_t pid, int pidfd)
    {
        m_child = pid;
        m_child_fd = pidfd;
        m_give_up_at = Clock::now() + kNoClientGrace;
    }

    void run()
    {
        while (!m_quit) {
            sdbus::IConnection::PollData bus = m_bus.getEventLoopPollData();
            std::vector<pollfd> fds;
            fds.push_back({m_listen_fd, POLLIN, 0});
            fds.push_back({m_signal_fd, POLLIN, 0});
            fds.push_back({bus.fd, bus.events, 0});
            fds.push_back({bus.eventFd, POLLIN, 0});
            fds.push_back({m_cdp.fd(), POLLIN, 0}); // fd -1 is ignored by poll()
            fds.push_back({m_child_fd, POLLIN, 0});
            const size_t first_client = fds.size();
            for (const Client& c : m_clients)
                fds.push_back({c.fd, static_cast<short>(POLLIN | (c.out.empty() ? 0 : POLLOUT)), 0});

            int timeout = bus.getPollTimeout();
            if (m_retry_at) {
                auto left = std::chrono::ceil<std::chrono::milliseconds>(*m_retry_at - Clock::now()).count();
                int retry_ms = static_cast<int>(std::max<int64_t>(left, 0));
                timeout = timeout < 0 ? retry_ms : std::min(timeout, retry_ms);
            }
            if (m_child_done && m_smtc_fd < 0) {
                auto left = std::chrono::ceil<std::chrono::milliseconds>(m_give_up_at - Clock::now()).count();
                int give_up_ms = static_cast<int>(std::max<int64_t>(left, 0));
                timeout = timeout < 0 ? give_up_ms : std::min(timeout, give_up_ms);
            }

            if (poll(fds.data(), fds.size(), timeout) < 0) {
                if (errno == EINTR)
                    continue;
                log("poll: %s", std::strerror(errno));
                return;
            }

            if (fds[1].revents & POLLIN) {
                signalfd_siginfo info{};
                if (read(m_signal_fd, &info, sizeof info) == sizeof info)
                    log("signal %u, exiting", info.ssi_signo);
                m_quit = true;
            }
            // Process the bus even without revents: sd-bus timeouts are handled there too.
            while (m_bus.processPendingEvent()) {
            }
            if (fds[4].fd >= 0 && (fds[4].revents & (POLLIN | POLLHUP | POLLERR)))
                m_cdp.on_readable();
            if (m_retry_at && Clock::now() >= *m_retry_at) {
                m_retry_at.reset();
                start_read();
            }
            if (fds[5].fd >= 0 && (fds[5].revents & POLLIN))
                reap_child();
            check_launcher_done();

            // Walk clients back to front so closing one does not shift the others.
            for (size_t i = m_clients.size(); i-- > 0;) {
                const short revents = fds[first_client + i].revents;
                if (revents & (POLLIN | POLLHUP | POLLERR))
                    if (!read_client(m_clients[i])) {
                        close_client(i);
                        continue;
                    }
                if ((revents & POLLOUT) && !flush_client(m_clients[i]))
                    close_client(i);
            }
            if (fds[0].revents & POLLIN)
                accept_client();
        }
        for (size_t i = m_clients.size(); i-- > 0;)
            close_client(i);
    }

private:
    // ---- client sockets ---------------------------------------------------

    void accept_client()
    {
        sockaddr_in peer{};
        socklen_t len = sizeof peer;
        int fd = accept4(m_listen_fd, reinterpret_cast<sockaddr*>(&peer), &len, SOCK_NONBLOCK | SOCK_CLOEXEC);
        if (fd < 0) {
            log("accept: %s", std::strerror(errno));
            return;
        }
        int one = 1;
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
        m_clients.push_back(Client{fd, {}, {}, {}});
        log("client %d connected from port %u", fd, ntohs(peer.sin_port));
    }

    bool read_client(Client& c)
    {
        char buf[4096];
        for (;;) {
            ssize_t n = recv(c.fd, buf, sizeof buf, 0);
            if (n > 0) {
                c.in.append(buf, static_cast<size_t>(n));
                continue;
            }
            if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
                break;
            return false; // EOF or error
        }
        size_t eol;
        while ((eol = c.in.find('\n')) != std::string::npos) {
            std::string line = c.in.substr(0, eol);
            c.in.erase(0, eol + 1);
            if (!line.empty() && line.back() == '\r')
                line.pop_back();
            if (!line.empty())
                handle_line(c, line);
        }
        return true;
    }

    bool flush_client(Client& c)
    {
        while (!c.out.empty()) {
            ssize_t n = send(c.fd, c.out.data(), c.out.size(), MSG_NOSIGNAL);
            if (n > 0) {
                c.out.erase(0, static_cast<size_t>(n));
                continue;
            }
            return n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK);
        }
        return true;
    }

    void close_client(size_t index)
    {
        Client& c = m_clients[index];
        log("client %d (%s) disconnected", c.fd, c.kind.empty() ? "?" : c.kind.c_str());
        const bool was_smtc = c.fd == m_smtc_fd;
        close(c.fd);
        m_clients.erase(m_clients.begin() + static_cast<long>(index));
        if (was_smtc) {
            m_smtc_fd = -1;
            m_cdp.disconnect();
            m_cdp.set_port(m_default_cdp_port);
            m_retry_at.reset();
            m_smtc_pending.reset();
            const unsigned next_track = m_state.track_number + 1;
            m_state = PlayerState{};
            m_state.track_number = next_track;
            release_name();
        }
    }

    // ---- launcher mode ----------------------------------------------------------

    void reap_child()
    {
        int status = 0;
        if (waitpid(m_child, &status, WNOHANG) != m_child)
            return;
        if (WIFEXITED(status))
            log("command exited with %d", WEXITSTATUS(status));
        else
            log("command ended by signal %d", WTERMSIG(status));
        close(m_child_fd);
        m_child_fd = -1;
        m_child_done = true;
    }

    // The command may return before the app has ended (or the app may outlive a
    // wrapper), so both have to be gone: the command, and the DLL's connection.
    // A DLL that never connected is given kNoClientGrace after start.
    void check_launcher_done()
    {
        if (!m_child_done || m_smtc_fd >= 0)
            return;
        if (m_smtc_seen) {
            log("app has ended, exiting");
            m_quit = true;
        } else if (Clock::now() >= m_give_up_at) {
            log("no connection from the app's DLL, exiting");
            m_quit = true;
        }
    }

    // ---- protocol -----------------------------------------------------------

    void handle_line(Client& c, const std::string& line)
    {
        std::vector<std::string> f = split_tabs(line);
        const std::string& cmd = f[0];

        if (cmd == "hello" && f.size() >= 2) {
            c.kind = f[1];
            log("client %d: hello %s%s%s", c.fd, c.kind.c_str(), f.size() >= 3 ? " pid " : "",
                f.size() >= 3 ? f[2].c_str() : "");
            if (c.kind == "smtc") {
                // A second app instance takes over; buttons go to the newest one.
                m_smtc_fd = c.fd;
                m_smtc_seen = true;
                acquire_name();
            }
            return;
        }
        if (c.fd != m_smtc_fd) {
            log("client %d: \"%s\" before hello smtc, ignored", c.fd, line.c_str());
            return;
        }

        if (cmd == "cdp" && f.size() >= 2) {
            long port = std::strtol(f[1].c_str(), nullptr, 10);
            m_cdp.set_port(port > 0 && port < 65536 ? static_cast<unsigned short>(port) : 0);
        } else if (cmd == "status" && f.size() >= 2) {
            handle_status(f[1]);
        } else if (cmd == "enabled" && f.size() >= 6) {
            m_state.can_play = f[1] == "1";
            m_state.can_pause = f[2] == "1";
            m_state.can_stop = f[3] == "1";
            m_state.can_previous = f[4] == "1";
            m_state.can_next = f[5] == "1";
            m_mpris.player_changed({sdbus::PropertyName{"CanPlay"}, sdbus::PropertyName{"CanPause"},
                                    sdbus::PropertyName{"CanGoPrevious"}, sdbus::PropertyName{"CanGoNext"}});
        } else if (cmd == "update" && f.size() >= 5) {
            log("smtc update title=\"%s\" artist=\"%s\"", f[2].c_str(), f[3].c_str());
            Metadata smtc;
            smtc.title = f[2];
            smtc.artist = f[3];
            smtc.album_artist = f[4];
            m_smtc_pending = smtc;
            m_read_reason = ReadReason::Update;
            m_retries_left = kMaxRetries;
            m_asin_before_update = m_state.meta.asin;
            start_read();
        } else {
            log("client %d: unknown line \"%s\"", c.fd, line.c_str());
        }
    }

    void handle_status(const std::string& s)
    {
        // Changing is transient (between tracks); keep the previous status for it.
        std::string next = s == "Playing" ? "Playing" : s == "Paused" ? "Paused" : s == "Changing" ? m_state.status : "Stopped";
        log("status %s -> %s", s.c_str(), next.c_str());
        if (next == m_state.status)
            return;

        // Freeze or restart the extrapolated position at the transition.
        const auto now = Clock::now();
        if (m_state.position_ms)
            m_state.position_ms = m_state.current_position_ms(now);
        m_state.position_at = now;
        m_state.status = next;
        m_mpris.player_changed({sdbus::PropertyName{"PlaybackStatus"}});

        // Resync the position. Not on "Stopped": at startup the page is not routed
        // yet, and attaching that early keeps the app on its splash screen.
        if (next != "Stopped" && m_read_reason == ReadReason::None) {
            m_read_reason = ReadReason::Status;
            m_retries_left = 1;
            start_read();
        }
    }

    // ---- CDP ------------------------------------------------------------------

    enum class ReadReason { None, Update, Status };

    void start_read()
    {
        if (m_cdp.port() == 0) {
            finish_without_cdp();
            return;
        }
        if (m_cdp.request_snapshot())
            return; // reply comes through on_snapshot()
        if (m_retries_left-- > 0) {
            m_retry_at = Clock::now() + kUnreachableRetry;
            return;
        }
        finish_without_cdp();
    }

    void on_snapshot(std::optional<CdpSnapshot> snapshot)
    {
        if (!snapshot) {
            if (m_retries_left-- > 0) {
                m_retry_at = Clock::now() + kUnreachableRetry;
                return;
            }
            finish_without_cdp();
            return;
        }

        // The store may lag behind SMTC: same track as before the update, read again.
        if (m_read_reason == ReadReason::Update && !snapshot->asin.empty() && snapshot->asin == m_asin_before_update &&
            m_retries_left-- > 0) {
            m_retry_at = Clock::now() + kSameTrackRetry;
            return;
        }

        Metadata meta;
        meta.title = snapshot->title;
        meta.artist = snapshot->artist;
        meta.album = snapshot->album;
        meta.art_url = snapshot->art_url;
        meta.asin = snapshot->asin;
        meta.length_ms = snapshot->duration_ms;
        log("cdp: %s \"%s\" / \"%s\" / \"%s\" pos %lld of %lld ms", snapshot->state.c_str(), meta.title.c_str(),
            meta.artist.c_str(), meta.album.c_str(), static_cast<long long>(snapshot->position_ms.value_or(-1)),
            static_cast<long long>(meta.length_ms.value_or(-1)));

        const auto now = Clock::now();
        const bool same_track = meta.asin == m_state.meta.asin;
        if (snapshot->position_ms) {
            const int64_t expected = m_state.current_position_ms(now);
            m_state.position_ms = *snapshot->position_ms;
            m_state.position_at = now;
            if (same_track && std::llabs(expected - *snapshot->position_ms) > kSeekThresholdMs)
                m_mpris.emitSeeked(*snapshot->position_ms * 1000);
        }
        publish_metadata(meta);
        m_smtc_pending.reset();
        m_read_reason = ReadReason::None;
    }

    // A seek inside the app, reported by the pending CDP seek wait.
    void on_seek(int64_t position_ms)
    {
        log("cdp: seek to %lld ms", static_cast<long long>(position_ms));
        m_state.position_ms = position_ms;
        m_state.position_at = Clock::now();
        m_mpris.emitSeeked(position_ms * 1000);
    }

    // CDP off or unreachable: publish what SMTC said, if an update is waiting.
    void finish_without_cdp()
    {
        if (m_smtc_pending) {
            ++m_state.track_number;
            publish_metadata(*m_smtc_pending);
            m_smtc_pending.reset();
        }
        m_read_reason = ReadReason::None;
    }

    void publish_metadata(const Metadata& meta)
    {
        if (meta == m_state.meta)
            return;
        if (meta.asin.empty() || meta.asin != m_state.meta.asin)
            m_state.position_ms = meta.asin.empty() ? std::nullopt : m_state.position_ms;
        m_state.meta = meta;
        m_mpris.player_changed({sdbus::PropertyName{"Metadata"}});
    }

    // ---- buttons / bus name ---------------------------------------------------

    void send_button(const char* button)
    {
        for (Client& c : m_clients) {
            if (c.fd != m_smtc_fd)
                continue;
            log("mpris: button %s", button);
            c.out += std::string("button\t") + button + "\n";
            flush_client(c); // the rest, if any, goes out on POLLOUT
            return;
        }
        log("mpris: button %s, but no app connected", button);
    }

    void acquire_name()
    {
        if (m_has_name)
            return;
        try {
            m_bus.requestName(sdbus::ServiceName{kBusName});
            m_has_name = true;
            log("bus name %s acquired", kBusName);
        } catch (const sdbus::Error& e) {
            log("requestName %s: %s", kBusName, e.getMessage().c_str());
        }
    }

    void release_name()
    {
        if (!m_has_name)
            return;
        try {
            m_bus.releaseName(sdbus::ServiceName{kBusName});
            log("bus name %s released", kBusName);
        } catch (const sdbus::Error& e) {
            log("releaseName %s: %s", kBusName, e.getMessage().c_str());
        }
        m_has_name = false;
    }

    sdbus::IConnection& m_bus;
    int m_listen_fd;
    int m_signal_fd;
    unsigned short m_default_cdp_port;
    PlayerState m_state;
    Mpris m_mpris;
    CdpClient m_cdp;
    std::vector<Client> m_clients;
    int m_smtc_fd = -1;
    bool m_smtc_seen = false; // a DLL has connected at least once
    bool m_has_name = false;
    pid_t m_child = -1;
    int m_child_fd = -1;     // pidfd of the launched command, -1 when none
    bool m_child_done = false;
    Clock::time_point m_give_up_at{};
    bool m_quit = false;

    std::optional<Metadata> m_smtc_pending; // SMTC update not yet published
    ReadReason m_read_reason = ReadReason::None;
    int m_retries_left = 0;
    std::string m_asin_before_update;
    std::optional<Clock::time_point> m_retry_at;
};

unsigned short port_from_env(const char* name, unsigned short fallback)
{
    if (const char* env = std::getenv(name)) {
        long value = std::strtol(env, nullptr, 10);
        if (value >= 0 && value < 65536)
            return static_cast<unsigned short>(value);
        log("%s=\"%s\" invalid, using %u", name, env, fallback);
    }
    return fallback;
}

int open_listener(unsigned short port)
{
    int fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0)
        return -1;
    int one = 1;
    // Lets a restarted daemon bind while old connections sit in TIME_WAIT.
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK); // never reachable from other hosts
    if (bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof addr) < 0 || listen(fd, 4) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

// A port the kernel considers free right now. Another program could take it
// before the app binds it; then CDP stays unreachable and SMTC data is used.
unsigned short free_local_port()
{
    int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0)
        return 0;
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t len = sizeof addr;
    unsigned short port = 0;
    if (bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof addr) == 0 &&
        getsockname(fd, reinterpret_cast<sockaddr*>(&addr), &len) == 0)
        port = ntohs(addr.sin_port);
    close(fd);
    return port;
}

// Starts argv with the signal mask reset (the daemon blocks SIGINT/SIGTERM for
// its signalfd, and a child would inherit that). Returns the pid or -1.
pid_t spawn_command(std::vector<std::string> args)
{
    std::vector<char*> argv;
    for (std::string& a : args)
        argv.push_back(a.data());
    argv.push_back(nullptr);
    posix_spawnattr_t attr;
    posix_spawnattr_init(&attr);
    sigset_t none;
    sigemptyset(&none);
    posix_spawnattr_setsigmask(&attr, &none);
    posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETSIGMASK);
    pid_t pid = -1;
    int err = posix_spawnp(&pid, argv[0], nullptr, &attr, argv.data(), environ);
    posix_spawnattr_destroy(&attr);
    if (err != 0) {
        log("cannot start %s: %s", argv[0], std::strerror(err));
        return -1;
    }
    return pid;
}

} // namespace

int main(int argc, char** argv)
{
    // "-- <command...>": launcher mode, see the comment at the top.
    std::vector<std::string> command;
    if (argc >= 3 && std::strcmp(argv[1], "--") == 0) {
        command.assign(argv + 2, argv + argc);
    } else if (argc > 1) {
        std::fprintf(stderr, "usage: %s [-- command [args...]]\n", argv[0]);
        return 2;
    }

    // SIGINT/SIGTERM through the poll loop, so the bus name is released cleanly.
    sigset_t signals;
    sigemptyset(&signals);
    sigaddset(&signals, SIGINT);
    sigaddset(&signals, SIGTERM);
    sigprocmask(SIG_BLOCK, &signals, nullptr);
    int signal_fd = signalfd(-1, &signals, SFD_CLOEXEC);

    const unsigned short port = port_from_env("MEDIA_PIPE_PORT", kDefaultPort);
    // Normally the DLL reports the app's --remote-debugging-port ("cdp" line); this
    // is only a fallback for an app started without the DLL knowing the port.
    const unsigned short cdp_port = port_from_env("MEDIA_PIPE_CDP_PORT", 0);
    int listen_fd = open_listener(port);
    if (listen_fd < 0 && errno == EADDRINUSE && !command.empty()) {
        // Another instance owns the app; just pass the start on.
        log("already running, starting the command without a daemon");
        sigprocmask(SIG_UNBLOCK, &signals, nullptr);
        std::vector<char*> args;
        for (std::string& a : command)
            args.push_back(a.data());
        args.push_back(nullptr);
        execvp(args[0], args.data());
        log("cannot start %s: %s", args[0], std::strerror(errno));
        return 1;
    }
    if (listen_fd < 0) {
        log("cannot listen on 127.0.0.1:%u: %s", port, std::strerror(errno));
        return 1;
    }
    log("listening on 127.0.0.1:%u", port);

    pid_t child = -1;
    int child_fd = -1;
    if (!command.empty()) {
        if (unsigned short devtools = free_local_port())
            command.push_back("--remote-debugging-port=" + std::to_string(devtools));
        child = spawn_command(command);
        if (child < 0)
            return 1;
        child_fd = static_cast<int>(syscall(SYS_pidfd_open, child, 0));
        if (child_fd < 0) {
            log("pidfd_open: %s", std::strerror(errno));
            return 1;
        }
        log("started %s (pid %d)", command.front().c_str(), child);
    }

    try {
        auto bus = sdbus::createSessionBusConnection();
        Daemon daemon(*bus, listen_fd, signal_fd, cdp_port);
        if (child > 0)
            daemon.watch_child(child, child_fd);
        daemon.run();
    } catch (const sdbus::Error& e) {
        log("%s: %s", e.getName().c_str(), e.getMessage().c_str());
        return 1;
    }
    close(listen_fd);
    close(signal_fd);
    return 0;
}
