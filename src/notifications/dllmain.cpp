// Toast notification classes for Amazon Music under Wine.
//
// Amazon Music builds a "ToastImageAndText04" toast (one image, three text lines)
// as an XML string and shows it through Windows.UI.Notifications. Wine has none of
// the needed classes, so the app fails in OSMetadataManagerWin's constructor
// ("unableToCreateToastNotificationManager"). This DLL provides:
//   Windows.Data.Xml.Dom.XmlDocument                  (LoadXml keeps the raw string)
//   Windows.UI.Notifications.ToastNotification        (factory: CreateToastNotification)
//   Windows.UI.Notifications.ToastNotificationManager (statics: CreateToastNotifier*)
// Nothing is displayed; ToastNotifier::Show only captures the XML.
//
// Stage 1: log only. Every unimplemented method and every failed QueryInterface is
// logged, because the exact call surface is not measured yet.

#include <windows.h>
#include <roapi.h>
#include <activation.h>
#include <winstring.h>
#include <wrl.h>
#include <wrl/event.h>
#include <windows.data.xml.dom.h>
#include <windows.ui.notifications.h>

#include <cstdarg>
#include <cstdio>
#include <string>

using namespace Microsoft::WRL;
using namespace ABI::Windows::Data::Xml::Dom;
using namespace ABI::Windows::UI::Notifications;

