// media-pipe daemon: bridges the SMTC DLL inside the Amazon Music bottle to MPRIS.
//
// Listens on 127.0.0.1:47821 (MEDIA_PIPE_PORT overrides) for the DLL's line
// protocol (see src/smtc/dllmain.cpp, IpcClient) and exposes the state as
// org.mpris.MediaPlayer2.amazonmusic on the session bus. MPRIS commands go back
// to the DLL as "button" lines.
//
// One thread, one poll() loop over the listening socket, the client sockets, the
// D-Bus connection and a signalfd; no locks.

#include "mpris-adaptor.h"

#include <sdbus-c++/sdbus-c++.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <signal.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <unistd.h>

#include <array>
#include <cerrno>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace {

constexpr const char* kBusName = "org.mpris.MediaPlayer2.amazonmusic";
constexpr const char* kObjectPath = "/org/mpris/MediaPlayer2";
constexpr unsigned short kDefaultPort = 47821;

void log(const char* fmt, ...)
{
    timespec ts{};
    clock_gettime(CLOCK_REALTIME, &ts);
    tm local{};
    localtime_r(&ts.tv_sec, &local);
    std::fprintf(stderr, "%02d:%02d:%02d.%03ld ", local.tm_hour, local.tm_min, local.tm_sec, ts.tv_nsec / 1000000);
    va_list args;
    va_start(args, fmt);
    std::vfprintf(stderr, fmt, args);
    va_end(args);
    std::fputc('\n', stderr);
}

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

// ---------------------------------------------------------------------------
// Player state as reported by the SMTC DLL

struct PlayerState {
    std::string status = "Stopped"; // MPRIS spelling: Playing, Paused, Stopped
    bool can_play = false;
    bool can_pause = false;
    bool can_stop = false;
    bool can_previous = false;
    bool can_next = false;
    std::string title;
    std::string artist;
    std::string album_artist;
    unsigned track_number = 0; // bumped when title/artist change, used for mpris:trackid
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
    // TODO: Seek/SetPosition need the CDP connection; SMTC carries no timeline.
    void Seek(const int64_t&) override {}
    void SetPosition(const sdbus::ObjectPath&, const int64_t&) override {}
    void OpenUri(const std::string&) override {}

    std::string PlaybackStatus() override { return m_state.status; }
    double Rate() override { return 1.0; }
    void Rate(const double&) override {}
    std::map<std::string, sdbus::Variant> Metadata() override
    {
        std::map<std::string, sdbus::Variant> meta;
        meta["mpris:trackid"] = sdbus::Variant{
            sdbus::ObjectPath{"/org/mpris/MediaPlayer2/track/" + std::to_string(m_state.track_number)}};
        if (!m_state.title.empty())
            meta["xesam:title"] = sdbus::Variant{m_state.title};
        if (!m_state.artist.empty())
            meta["xesam:artist"] = sdbus::Variant{std::vector<std::string>{m_state.artist}};
        if (!m_state.album_artist.empty())
            meta["xesam:albumArtist"] = sdbus::Variant{std::vector<std::string>{m_state.album_artist}};
        return meta;
    }
    double Volume() override { return 1.0; }
    void Volume(const double&) override {}
    int64_t Position() override { return 0; }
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
    Daemon(sdbus::IConnection& bus, int listen_fd, int signal_fd)
        : m_bus(bus),
          m_listen_fd(listen_fd),
          m_signal_fd(signal_fd),
          m_mpris(bus, m_state, [this](const char* button) { send_button(button); })
    {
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
            const size_t first_client = fds.size();
            for (const Client& c : m_clients)
                fds.push_back({c.fd, static_cast<short>(POLLIN | (c.out.empty() ? 0 : POLLOUT)), 0});

            if (poll(fds.data(), fds.size(), bus.getPollTimeout()) < 0) {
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
            const unsigned next_track = m_state.track_number + 1;
            m_state = PlayerState{};
            m_state.track_number = next_track;
            release_name();
        }
    }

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
                acquire_name();
            }
            return;
        }
        if (c.fd != m_smtc_fd) {
            log("client %d: \"%s\" before hello smtc, ignored", c.fd, line.c_str());
            return;
        }

        if (cmd == "status" && f.size() >= 2) {
            const std::string& s = f[1];
            // Changing is transient (between tracks); keep the previous status for it.
            std::string mpris = s == "Playing" ? "Playing" : s == "Paused" ? "Paused" : s == "Changing" ? m_state.status : "Stopped";
            log("status %s -> %s", s.c_str(), mpris.c_str());
            if (mpris != m_state.status) {
                m_state.status = mpris;
                m_mpris.player_changed({sdbus::PropertyName{"PlaybackStatus"}});
            }
        } else if (cmd == "enabled" && f.size() >= 6) {
            m_state.can_play = f[1] == "1";
            m_state.can_pause = f[2] == "1";
            m_state.can_stop = f[3] == "1";
            m_state.can_previous = f[4] == "1";
            m_state.can_next = f[5] == "1";
            m_mpris.player_changed({sdbus::PropertyName{"CanPlay"}, sdbus::PropertyName{"CanPause"},
                                    sdbus::PropertyName{"CanGoPrevious"}, sdbus::PropertyName{"CanGoNext"}});
        } else if (cmd == "update" && f.size() >= 5) {
            // TODO: SMTC often leaves title or artist empty (measured). Merge with the
            // CDP store and the toast data once those sources exist; for now the
            // update is taken as is.
            if (f[2] != m_state.title || f[3] != m_state.artist)
                ++m_state.track_number;
            m_state.title = f[2];
            m_state.artist = f[3];
            m_state.album_artist = f[4];
            log("update title=\"%s\" artist=\"%s\"", m_state.title.c_str(), m_state.artist.c_str());
            m_mpris.player_changed({sdbus::PropertyName{"Metadata"}});
        } else {
            log("client %d: unknown line \"%s\"", c.fd, line.c_str());
        }
    }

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
    PlayerState m_state;
    Mpris m_mpris;
    std::vector<Client> m_clients;
    int m_smtc_fd = -1;
    bool m_has_name = false;
    bool m_quit = false;
};

unsigned short port_from_env()
{
    if (const char* env = std::getenv("MEDIA_PIPE_PORT")) {
        long value = std::strtol(env, nullptr, 10);
        if (value > 0 && value < 65536)
            return static_cast<unsigned short>(value);
        log("MEDIA_PIPE_PORT=\"%s\" invalid, using %u", env, kDefaultPort);
    }
    return kDefaultPort;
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

} // namespace

int main()
{
    // SIGINT/SIGTERM through the poll loop, so the bus name is released cleanly.
    sigset_t signals;
    sigemptyset(&signals);
    sigaddset(&signals, SIGINT);
    sigaddset(&signals, SIGTERM);
    sigprocmask(SIG_BLOCK, &signals, nullptr);
    int signal_fd = signalfd(-1, &signals, SFD_CLOEXEC);

    const unsigned short port = port_from_env();
    int listen_fd = open_listener(port);
    if (listen_fd < 0) {
        log("cannot listen on 127.0.0.1:%u: %s", port, std::strerror(errno));
        return 1;
    }
    log("listening on 127.0.0.1:%u", port);

    try {
        auto bus = sdbus::createSessionBusConnection();
        Daemon daemon(*bus, listen_fd, signal_fd);
        daemon.run();
    } catch (const sdbus::Error& e) {
        log("%s: %s", e.getName().c_str(), e.getMessage().c_str());
        return 1;
    }
    close(listen_fd);
    close(signal_fd);
    return 0;
}
