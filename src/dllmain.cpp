#include "common_guids.h"
#include "everything_ipc.h"
#include "log.h"
#include "search_hook.h"
#include "shell_folder.h"

#include <windows.h>
#include <knownfolders.h>
#include <ocidl.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <string>
#include <vector>

namespace ees {

HINSTANCE g_hInstance = nullptr;
LONG g_comRefCount = 0;
bool g_isExplorer = false;

namespace {

// EES-R12: dynamically sized GetModuleFileNameW helper to avoid MAX_PATH truncation
std::wstring GetModulePathSafe(HMODULE hMod) {
    std::vector<wchar_t> buf(MAX_PATH, L'\0');
    for (;;) {
        DWORD n = GetModuleFileNameW(hMod, buf.data(), static_cast<DWORD>(buf.size()));
        if (n == 0) return {};
        if (n < buf.size() - 1) {
            return std::wstring(buf.data(), n);
        }
        if (buf.size() >= 32768) return {};
        buf.resize(buf.size() * 2, L'\0');
    }
}

bool DetectRunningInExplorer() {
    std::wstring path = GetModulePathSafe(nullptr);
    if (path.empty()) return false;
    const wchar_t* name = PathFindFileNameW(path.c_str());
    return name && _wcsicmp(name, L"explorer.exe") == 0;
}

// Lightweight IShellIconOverlayIdentifier so Windows Explorer (including /factory
// folder processes) natively loads our DLL on startup without a resident loader.
// GetOverlayInfo() returns E_FAIL so it consumes ZERO overlay slots and IsMemberOf()
// is never called afterward (zero runtime overhead).
class CEverythingAutoload final : public IShellIconOverlayIdentifier {
public:
    CEverythingAutoload() { DllAddRef(); }
    ~CEverythingAutoload() { DllRelease(); }

    IFACEMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, IID_IShellIconOverlayIdentifier)) {
            *ppv = static_cast<IShellIconOverlayIdentifier*>(this);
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

    IFACEMETHODIMP IsMemberOf(LPCWSTR, DWORD) override {
        return S_FALSE;
    }

    IFACEMETHODIMP GetOverlayInfo(LPWSTR, int, int*, DWORD*) override {
        // DLL is already loaded and pinned inside explorer.exe by DllMain;
        // returning E_FAIL tells Explorer not to allocate an overlay slot.
        return E_FAIL;
    }

    IFACEMETHODIMP GetPriority(int* pPriority) override {
        if (!pPriority) return E_POINTER;
        *pPriority = 100;
        return S_OK;
    }

private:
    LONG m_ref = 1;
};

class CClassFactory final : public IClassFactory {
public:
    explicit CClassFactory(bool isAutoload = false) : m_isAutoload(isAutoload) { DllAddRef(); }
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
        if (m_isAutoload) {
            auto* loader = new (std::nothrow) CEverythingAutoload();
            if (!loader) return E_OUTOFMEMORY;
            HRESULT hr = loader->QueryInterface(riid, ppv);
            loader->Release();
            return hr;
        }
        return CreateEverythingSearchFolderInstance(riid, ppv);
    }

    IFACEMETHODIMP LockServer(BOOL fLock) override {
        if (fLock) DllAddRef();
        else DllRelease();
        return S_OK;
    }

private:
    LONG m_ref = 1;
    bool m_isAutoload = false;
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
        ees::g_isExplorer = ees::DetectRunningInExplorer();
        if (ees::g_isExplorer) {
            // EES-001: pin the module so it can never be unloaded while hooks / background
            // threads / hooked code are live inside explorer.exe. This also removes the need
            // to call MinHook or do I/O in DLL_PROCESS_DETACH (Loader Lock).
            HMODULE pinned = nullptr;
            if (GetModuleHandleExW(
                    GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                    reinterpret_cast<LPCWSTR>(&ees::InitHookThread), &pinned)) {
                // Install hooks on a worker thread (never call MinHook/LoadLibrary inside loader lock)
                HANDLE hThread = CreateThread(nullptr, 0, ees::InitHookThread, nullptr, 0, nullptr);
                if (hThread) CloseHandle(hThread);
            }
        }
    } else if (dwReason == DLL_PROCESS_DETACH) {
        // EES-R08: in non-explorer hosts that explicitly unload via FreeLibrary, unregister
        // our IPC reply window class so a reload cannot jump to a stale WndProc.
        // In explorer.exe the DLL is pinned and only detaches at process exit (lpReserved != nullptr).
        if (lpReserved == nullptr && !ees::g_isExplorer) {
            ees::UnregisterReplyWndClass();
        }
    }
    return TRUE;
}

