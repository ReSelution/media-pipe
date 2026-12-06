#include <windows.h>
#include <roapi.h>
#include <activation.h>

// TODO: implement the activation factory for Windows.Media.SystemMediaTransportControls
// (IActivationFactory + ISystemMediaTransportControlsInterop) with WRL.
// Skeleton only: do not deploy into the bottle yet, the app would lose SMTC entirely.

BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, LPVOID)
{
    if (reason == DLL_PROCESS_ATTACH)
        DisableThreadLibraryCalls(instance);
    return TRUE;
}

extern "C" HRESULT WINAPI DllCanUnloadNow()
{
    return S_FALSE;
}

extern "C" HRESULT WINAPI DllGetActivationFactory(HSTRING, IActivationFactory** factory)
{
    if (!factory)
        return E_POINTER;
    *factory = nullptr;
    return CLASS_E_CLASSNOTAVAILABLE;
}
