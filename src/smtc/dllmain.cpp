// Replacement for Wine's windows.media.mediacontrol.dll.
//
// Scope is what Amazon Music actually calls (measured with WINEDEBUG=+mediacontrol):
// factory + ISystemMediaTransportControlsInterop::GetForWindow, the Is*Enabled
// setters, PlaybackStatus, ButtonPressed, DisplayUpdater (Type, MusicProperties,
// Update) and MusicProperties (Title, Artist). Everything else returns E_NOTIMPL.
//
// Everything is logged into %TEMP%\media-pipe-smtc.log and forwarded to the
// Linux daemon over TCP (see IpcClient below for the line protocol).
//
// When the app exits, this DLL also ends "Amazon Music Helper.exe", which would
// otherwise keep running in the tray (see terminate_helpers()).

// winsock2.h must come before windows.h, which otherwise pulls in the old winsock.h.
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <tlhelp32.h>
#include <roapi.h>
#include <activation.h>
#include <winstring.h>
#include <wrl.h>
#include <wrl/event.h>
#include <windows.media.h>
#include <SystemMediaTransportControlsInterop.h>

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <map>
#include <string>
#include <vector>

using namespace Microsoft::WRL;
using namespace ABI::Windows::Media;
using ABI::Windows::Foundation::ITypedEventHandler;
using ABI::Windows::Storage::Streams::IRandomAccessStreamReference;

namespace {

// ---------------------------------------------------------------------------
// Logging

SRWLOCK g_log_lock = SRWLOCK_INIT;
FILE* g_log = nullptr;

void log_open()
{
    wchar_t dir[MAX_PATH];
    DWORD n = GetTempPathW(MAX_PATH, dir);
    if (n == 0 || n >= MAX_PATH)
        return;
    std::wstring path = std::wstring(dir) + L"media-pipe-smtc.log";
    g_log = _wfsopen(path.c_str(), L"a", _SH_DENYNO);
}

void log(const char* fmt, ...)
{
    if (!g_log)
        return;
    SYSTEMTIME t;
    GetLocalTime(&t);
    AcquireSRWLockExclusive(&g_log_lock);
    std::fprintf(g_log, "%02u:%02u:%02u.%03u [%5lu] ", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds,
                 GetCurrentThreadId());
    va_list args;
    va_start(args, fmt);
    std::vfprintf(g_log, fmt, args);
    va_end(args);
    std::fputc('\n', g_log);
    std::fflush(g_log);
    ReleaseSRWLockExclusive(&g_log_lock);
}

std::string to_utf8(HSTRING s)
{
    UINT32 len = 0;
    const wchar_t* raw = WindowsGetStringRawBuffer(s, &len);
    if (len == 0)
        return {};
    int bytes = WideCharToMultiByte(CP_UTF8, 0, raw, static_cast<int>(len), nullptr, 0, nullptr, nullptr);
    std::string out(static_cast<size_t>(bytes), '\0');
    WideCharToMultiByte(CP_UTF8, 0, raw, static_cast<int>(len), out.data(), bytes, nullptr, nullptr);
    return out;
}

// Owns an HSTRING; WRL's HString would do too, but this keeps copy semantics explicit.
class OwnedHString {
public:
    OwnedHString() = default;
    OwnedHString(const OwnedHString&) = delete;
    OwnedHString& operator=(const OwnedHString&) = delete;
    ~OwnedHString() { WindowsDeleteString(m_s); }

