#include "common_guids.h"
#include "log.h"
#include "search_hook.h"
#include "shell_folder.h"

#include <windows.h>
#include <shlwapi.h>
#include <string>

namespace ees {

HINSTANCE g_hInstance = nullptr;
LONG g_comRefCount = 0;

namespace {

bool IsRunningInExplorer() {
    wchar_t path[MAX_PATH]{};
    if (!GetModuleFileNameW(nullptr, path, MAX_PATH)) return false;
    const wchar_t* name = PathFindFileNameW(path);
    return name && _wcsicmp(name, L"explorer.exe") == 0;
}

class CClassFactory final : public IClassFactory {
public:
    CClassFactory() { DllAddRef(); }
    ~CClassFactory() { DllRelease(); }

    IFACEMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, IID_IClassFactory)) {
            *ppv = static_cast<IClassFactory*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }

    IFACEMETHODIMP_(ULONG) AddRef() override {
        return static_cast<ULONG>(InterlockedIncrement(&m_ref));
    }

    IFACEMETHODIMP_(ULONG) Release() override {
        ULONG r = static_cast<ULONG>(InterlockedDecrement(&m_ref));
        if (r == 0) delete this;
        return r;
    }

    IFACEMETHODIMP CreateInstance(IUnknown* pUnkOuter, REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        *ppv = nullptr;
        if (pUnkOuter) return CLASS_E_NOAGGREGATION;
        return CreateEverythingSearchFolderInstance(riid, ppv);
    }

    IFACEMETHODIMP LockServer(BOOL fLock) override {
        if (fLock) DllAddRef();
        else DllRelease();
        return S_OK;
    }

private:
    LONG m_ref = 1;
};

HRESULT SetRegString(HKEY root, const std::wstring& subKey, const wchar_t* valueName, const std::wstring& value) {
    HKEY hKey = nullptr;
    LSTATUS st = RegCreateKeyExW(root, subKey.c_str(), 0, nullptr, 0, KEY_WRITE, nullptr, &hKey, nullptr);
    if (st != ERROR_SUCCESS) return HRESULT_FROM_WIN32(st);
    st = RegSetValueExW(
        hKey, valueName, 0, REG_SZ,
        reinterpret_cast<const BYTE*>(value.c_str()),
        static_cast<DWORD>((value.size() + 1) * sizeof(wchar_t)));
    RegCloseKey(hKey);
    return HRESULT_FROM_WIN32(st);
}

HRESULT SetRegDword(HKEY root, const std::wstring& subKey, const wchar_t* valueName, DWORD value) {
    HKEY hKey = nullptr;
    LSTATUS st = RegCreateKeyExW(root, subKey.c_str(), 0, nullptr, 0, KEY_WRITE, nullptr, &hKey, nullptr);
    if (st != ERROR_SUCCESS) return HRESULT_FROM_WIN32(st);
    st = RegSetValueExW(
        hKey, valueName, 0, REG_DWORD,
        reinterpret_cast<const BYTE*>(&value), sizeof(DWORD));
    RegCloseKey(hKey);
    return HRESULT_FROM_WIN32(st);
}

DWORD WINAPI InitHookThread(LPVOID) {
    Log(L"InitHookThread running inside explorer.exe");
    InstallSearchHooks();
    return 0;
}

} // namespace

} // namespace ees

BOOL APIENTRY DllMain(HINSTANCE hInstance, DWORD dwReason, LPVOID lpReserved) {
    if (dwReason == DLL_PROCESS_ATTACH) {
        ees::g_hInstance = hInstance;
        DisableThreadLibraryCalls(hInstance);
        if (ees::IsRunningInExplorer()) {
            // Install hooks on a worker thread (never call MinHook/LoadLibrary inside loader lock)
            HANDLE hThread = CreateThread(nullptr, 0, ees::InitHookThread, nullptr, 0, nullptr);
            if (hThread) CloseHandle(hThread);
        }
    } else if (dwReason == DLL_PROCESS_DETACH) {
        // Only unhook if explicitly unloaded via FreeLibrary (lpReserved == nullptr).
        // During process termination (lpReserved != nullptr), calling MinHook inside loader lock can deadlock.
        if (lpReserved == nullptr) {
            ees::UninstallSearchHooks();
        }
    }
    return TRUE;
}

STDAPI DllGetClassObject(REFCLSID rclsid, REFIID riid, LPVOID* ppv) {
    if (!ppv) return E_POINTER;
    *ppv = nullptr;
    if (!IsEqualCLSID(rclsid, ees::CLSID_EverythingSearchFolder)) {
        return CLASS_E_CLASSNOTAVAILABLE;
    }
    auto* factory = new (std::nothrow) ees::CClassFactory();
    if (!factory) return E_OUTOFMEMORY;
    HRESULT hr = factory->QueryInterface(riid, ppv);
    factory->Release();
    return hr;
}

STDAPI DllCanUnloadNow() {
    if (ees::AreSearchHooksInstalled()) {
        return S_FALSE;
    }
    return (ees::g_comRefCount == 0) ? S_OK : S_FALSE;
}

// Register under HKLM (required for Administrator/elevated COM activation), falling back to HKCU.
STDAPI DllRegisterServer() {
    wchar_t dllPath[MAX_PATH]{};
    if (!GetModuleFileNameW(ees::g_hInstance, dllPath, MAX_PATH)) {
        return HRESULT_FROM_WIN32(GetLastError());
    }

    auto registerInRoot = [&](HKEY root) -> HRESULT {
        const std::wstring clsidBase = std::wstring(L"Software\\Classes\\CLSID\\") + ees::kClsidString;
        HRESULT hr = ees::SetRegString(root, clsidBase, nullptr, L"Everything Search Results");
        if (FAILED(hr)) return hr;
        hr = ees::SetRegString(root, clsidBase + L"\\InprocServer32", nullptr, dllPath);
        if (FAILED(hr)) return hr;
        hr = ees::SetRegString(root, clsidBase + L"\\InprocServer32", L"ThreadingModel", L"Apartment");
        if (FAILED(hr)) return hr;
        hr = ees::SetRegDword(root, clsidBase + L"\\ShellFolder", L"Attributes", 0xA0000000u);
        return hr;
    };

    HRESULT hrLm = registerInRoot(HKEY_LOCAL_MACHINE);
    HRESULT hrCu = registerInRoot(HKEY_CURRENT_USER);
    if (FAILED(hrLm) && FAILED(hrCu)) {
        return hrLm;
    }

    ees::Log(L"DllRegisterServer succeeded (HKLM=0x%08X, HKCU=0x%08X): %s", hrLm, hrCu, dllPath);
    return S_OK;
}

STDAPI DllUnregisterServer() {
    const std::wstring clsidBase = std::wstring(L"Software\\Classes\\CLSID\\") + ees::kClsidString;
    RegDeleteTreeW(HKEY_LOCAL_MACHINE, clsidBase.c_str());
    RegDeleteTreeW(HKEY_CURRENT_USER, clsidBase.c_str());
    ees::Log(L"DllUnregisterServer succeeded.");
    return S_OK;
}