namespace {

// ---------------------------------------------------------------------------
// Logging
// TODO: same code as in src/smtc/dllmain.cpp; move into a shared static library
// once the IPC code needs to be shared too.

SRWLOCK g_log_lock = SRWLOCK_INIT;
FILE* g_log = nullptr;

void log_open()
{
    wchar_t dir[MAX_PATH];
    DWORD n = GetTempPathW(MAX_PATH, dir);
    if (n == 0 || n >= MAX_PATH)
        return;
    // Same file as the SMTC DLL, so the order of SMTC and toast calls is visible.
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
    std::fprintf(g_log, "%02u:%02u:%02u.%03u [%5lu] [toast] ", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds,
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

std::string guid_string(REFIID id)
{
    char buf[40];
    std::snprintf(buf, sizeof buf, "{%08lx-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x}", id.Data1, id.Data2,
                  id.Data3, id.Data4[0], id.Data4[1], id.Data4[2], id.Data4[3], id.Data4[4], id.Data4[5],
                  id.Data4[6], id.Data4[7]);
    return buf;
}

// Logs interfaces the app asks for but we do not implement. InspectableClass
// already defines QueryInterface in each class, so the logging goes into a final
// wrapper; create objects as Make<LogQi<T>>.
template <class T>
class LogQi final : public T {
public:
    IFACEMETHODIMP QueryInterface(REFIID riid, void** object) noexcept override
    {
        HRESULT hr = T::QueryInterface(riid, object);
        if (FAILED(hr))
            log("%s::QueryInterface miss %s", T::log_name, guid_string(riid).c_str());
        return hr;
    }
};

#define NOT_IMPLEMENTED(what)                                                                                  \
    do {                                                                                                       \
        log(what " (not implemented)");                                                                        \
        return E_NOTIMPL;                                                                                      \
    } while (0)

// ---------------------------------------------------------------------------
// Private interface: lets ToastNotifier::Show read the XML string of our own
// XmlDocument without implementing the DOM.

MIDL_INTERFACE("794f1a4f-5743-423c-b5dc-082052746d67")
IMediaPipeXmlSource : public IUnknown
{
    virtual HSTRING STDMETHODCALLTYPE raw_xml() = 0;
};

// ---------------------------------------------------------------------------
// Windows.Data.Xml.Dom.XmlDocument

class XmlDocument
    : public RuntimeClass<RuntimeClassFlags<WinRtClassicComMix>, IXmlDocument, IXmlDocumentIO, IMediaPipeXmlSource> {
    InspectableClass(RuntimeClass_Windows_Data_Xml_Dom_XmlDocument, BaseTrust)

public:
    ~XmlDocument() { WindowsDeleteString(m_xml); }

    static constexpr const char* log_name = "XmlDocument";

    // IXmlDocumentIO
    IFACEMETHODIMP LoadXml(HSTRING xml) override
    {
        log("XmlDocument::LoadXml %s", to_utf8(xml).c_str());
        HSTRING copy = nullptr;
        HRESULT hr = WindowsDuplicateString(xml, &copy);
        if (FAILED(hr))
            return hr;
        WindowsDeleteString(m_xml);
        m_xml = copy;
        return S_OK;
    }
    IFACEMETHODIMP LoadXmlWithSettings(HSTRING xml, IXmlLoadSettings*) override
    {
        log("XmlDocument::LoadXmlWithSettings (settings ignored)");
        return LoadXml(xml);
    }
    IFACEMETHODIMP SaveToFileAsync(ABI::Windows::Storage::IStorageFile*,
                                   ABI::Windows::Foundation::IAsyncAction**) override
    {
        NOT_IMPLEMENTED("XmlDocument::SaveToFileAsync");
    }

    // IMediaPipeXmlSource
    HSTRING STDMETHODCALLTYPE raw_xml() override { return m_xml; }

    // IXmlDocument: the app is expected to only use LoadXml. Each DOM call is logged
    // so that a measurement shows whether that assumption holds.
    IFACEMETHODIMP get_Doctype(IXmlDocumentType**) override { NOT_IMPLEMENTED("XmlDocument::get_Doctype"); }
    IFACEMETHODIMP get_Implementation(IXmlDomImplementation**) override
    {
        NOT_IMPLEMENTED("XmlDocument::get_Implementation");
    }
    IFACEMETHODIMP get_DocumentElement(IXmlElement**) override
    {
        NOT_IMPLEMENTED("XmlDocument::get_DocumentElement");
    }
    IFACEMETHODIMP CreateElement(HSTRING, IXmlElement**) override { NOT_IMPLEMENTED("XmlDocument::CreateElement"); }
    IFACEMETHODIMP CreateDocumentFragment(IXmlDocumentFragment**) override
    {
        NOT_IMPLEMENTED("XmlDocument::CreateDocumentFragment");
    }
    IFACEMETHODIMP CreateTextNode(HSTRING, IXmlText**) override { NOT_IMPLEMENTED("XmlDocument::CreateTextNode"); }
    IFACEMETHODIMP CreateComment(HSTRING, IXmlComment**) override { NOT_IMPLEMENTED("XmlDocument::CreateComment"); }
    IFACEMETHODIMP CreateProcessingInstruction(HSTRING, HSTRING, IXmlProcessingInstruction**) override
    {
        NOT_IMPLEMENTED("XmlDocument::CreateProcessingInstruction");
    }
    IFACEMETHODIMP CreateAttribute(HSTRING, IXmlAttribute**) override
    {
        NOT_IMPLEMENTED("XmlDocument::CreateAttribute");
    }
    IFACEMETHODIMP CreateEntityReference(HSTRING, IXmlEntityReference**) override
    {
        NOT_IMPLEMENTED("XmlDocument::CreateEntityReference");
    }
    IFACEMETHODIMP GetElementsByTagName(HSTRING, IXmlNodeList**) override
    {
        NOT_IMPLEMENTED("XmlDocument::GetElementsByTagName");
    }
    IFACEMETHODIMP CreateCDataSection(HSTRING, IXmlCDataSection**) override
    {
        NOT_IMPLEMENTED("XmlDocument::CreateCDataSection");
    }
    IFACEMETHODIMP get_DocumentUri(HSTRING*) override { NOT_IMPLEMENTED("XmlDocument::get_DocumentUri"); }
    IFACEMETHODIMP CreateAttributeNS(IInspectable*, HSTRING, IXmlAttribute**) override
    {
        NOT_IMPLEMENTED("XmlDocument::CreateAttributeNS");
    }
    IFACEMETHODIMP CreateElementNS(IInspectable*, HSTRING, IXmlElement**) override
    {
        NOT_IMPLEMENTED("XmlDocument::CreateElementNS");
    }
    IFACEMETHODIMP GetElementById(HSTRING, IXmlElement**) override { NOT_IMPLEMENTED("XmlDocument::GetElementById"); }
    IFACEMETHODIMP ImportNode(IXmlNode*, boolean, IXmlNode**) override { NOT_IMPLEMENTED("XmlDocument::ImportNode"); }

private:
    HSTRING m_xml = nullptr;
};

class XmlDocumentFactory : public ActivationFactory<> {
public:
    IFACEMETHODIMP ActivateInstance(IInspectable** instance) noexcept override
    {
        ComPtr<XmlDocument> doc = Make<LogQi<XmlDocument>>();
        if (!doc)
            return E_OUTOFMEMORY;
        log("XmlDocument activated %p", static_cast<void*>(doc.Get()));
        return doc.CopyTo(instance);
    }
};

// ---------------------------------------------------------------------------
// Windows.UI.Notifications.ToastNotification

using DismissedHandler = __FITypedEventHandler_2_Windows__CUI__CNotifications__CToastNotification_Windows__CUI__CNotifications__CToastDismissedEventArgs;
using ActivatedHandler = __FITypedEventHandler_2_Windows__CUI__CNotifications__CToastNotification_IInspectable;
using FailedHandler = __FITypedEventHandler_2_Windows__CUI__CNotifications__CToastNotification_Windows__CUI__CNotifications__CToastFailedEventArgs;
using DateTimeReference = __FIReference_1_Windows__CFoundation__CDateTime;

class ToastNotification : public RuntimeClass<IToastNotification> {
    InspectableClass(RuntimeClass_Windows_UI_Notifications_ToastNotification, BaseTrust)

public:
    HRESULT RuntimeClassInitialize(IXmlDocument* content)
    {
        m_content = content;
        return S_OK;
    }

    static constexpr const char* log_name = "ToastNotification";

    IFACEMETHODIMP get_Content(IXmlDocument** value) override { return m_content.CopyTo(value); }
    IFACEMETHODIMP put_ExpirationTime(DateTimeReference* value) override
    {
        m_expiration = value;
        return S_OK;
    }
    IFACEMETHODIMP get_ExpirationTime(DateTimeReference** value) override { return m_expiration.CopyTo(value); }

    // Events are stored but never raised: no toast is ever displayed or clicked.
    IFACEMETHODIMP add_Dismissed(DismissedHandler* handler, EventRegistrationToken* token) override
    {
        return m_dismissed.Add(handler, token);
    }
    IFACEMETHODIMP remove_Dismissed(EventRegistrationToken token) override { return m_dismissed.Remove(token); }
    IFACEMETHODIMP add_Activated(ActivatedHandler* handler, EventRegistrationToken* token) override
    {
        return m_activated.Add(handler, token);
    }
    IFACEMETHODIMP remove_Activated(EventRegistrationToken token) override { return m_activated.Remove(token); }
    IFACEMETHODIMP add_Failed(FailedHandler* handler, EventRegistrationToken* token) override
    {
        return m_failed.Add(handler, token);
    }
    IFACEMETHODIMP remove_Failed(EventRegistrationToken token) override { return m_failed.Remove(token); }

private:
    ComPtr<IXmlDocument> m_content;
    ComPtr<DateTimeReference> m_expiration;
    EventSource<DismissedHandler> m_dismissed;
    EventSource<ActivatedHandler> m_activated;
    EventSource<FailedHandler> m_failed;
};

class ToastNotificationFactory : public ActivationFactory<IToastNotificationFactory> {
public:
    IFACEMETHODIMP ActivateInstance(IInspectable** instance) noexcept override
    {
        *instance = nullptr;
        NOT_IMPLEMENTED("ToastNotificationFactory::ActivateInstance");
    }

    IFACEMETHODIMP CreateToastNotification(IXmlDocument* content, IToastNotification** value) override
    {
        if (!content || !value)
            return E_POINTER;
        log("ToastNotification::CreateToastNotification content=%p", static_cast<void*>(content));
        return MakeAndInitialize<LogQi<ToastNotification>>(value, content);
    }
};

// ---------------------------------------------------------------------------
// Windows.UI.Notifications.ToastNotifier

class ToastNotifier : public RuntimeClass<IToastNotifier> {
    InspectableClass(RuntimeClass_Windows_UI_Notifications_ToastNotifier, BaseTrust)

public:
    static constexpr const char* log_name = "ToastNotifier";

    IFACEMETHODIMP Show(IToastNotification* notification) override
    {
        if (!notification)
            return E_POINTER;
        ComPtr<IXmlDocument> content;
        ComPtr<IMediaPipeXmlSource> source;
        HRESULT hr = notification->get_Content(&content);
        if (SUCCEEDED(hr) && content && SUCCEEDED(content.As(&source))) {
            // TODO: parse <text id="1..3"> and <image src> and send them to the Linux daemon.
            log("ToastNotifier::Show %s", to_utf8(source->raw_xml()).c_str());
        } else {
            log("ToastNotifier::Show: content is not our XmlDocument (hr=0x%08lx)", hr);
        }
        return S_OK;
    }
    IFACEMETHODIMP Hide(IToastNotification*) override
    {
        log("ToastNotifier::Hide");
        return S_OK;
    }
    IFACEMETHODIMP get_Setting(NotificationSetting* value) override
    {
        *value = NotificationSetting_Enabled;
        return S_OK;
    }
    IFACEMETHODIMP AddToSchedule(IScheduledToastNotification*) override
    {
        NOT_IMPLEMENTED("ToastNotifier::AddToSchedule");
    }
    IFACEMETHODIMP RemoveFromSchedule(IScheduledToastNotification*) override
    {
        NOT_IMPLEMENTED("ToastNotifier::RemoveFromSchedule");
    }
    IFACEMETHODIMP GetScheduledToastNotifications(
        __FIVectorView_1_Windows__CUI__CNotifications__CScheduledToastNotification** result) override
    {
        *result = nullptr;
        NOT_IMPLEMENTED("ToastNotifier::GetScheduledToastNotifications");
    }
};

// ---------------------------------------------------------------------------
// Windows.UI.Notifications.ToastNotificationManager (static class)

class ToastNotificationManagerFactory : public ActivationFactory<IToastNotificationManagerStatics> {
public:
    IFACEMETHODIMP ActivateInstance(IInspectable** instance) noexcept override
    {
        *instance = nullptr;
        NOT_IMPLEMENTED("ToastNotificationManager::ActivateInstance");
    }

    IFACEMETHODIMP CreateToastNotifier(IToastNotifier** result) override
    {
        log("ToastNotificationManager::CreateToastNotifier");
        return MakeAndInitialize<LogQi<ToastNotifier>>(result);
    }
    IFACEMETHODIMP CreateToastNotifierWithId(HSTRING application_id, IToastNotifier** result) override
    {
        log("ToastNotificationManager::CreateToastNotifierWithId \"%s\"", to_utf8(application_id).c_str());
        return MakeAndInitialize<LogQi<ToastNotifier>>(result);
    }
    IFACEMETHODIMP GetTemplateContent(ToastTemplateType type, IXmlDocument** result) override
    {
        log("ToastNotificationManager::GetTemplateContent %d (not implemented)", static_cast<int>(type));
        *result = nullptr;
        return E_NOTIMPL;
    }
};

#undef NOT_IMPLEMENTED

} // namespace

// ---------------------------------------------------------------------------
// Exports

BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, LPVOID)
{
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(instance);
        log_open();
        log("media-pipe-notifications.dll loaded (pid %lu)", GetCurrentProcessId());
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
    ComPtr<IActivationFactory> instance;
    if (name == "Windows.Data.Xml.Dom.XmlDocument")
        instance = Make<XmlDocumentFactory>();
    else if (name == "Windows.UI.Notifications.ToastNotification")
        instance = Make<ToastNotificationFactory>();
    else if (name == "Windows.UI.Notifications.ToastNotificationManager")
        instance = Make<ToastNotificationManagerFactory>();
    else {
        log("DllGetActivationFactory \"%s\" -> CLASS_E_CLASSNOTAVAILABLE", name.c_str());
        return CLASS_E_CLASSNOTAVAILABLE;
    }

    if (!instance)
        return E_OUTOFMEMORY;
    log("DllGetActivationFactory \"%s\"", name.c_str());
    *factory = instance.Detach();
    return S_OK;
}