    HRESULT set(HSTRING s)
    {
        HSTRING copy = nullptr;
        HRESULT hr = WindowsDuplicateString(s, &copy);
        if (FAILED(hr))
            return hr;
        WindowsDeleteString(m_s);
        m_s = copy;
        return S_OK;
    }
    HRESULT get(HSTRING* out) const { return WindowsDuplicateString(m_s, out); }
    HSTRING raw() const { return m_s; }

private:
    HSTRING m_s = nullptr;
};

const char* status_name(MediaPlaybackStatus s)
{
    switch (s) {
    case MediaPlaybackStatus_Closed: return "Closed";
    case MediaPlaybackStatus_Changing: return "Changing";
    case MediaPlaybackStatus_Stopped: return "Stopped";
    case MediaPlaybackStatus_Playing: return "Playing";
    case MediaPlaybackStatus_Paused: return "Paused";
    }
    return "?";
}

// ---------------------------------------------------------------------------
// Connection to the Linux daemon
//
// The daemon listens on 127.0.0.1:47821 (MEDIA_PIPE_PORT overrides it); this DLL
// connects and reconnects whenever the connection is lost. One line per message,
// fields separated by tabs; "\", tab, CR and LF inside fields are escaped as
// \\ \t \r \n.
//   DLL -> daemon:  hello<TAB>smtc<TAB><pid>
//                   status<TAB><Closed|Changing|Stopped|Playing|Paused>
//                   enabled<TAB><play><TAB><pause><TAB><stop><TAB><previous><TAB><next>   (0/1)
//                   update<TAB><type><TAB><title><TAB><artist><TAB><album artist>
//                   cdp<TAB><port>   (only if the app runs with --remote-debugging-port=N)
//   daemon -> DLL:  button<TAB><play|pause|stop|next|previous>
// After each (re)connect the last line of each kind is sent again, so a restarted
// daemon gets the current state without waiting for the app to change something.
// App threads never touch the socket: they only queue lines for the IPC thread.

std::string escape_field(const std::string& in)
{
    std::string out;
    out.reserve(in.size());
    for (char c : in) {
        switch (c) {
        case '\\': out += "\\\\"; break;
        case '\t': out += "\\t"; break;
        case '\r': out += "\\r"; break;
        case '\n': out += "\\n"; break;
        default: out += c;
        }
    }
    return out;
}

// Port of the app's DevTools server from "--remote-debugging-port=N" on its own
// command line, 0 if absent or invalid. Chromium only accepts the "=" form.
unsigned cdp_port_from_command_line()
{
    static constexpr wchar_t kFlag[] = L"--remote-debugging-port=";
    const wchar_t* cmd = GetCommandLineW();
    for (const wchar_t* p = cmd; (p = wcsstr(p, kFlag)) != nullptr; p += 1) {
        // Must start an argument, not sit inside a path or another flag.
        if (p != cmd && p[-1] != L' ' && p[-1] != L'\t' && p[-1] != L'"')
            continue;
        wchar_t* end = nullptr;
        unsigned long port = wcstoul(p + wcslen(kFlag), &end, 10);
        if (end != p + wcslen(kFlag) && port > 0 && port < 65536)
            return static_cast<unsigned>(port);
    }
    return 0;
}

// Defined after MediaControls, which it needs.
void dispatch_button(SystemMediaTransportControlsButton button);

class IpcClient {
public:
    // Starts the IPC thread once. Not called from DllMain: creating threads and
    // initialising Winsock under the loader lock can deadlock.
    void start()
    {
        InitOnceExecuteOnce(&m_once, &IpcClient::start_once, this, nullptr);
    }

    // kind is the message name; the newest line of each kind is resent on reconnect.
    void post(const char* kind, std::string line)
    {
        AcquireSRWLockExclusive(&m_lock);
        m_last[kind] = line;
        m_queue.push_back(std::move(line));
        HANDLE wake = m_wake;
        ReleaseSRWLockExclusive(&m_lock);
        if (wake)
            SetEvent(wake);
    }

private:
    static BOOL CALLBACK start_once(PINIT_ONCE, void* self, void**)
    {
        auto* ipc = static_cast<IpcClient*>(self);
        HANDLE wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        AcquireSRWLockExclusive(&ipc->m_lock);
        ipc->m_wake = wake;
        ReleaseSRWLockExclusive(&ipc->m_lock);
        HANDLE thread = CreateThread(nullptr, 0, &IpcClient::thread_main, ipc, 0, nullptr);
        if (thread)
            CloseHandle(thread);
        else
            log("ipc: CreateThread failed %lu", GetLastError());
        return TRUE;
    }