STDAPI DllGetClassObject(REFCLSID rclsid, REFIID riid, LPVOID* ppv) {
    if (!ppv) return E_POINTER;
    *ppv = nullptr;
    const bool isFolder = IsEqualCLSID(rclsid, ees::CLSID_EverythingSearchFolder);
    const bool isBho = IsEqualCLSID(rclsid, ees::CLSID_EverythingSearchBho);
    if (!isFolder && !isBho) {
        return CLASS_E_CLASSNOTAVAILABLE;
    }
    auto* factory = new (std::nothrow) ees::CClassFactory(isBho);
    if (!factory) return E_OUTOFMEMORY;
    HRESULT hr = factory->QueryInterface(riid, ppv);
    factory->Release();
    return hr;
}

STDAPI DllCanUnloadNow() {
    if (ees::AreSearchHooksInstalled() || ees::g_isExplorer) {
        return S_FALSE;
    }
    return (ees::g_comRefCount == 0) ? S_OK : S_FALSE;
}

// Register under HKLM (required for Administrator/elevated COM activation), falling back to HKCU.
STDAPI DllRegisterServer() {
    std::wstring dllPath = ees::GetModulePathSafe(ees::g_hInstance);
    if (dllPath.empty()) {
        DWORD err = GetLastError();
        return HRESULT_FROM_WIN32(err ? err : ERROR_INSUFFICIENT_BUFFER);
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

    const std::wstring clsidBase = std::wstring(L"Software\\Classes\\CLSID\\") + ees::kClsidString;
    const std::wstring bhoClsidBase = std::wstring(L"Software\\Classes\\CLSID\\") + ees::kBhoClsidString;
    const std::wstring overlayEntry =
        L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\ShellIconOverlayIdentifiers\\  EverythingExplorerSearch";
    const std::wstring oldBhoEntry =
        std::wstring(L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\Browser Helper Objects\\") +
        ees::kBhoClsidString;

    auto registerAutoloadInHklm = [&]() -> HRESULT {
        // Clean up legacy BHO entry if present
        RegDeleteTreeW(HKEY_LOCAL_MACHINE, oldBhoEntry.c_str());

        HRESULT hr = ees::SetRegString(HKEY_LOCAL_MACHINE, bhoClsidBase, nullptr, L"Everything Explorer Search Autoload");
        if (FAILED(hr)) return hr;
        hr = ees::SetRegString(HKEY_LOCAL_MACHINE, bhoClsidBase + L"\\InprocServer32", nullptr, dllPath);
        if (FAILED(hr)) return hr;
        hr = ees::SetRegString(HKEY_LOCAL_MACHINE, bhoClsidBase + L"\\InprocServer32", L"ThreadingModel", L"Apartment");
        if (FAILED(hr)) return hr;
        hr = ees::SetRegString(HKEY_LOCAL_MACHINE, overlayEntry, nullptr, ees::kBhoClsidString);
        return hr;
    };

    // EES-004 / EES-R02: only register machine-wide (HKLM) when the DLL lives in an OS-verified
    // admin-only directory (Program Files or System32), never trusting forgeable env vars or %SystemRoot%\Temp.
    auto isUnderDir = [&](const std::wstring& dir) -> bool {
        if (dir.empty()) return false;
        std::wstring b = dir;
        if (b.back() != L'\\') b.push_back(L'\\');
        return dllPath.size() > b.size() && _wcsnicmp(dllPath.c_str(), b.c_str(), b.size()) == 0;
    };
    auto getKnownDir = [](REFKNOWNFOLDERID rfid) -> std::wstring {
        PWSTR p = nullptr;
        std::wstring out;
        if (SUCCEEDED(SHGetKnownFolderPath(rfid, KF_FLAG_DEFAULT, nullptr, &p)) && p) {
            out.assign(p);
            CoTaskMemFree(p);
        }
        return out;
    };
    std::wstring sysDir;
    {
        UINT need = GetSystemDirectoryW(nullptr, 0);
        if (need > 0) {
            std::vector<wchar_t> buf(need + 1, L'\0');
            UINT got = GetSystemDirectoryW(buf.data(), static_cast<UINT>(buf.size()));
            if (got > 0 && got < buf.size()) sysDir.assign(buf.data(), got);
        }
    }
    const bool protectedLocation =
        isUnderDir(getKnownDir(FOLDERID_ProgramFilesX64)) ||
        isUnderDir(getKnownDir(FOLDERID_ProgramFiles)) ||
        isUnderDir(sysDir);

    HRESULT hrLm = HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED);
    if (protectedLocation) {
        hrLm = registerInRoot(HKEY_LOCAL_MACHINE);
        if (SUCCEEDED(hrLm)) {
            hrLm = registerAutoloadInHklm();
        }
        if (FAILED(hrLm)) {
            RegDeleteTreeW(HKEY_LOCAL_MACHINE, clsidBase.c_str()); // rollback partial keys
            RegDeleteTreeW(HKEY_LOCAL_MACHINE, bhoClsidBase.c_str());
            RegDeleteTreeW(HKEY_LOCAL_MACHINE, overlayEntry.c_str());
        }
    } else {
        ees::Log(L"DllRegisterServer: DLL is in a user-writable location, skipping HKLM/autoload registration.");
    }

    HRESULT hrCu = registerInRoot(HKEY_CURRENT_USER);
    if (FAILED(hrCu)) {
        RegDeleteTreeW(HKEY_CURRENT_USER, clsidBase.c_str()); // rollback
        if (FAILED(hrLm)) return hrCu;
    }

    ees::Log(L"DllRegisterServer succeeded (HKLM=0x%08X, HKCU=0x%08X): %s", hrLm, hrCu, dllPath.c_str());
    return S_OK;
}

STDAPI DllUnregisterServer() {
    const std::wstring clsidBase = std::wstring(L"Software\\Classes\\CLSID\\") + ees::kClsidString;
    const std::wstring bhoClsidBase = std::wstring(L"Software\\Classes\\CLSID\\") + ees::kBhoClsidString;
    const std::wstring overlayEntry =
        L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\ShellIconOverlayIdentifiers\\  EverythingExplorerSearch";
    const std::wstring oldBhoEntry =
        std::wstring(L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\Browser Helper Objects\\") +
        ees::kBhoClsidString;
    LSTATUS lm = RegDeleteTreeW(HKEY_LOCAL_MACHINE, clsidBase.c_str());
    LSTATUS bho1 = RegDeleteTreeW(HKEY_LOCAL_MACHINE, bhoClsidBase.c_str());
    LSTATUS ovl = RegDeleteTreeW(HKEY_LOCAL_MACHINE, overlayEntry.c_str());
    RegDeleteTreeW(HKEY_LOCAL_MACHINE, oldBhoEntry.c_str());
    LSTATUS cu = RegDeleteTreeW(HKEY_CURRENT_USER, clsidBase.c_str());
    auto good = [](LSTATUS s) { return s == ERROR_SUCCESS || s == ERROR_FILE_NOT_FOUND; };
    if (!good(cu)) return HRESULT_FROM_WIN32(cu);
    if (!good(lm)) {
        ees::Log(L"DllUnregisterServer: HKLM delete failed (%ld), run elevated to remove it.", lm);
        return HRESULT_FROM_WIN32(lm);
    }
    if (!good(bho1)) return HRESULT_FROM_WIN32(bho1);
    if (!good(ovl)) return HRESULT_FROM_WIN32(ovl);
    ees::Log(L"DllUnregisterServer succeeded.");
    return S_OK;
}
