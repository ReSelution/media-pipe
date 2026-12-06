// Replacement for Wine's windows.media.mediacontrol.dll.
//
// Scope is what Amazon Music actually calls (measured with WINEDEBUG=+mediacontrol):
// factory + ISystemMediaTransportControlsInterop::GetForWindow, the Is*Enabled
// setters, PlaybackStatus, ButtonPressed, DisplayUpdater (Type, MusicProperties,
// Update) and MusicProperties (Title, Artist). Everything else returns E_NOTIMPL.
//
// Stage 1: log only, into %TEMP%\media-pipe-smtc.log.

#include <windows.h>
#include <roapi.h>
#include <activation.h>
#include <winstring.h>
#include <wrl.h>
#include <wrl/event.h>
#include <windows.media.h>
#include <SystemMediaTransportControlsInterop.h>

#include <cstdarg>
#include <cstdio>
#include <map>
#include <string>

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
        // TODO: send the snapshot to the Linux daemon instead of only logging it.
        log("DisplayUpdater::Update type=%d title=\"%s\" artist=\"%s\" album_artist=\"%s\"",
            static_cast<int>(m_type), to_utf8(m_music->title()).c_str(), to_utf8(m_music->artist()).c_str(),
            to_utf8(m_music->album_artist()).c_str());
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
        // TODO: send the status change to the Linux daemon.
        log("SMTC::put_PlaybackStatus %s", status_name(value));
        m_status = value;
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

    // Will be called from the IPC thread once the daemon forwards MPRIS commands.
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
SRWLOCK g_controls_lock = SRWLOCK_INIT;
auto* g_controls = new std::map<HWND, ComPtr<MediaControls>>();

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
        log("Factory::GetForWindow hwnd=%p %s hr=0x%08lx", static_cast<void*>(window),
            created ? "created" : "reused", hr);
        return hr;
    }
};

} // namespace

// ---------------------------------------------------------------------------
// Exports

BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, LPVOID)
{
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(instance);
        log_open();
        log("media-pipe windows.media.mediacontrol.dll loaded (pid %lu)", GetCurrentProcessId());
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