    static DWORD WINAPI thread_main(void* self)
    {
        static_cast<IpcClient*>(self)->run();
        return 0;
    }

    static unsigned short port()
    {
        char buf[16];
        DWORD n = GetEnvironmentVariableA("MEDIA_PIPE_PORT", buf, sizeof buf);
        if (n > 0 && n < sizeof buf) {
            long value = std::strtol(buf, nullptr, 10);
            if (value > 0 && value < 65536)
                return static_cast<unsigned short>(value);
        }
        return 47821;
    }

    // Blocking or non-blocking socket; WSAEWOULDBLOCK is retried briefly. Local
    // messages are small, so the send buffer filling up means the daemon hangs.
    static bool send_all(SOCKET s, const std::string& data)
    {
        size_t sent = 0;
        int retries = 0;
        while (sent < data.size()) {
            int n = send(s, data.data() + sent, static_cast<int>(data.size() - sent), 0);
            if (n > 0) {
                sent += static_cast<size_t>(n);
                continue;
            }
            if (WSAGetLastError() == WSAEWOULDBLOCK && ++retries < 200) {
                Sleep(10);
                continue;
            }
            return false;
        }
        return true;
    }

    void handle_line(const std::string& line)
    {
        static const struct {
            const char* name;
            SystemMediaTransportControlsButton button;
        } buttons[] = {
            {"play", SystemMediaTransportControlsButton_Play},
            {"pause", SystemMediaTransportControlsButton_Pause},
            {"stop", SystemMediaTransportControlsButton_Stop},
            {"next", SystemMediaTransportControlsButton_Next},
            {"previous", SystemMediaTransportControlsButton_Previous},
        };
        if (line.rfind("button\t", 0) == 0) {
            std::string name = line.substr(7);
            for (const auto& b : buttons) {
                if (name == b.name) {
                    log("ipc: button %s", b.name);
                    dispatch_button(b.button);
                    return;
                }
            }
        }
        log("ipc: ignored line \"%s\"", line.c_str());
    }

    // Returns when the connection is lost.
    void serve(SOCKET s)
    {
        // Snapshot first, while the socket is still blocking. Queued lines are
        // dropped: the snapshot already holds the newest value of every kind.
        std::string snapshot = "hello\tsmtc\t" + std::to_string(GetCurrentProcessId()) + "\n";
        if (unsigned port = cdp_port_from_command_line()) {
            log("ipc: app runs with DevTools port %u", port);
            snapshot += "cdp\t" + std::to_string(port) + "\n";
        }
        AcquireSRWLockExclusive(&m_lock);
        m_queue.clear();
        for (const char* kind : {"enabled", "status", "update"}) {
            auto it = m_last.find(kind);
            if (it != m_last.end())
                snapshot += it->second;
        }
        ReleaseSRWLockExclusive(&m_lock);
        if (!send_all(s, snapshot))
            return;

        WSAEVENT net = WSACreateEvent();
        WSAEventSelect(s, net, FD_READ | FD_CLOSE);
        std::string in;
        for (bool alive = true; alive;) {
            HANDLE events[2] = {net, m_wake};
            DWORD which = WaitForMultipleObjects(2, events, FALSE, INFINITE);
            if (which == WAIT_OBJECT_0) {
                WSANETWORKEVENTS ne{};
                WSAEnumNetworkEvents(s, net, &ne);
                if (ne.lNetworkEvents & FD_READ) {
                    char buf[4096];
                    int n = recv(s, buf, sizeof buf, 0);
                    if (n > 0) {
                        in.append(buf, static_cast<size_t>(n));
                        size_t eol;
                        while ((eol = in.find('\n')) != std::string::npos) {
                            std::string line = in.substr(0, eol);
                            in.erase(0, eol + 1);
                            if (!line.empty() && line.back() == '\r')
                                line.pop_back();
                            if (!line.empty())
                                handle_line(line);
                        }
                    } else if (n == 0 || WSAGetLastError() != WSAEWOULDBLOCK) {
                        alive = false;
                    }
                }
                if (ne.lNetworkEvents & FD_CLOSE)
                    alive = false;
            } else if (which == WAIT_OBJECT_0 + 1) {
                std::deque<std::string> pending;
                AcquireSRWLockExclusive(&m_lock);
                pending.swap(m_queue);
                ReleaseSRWLockExclusive(&m_lock);
                std::string out;
                for (const std::string& line : pending)
                    out += line;
                if (!out.empty() && !send_all(s, out))
                    alive = false;
            } else {
                log("ipc: wait failed %lu", GetLastError());
                alive = false;
            }
        }
        WSAEventSelect(s, net, 0);
        WSACloseEvent(net);
    }

    void run()
    {
        WSADATA wsa;
        if (int err = WSAStartup(MAKEWORD(2, 2), &wsa); err != 0) {
            log("ipc: WSAStartup failed %d", err);
            return;
        }
        const unsigned short p = port();
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(p);
        inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);

        DWORD backoff = 500;
        bool reported = false;
        for (;;) {
            SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
            if (s == INVALID_SOCKET) {
                log("ipc: socket failed %d", WSAGetLastError());
                Sleep(5000);
                continue;
            }
            if (connect(s, reinterpret_cast<const sockaddr*>(&addr), sizeof addr) != 0) {
                // Only the first failure is logged; the daemon may simply not run.
                if (!reported)
                    log("ipc: cannot connect to 127.0.0.1:%u (%d), retrying", p, WSAGetLastError());
                reported = true;
                closesocket(s);
                Sleep(backoff);
                backoff = std::min<DWORD>(backoff * 2, 5000);
                continue;
            }
            BOOL nodelay = TRUE;
            setsockopt(s, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&nodelay), sizeof nodelay);
            log("ipc: connected to 127.0.0.1:%u", p);
            backoff = 500;
            reported = false;
            serve(s);
            closesocket(s);
            log("ipc: disconnected");
        }
    }

    INIT_ONCE m_once = INIT_ONCE_STATIC_INIT;
    SRWLOCK m_lock = SRWLOCK_INIT;
    HANDLE m_wake = nullptr;
    std::deque<std::string> m_queue;
    std::map<std::string, std::string> m_last;
};

// Leaked like g_controls: the IPC thread runs until the process exits.
IpcClient* const g_ipc = new IpcClient();

// ---------------------------------------------------------------------------
// Windows.Media.MusicDisplayProperties

class MusicProperties : public RuntimeClass<IMusicDisplayProperties> {
    InspectableClass(RuntimeClass_Windows_Media_MusicDisplayProperties, BaseTrust)

public:
    IFACEMETHODIMP get_Title(HSTRING* value) override { return m_title.get(value); }
    IFACEMETHODIMP put_Title(HSTRING value) override
    {
        log("MusicProperties::put_Title \"%s\"", to_utf8(value).c_str());
        return m_title.set(value);
    }
    IFACEMETHODIMP get_AlbumArtist(HSTRING* value) override { return m_album_artist.get(value); }
    IFACEMETHODIMP put_AlbumArtist(HSTRING value) override
    {
        log("MusicProperties::put_AlbumArtist \"%s\"", to_utf8(value).c_str());
        return m_album_artist.set(value);
    }
    IFACEMETHODIMP get_Artist(HSTRING* value) override { return m_artist.get(value); }
    IFACEMETHODIMP put_Artist(HSTRING value) override
    {
        log("MusicProperties::put_Artist \"%s\"", to_utf8(value).c_str());
        return m_artist.set(value);
    }

    HSTRING title() const { return m_title.raw(); }
    HSTRING artist() const { return m_artist.raw(); }
    HSTRING album_artist() const { return m_album_artist.raw(); }

private:
    OwnedHString m_title;
    OwnedHString m_album_artist;
    OwnedHString m_artist;
};

// ---------------------------------------------------------------------------
// Windows.Media.SystemMediaTransportControlsDisplayUpdater

class DisplayUpdater : public RuntimeClass<ISystemMediaTransportControlsDisplayUpdater> {
    InspectableClass(RuntimeClass_Windows_Media_SystemMediaTransportControlsDisplayUpdater, BaseTrust)

public:
    HRESULT RuntimeClassInitialize() { return MakeAndInitialize<MusicProperties>(&m_music); }

    IFACEMETHODIMP get_Type(MediaPlaybackType* value) override
    {
        *value = m_type;
        return S_OK;
    }
    IFACEMETHODIMP put_Type(MediaPlaybackType value) override
    {
        log("DisplayUpdater::put_Type %d", static_cast<int>(value));
        m_type = value;
        return S_OK;
    }
    IFACEMETHODIMP get_AppMediaId(HSTRING* value) override { return m_app_media_id.get(value); }
    IFACEMETHODIMP put_AppMediaId(HSTRING value) override
    {
        log("DisplayUpdater::put_AppMediaId \"%s\"", to_utf8(value).c_str());
        return m_app_media_id.set(value);
    }
    IFACEMETHODIMP get_Thumbnail(IRandomAccessStreamReference** value) override
    {
        return m_thumbnail.CopyTo(value);
    }
    IFACEMETHODIMP put_Thumbnail(IRandomAccessStreamReference* value) override
    {
        // Not called by Amazon Music (measured), kept so other apps don't fail.
        log("DisplayUpdater::put_Thumbnail %p", static_cast<void*>(value));
        m_thumbnail = value;
        return S_OK;
    }
    IFACEMETHODIMP get_MusicProperties(IMusicDisplayProperties** value) override
    {
        return m_music.CopyTo(value);
    }
    IFACEMETHODIMP get_VideoProperties(IVideoDisplayProperties** value) override
    {
        log("DisplayUpdater::get_VideoProperties (not implemented)");
        *value = nullptr;
        return E_NOTIMPL;
    }
    IFACEMETHODIMP get_ImageProperties(IImageDisplayProperties** value) override
    {
        log("DisplayUpdater::get_ImageProperties (not implemented)");
        *value = nullptr;
        return E_NOTIMPL;
    }
    IFACEMETHODIMP CopyFromFileAsync(MediaPlaybackType, ABI::Windows::Storage::IStorageFile*,
                                     ABI::Windows::Foundation::IAsyncOperation<bool>** operation) override
    {
        log("DisplayUpdater::CopyFromFileAsync (not implemented)");
        *operation = nullptr;
        return E_NOTIMPL;
    }
    IFACEMETHODIMP ClearAll() override
    {
        log("DisplayUpdater::ClearAll");
        m_type = MediaPlaybackType_Unknown;
        m_thumbnail.Reset();
        m_app_media_id.set(nullptr);
        m_music->put_Title(nullptr);
        m_music->put_Artist(nullptr);
        m_music->put_AlbumArtist(nullptr);
        return S_OK;
    }
    IFACEMETHODIMP Update() override
    {
        std::string title = to_utf8(m_music->title());
        std::string artist = to_utf8(m_music->artist());
        std::string album_artist = to_utf8(m_music->album_artist());
        log("DisplayUpdater::Update type=%d title=\"%s\" artist=\"%s\" album_artist=\"%s\"",
            static_cast<int>(m_type), title.c_str(), artist.c_str(), album_artist.c_str());
        g_ipc->post("update", "update\t" + std::to_string(static_cast<int>(m_type)) + "\t" + escape_field(title) +
                                  "\t" + escape_field(artist) + "\t" + escape_field(album_artist) + "\n");
        return S_OK;
    }

private:
    MediaPlaybackType m_type = MediaPlaybackType_Unknown;
    OwnedHString m_app_media_id;
    ComPtr<IRandomAccessStreamReference> m_thumbnail;
    ComPtr<MusicProperties> m_music;
};

// ---------------------------------------------------------------------------
// Windows.Media.SystemMediaTransportControlsButtonPressedEventArgs

class ButtonPressedEventArgs : public RuntimeClass<ISystemMediaTransportControlsButtonPressedEventArgs> {
    InspectableClass(RuntimeClass_Windows_Media_SystemMediaTransportControlsButtonPressedEventArgs, BaseTrust)

public:
    HRESULT RuntimeClassInitialize(SystemMediaTransportControlsButton button)
    {
        m_button = button;
        return S_OK;
    }
    IFACEMETHODIMP get_Button(SystemMediaTransportControlsButton* value) override
    {
        *value = m_button;
        return S_OK;
    }

private:
    SystemMediaTransportControlsButton m_button = SystemMediaTransportControlsButton_Play;
};

// ---------------------------------------------------------------------------
// Windows.Media.SystemMediaTransportControls

using ButtonPressedHandler =
    ITypedEventHandler<SystemMediaTransportControls*, SystemMediaTransportControlsButtonPressedEventArgs*>;
using PropertyChangedHandler =
    ITypedEventHandler<SystemMediaTransportControls*, SystemMediaTransportControlsPropertyChangedEventArgs*>;

#define SMTC_BOOL_PROPERTY(Name, member)                                                                       \
    IFACEMETHODIMP get_##Name(boolean* value) override                                                         \
    {                                                                                                          \
        *value = member;                                                                                       \
        return S_OK;                                                                                           \
    }                                                                                                          \
    IFACEMETHODIMP put_##Name(boolean value) override                                                          \
    {                                                                                                          \
        log("SMTC::put_" #Name " %d", static_cast<int>(value));                                               \
        member = value;                                                                                        \
        post_enabled();                                                                                        \
        return S_OK;                                                                                           \
    }

class MediaControls : public RuntimeClass<ISystemMediaTransportControls> {
    InspectableClass(RuntimeClass_Windows_Media_SystemMediaTransportControls, BaseTrust)

public:
    HRESULT RuntimeClassInitialize(HWND window)
    {
        m_window = window;
        return MakeAndInitialize<DisplayUpdater>(&m_updater);
    }

    IFACEMETHODIMP get_PlaybackStatus(MediaPlaybackStatus* value) override
    {
        *value = m_status;
        return S_OK;
    }
    IFACEMETHODIMP put_PlaybackStatus(MediaPlaybackStatus value) override
    {
        log("SMTC::put_PlaybackStatus %s", status_name(value));
        m_status = value;
        g_ipc->post("status", std::string("status\t") + status_name(value) + "\n");
        return S_OK;
    }
    IFACEMETHODIMP get_DisplayUpdater(ISystemMediaTransportControlsDisplayUpdater** value) override
    {
        // One updater per control, like Windows; Wine's builtin creates a new one per call.
        return m_updater.CopyTo(value);
    }
    IFACEMETHODIMP get_SoundLevel(SoundLevel* value) override
    {
        *value = SoundLevel_Full;
        return S_OK;
    }

    SMTC_BOOL_PROPERTY(IsEnabled, m_enabled)
    SMTC_BOOL_PROPERTY(IsPlayEnabled, m_play)
    SMTC_BOOL_PROPERTY(IsStopEnabled, m_stop)
    SMTC_BOOL_PROPERTY(IsPauseEnabled, m_pause)
    SMTC_BOOL_PROPERTY(IsRecordEnabled, m_record)
    SMTC_BOOL_PROPERTY(IsFastForwardEnabled, m_fast_forward)
    SMTC_BOOL_PROPERTY(IsRewindEnabled, m_rewind)
    SMTC_BOOL_PROPERTY(IsPreviousEnabled, m_previous)
    SMTC_BOOL_PROPERTY(IsNextEnabled, m_next)
    SMTC_BOOL_PROPERTY(IsChannelUpEnabled, m_channel_up)
    SMTC_BOOL_PROPERTY(IsChannelDownEnabled, m_channel_down)

    IFACEMETHODIMP add_ButtonPressed(ButtonPressedHandler* handler, EventRegistrationToken* token) override
    {
        HRESULT hr = m_button_pressed.Add(handler, token);
        log("SMTC::add_ButtonPressed handler=%p token=%lld hr=0x%08lx", static_cast<void*>(handler),
            token->value, hr);
        return hr;
    }
    IFACEMETHODIMP remove_ButtonPressed(EventRegistrationToken token) override
    {
        log("SMTC::remove_ButtonPressed token=%lld", token.value);
        return m_button_pressed.Remove(token);
    }
    IFACEMETHODIMP add_PropertyChanged(PropertyChangedHandler* handler, EventRegistrationToken* token) override
    {
        log("SMTC::add_PropertyChanged (never raised)");
        return m_property_changed.Add(handler, token);
    }
    IFACEMETHODIMP remove_PropertyChanged(EventRegistrationToken token) override
    {
        return m_property_changed.Remove(token);
    }

    // Called from the IPC thread when the daemon forwards an MPRIS command.
    HRESULT raise_button(SystemMediaTransportControlsButton button)
    {
        ComPtr<ButtonPressedEventArgs> args;
        HRESULT hr = MakeAndInitialize<ButtonPressedEventArgs>(&args, button);
        if (FAILED(hr))
            return hr;
        hr = m_button_pressed.InvokeAll(static_cast<ISystemMediaTransportControls*>(this), args.Get());
        log("SMTC::raise_button %d hr=0x%08lx", static_cast<int>(button), hr);
        return hr;
    }

private:
    void post_enabled()
    {
        // IsEnabled=false disables the whole control, like Windows does.
        auto on = [this](boolean b) { return (m_enabled && b) ? '1' : '0'; };
        std::string line = "enabled";
        for (boolean b : {m_play, m_pause, m_stop, m_previous, m_next}) {
            line += '\t';
            line += on(b);
        }
        g_ipc->post("enabled", line + "\n");
    }

    HWND m_window = nullptr;
    MediaPlaybackStatus m_status = MediaPlaybackStatus_Closed;
    ComPtr<DisplayUpdater> m_updater;
    boolean m_enabled = false, m_play = false, m_stop = false, m_pause = false, m_record = false;
    boolean m_fast_forward = false, m_rewind = false, m_previous = false, m_next = false;
    boolean m_channel_up = false, m_channel_down = false;
    EventSource<ButtonPressedHandler> m_button_pressed;
    EventSource<PropertyChangedHandler> m_property_changed;
};

#undef SMTC_BOOL_PROPERTY

// ---------------------------------------------------------------------------
// Activation factory for "Windows.Media.SystemMediaTransportControls"

// Windows returns the same SMTC object for the same window. Amazon Music asks twice
// for one HWND (two components); with separate objects the button handler and the
// metadata would end up on different instances. Intentionally leaked: the DLL stays
// loaded for the process lifetime (DllCanUnloadNow returns S_FALSE), and this avoids
// releasing COM objects from static destructors at process exit.
// Set once this process has created an SMTC control, i.e. it is the app's main
// process. Other processes that might load this DLL must not touch the helper.
volatile LONG g_is_app = 0;

SRWLOCK g_controls_lock = SRWLOCK_INIT;
auto* g_controls = new std::map<HWND, ComPtr<MediaControls>>();

void dispatch_button(SystemMediaTransportControlsButton button)
{
    // Copy under the lock, raise outside it: the app's handler may call back into
    // GetForWindow, which takes the same lock.
    std::vector<ComPtr<MediaControls>> targets;
    AcquireSRWLockShared(&g_controls_lock);
    for (const auto& [window, controls] : *g_controls)
        targets.push_back(controls);
    ReleaseSRWLockShared(&g_controls_lock);
    for (const auto& controls : targets)
        controls->raise_button(button);
}

// ActivationFactory<> provides IActivationFactory plus extra (here classic COM) interfaces.
class Factory : public ActivationFactory<ISystemMediaTransportControlsInterop> {
public:
    IFACEMETHODIMP ActivateInstance(IInspectable** instance) noexcept override
    {
        log("Factory::ActivateInstance (not activatable)");
        *instance = nullptr;
        return E_NOTIMPL;
    }

    IFACEMETHODIMP GetForWindow(HWND window, REFIID riid, void** control) override
    {
        if (!control)
            return E_POINTER;
        *control = nullptr;

        AcquireSRWLockExclusive(&g_controls_lock);
        ComPtr<MediaControls>& slot = (*g_controls)[window];
        HRESULT hr = S_OK;
        bool created = false;
        if (!slot) {
            hr = MakeAndInitialize<MediaControls>(&slot, window);
            created = SUCCEEDED(hr);
        }
        ComPtr<MediaControls> instance = slot;
        if (FAILED(hr))
            g_controls->erase(window);
        ReleaseSRWLockExclusive(&g_controls_lock);

        if (SUCCEEDED(hr))
            hr = instance.CopyTo(riid, control);
        if (created) {
            InterlockedExchange(&g_is_app, 1);
            g_ipc->start();
        }
        log("Factory::GetForWindow hwnd=%p %s hr=0x%08lx", static_cast<void*>(window),
            created ? "created" : "reused", hr);
        return hr;
    }
};

// ---------------------------------------------------------------------------
// Helper cleanup

// Ends every "Amazon Music Helper.exe" in this Wine session when the app exits.
// The helper otherwise stays in the tray after the window is closed; with no
// program left, the wineserver shuts the bottle down by itself and saves the
// registry on the way. Measured on 2026-12-06: both silent app exits that day
// happened while a helper from an earlier start was still running.
// Runs from DLL_PROCESS_DETACH, so only kernel32 calls that take no loader lock.
// A crashed or killed app never gets here; the helper then stays as before.
void terminate_helpers()
{
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snapshot == INVALID_HANDLE_VALUE) {
        log("exit: process snapshot failed %lu", GetLastError());
        return;
    }
    PROCESSENTRY32W entry{};
    entry.dwSize = sizeof entry;
    for (BOOL more = Process32FirstW(snapshot, &entry); more; more = Process32NextW(snapshot, &entry)) {
        if (_wcsicmp(entry.szExeFile, L"Amazon Music Helper.exe") != 0)
            continue;
        HANDLE process = OpenProcess(PROCESS_TERMINATE, FALSE, entry.th32ProcessID);
        if (!process) {
            log("exit: cannot open helper pid %lu (%lu)", entry.th32ProcessID, GetLastError());
            continue;
        }
        BOOL ok = TerminateProcess(process, 0);
        log("exit: terminated helper pid %lu ok=%d", entry.th32ProcessID, ok);
        CloseHandle(process);
    }
    CloseHandle(snapshot);
}

} // namespace

// ---------------------------------------------------------------------------
// Exports

BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, LPVOID reserved)
{
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(instance);
        log_open();
        log("media-pipe windows.media.mediacontrol.dll loaded (pid %lu)", GetCurrentProcessId());
    } else if (reason == DLL_PROCESS_DETACH && reserved != nullptr && g_is_app) {
        // reserved != nullptr: the process is exiting (not a FreeLibrary).
        log("app exiting (pid %lu)", GetCurrentProcessId());
        terminate_helpers();
    }
    return TRUE;
}

extern "C" HRESULT WINAPI DllCanUnloadNow()
{
    return S_FALSE;
}

extern "C" HRESULT WINAPI DllGetActivationFactory(HSTRING class_id, IActivationFactory** factory)
{
    if (!factory)
        return E_POINTER;
    *factory = nullptr;

    std::string name = to_utf8(class_id);
    if (name != "Windows.Media.SystemMediaTransportControls") {
        log("DllGetActivationFactory \"%s\" -> CLASS_E_CLASSNOTAVAILABLE", name.c_str());
        return CLASS_E_CLASSNOTAVAILABLE;
    }

    ComPtr<Factory> instance = Make<Factory>();
    if (!instance)
        return E_OUTOFMEMORY;
    log("DllGetActivationFactory \"%s\"", name.c_str());
    return instance.CopyTo(factory);
}
