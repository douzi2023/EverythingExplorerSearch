#include "search_hook.h"
#include "common_guids.h"
#include "everything_ipc.h"
#include "log.h"
#include "pidl_util.h"
#include "shell_folder.h"

#include <MinHook.h>
#include <windows.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <atomic>
#include <cwctype>
#include <string>
#include <vector>

namespace ees {

namespace {

std::atomic<bool> g_hooksInstalled{false};
std::atomic<bool> g_browseHooked{false};
std::atomic<bool> g_stopWatcher{false};
thread_local bool g_inHook = false;

struct ScopedBoolGuard {
    bool& flag;
    bool prev;
    explicit ScopedBoolGuard(bool& f) : flag(f), prev(f) { flag = true; }
    ~ScopedBoolGuard() { flag = prev; }
};

using PfnBrowseObject = HRESULT(STDMETHODCALLTYPE*)(
    IShellBrowser* pThis, PCUIDLIST_RELATIVE pidl, UINT wFlags);

PfnBrowseObject g_origBrowseObject = nullptr;

// {04731B67-D933-450A-90E6-4ACD2E9408FE} CLSID_SearchFolder
constexpr CLSID kClsidSearchFolder = {
    0x04731b67, 0xd933, 0x450a, { 0x90, 0xe6, 0x4a, 0xcd, 0x2e, 0x94, 0x08, 0xfe }
};
// {B2952B16-0E07-4E5A-B993-58C52CB94CAE} CLSID_DBFolder (Windows 10 Search Results)
constexpr CLSID kClsidDBFolder = {
    0xb2952b16, 0x0e07, 0x4e5a, { 0xb9, 0x93, 0x58, 0xc5, 0x2c, 0xb9, 0x4c, 0xae }
};

bool IsEverythingRunning() {
    return FindWindowW(L"EVERYTHING_TASKBAR_NOTIFICATION", nullptr) != nullptr;
}

bool IsReadableMemory(const void* ptr) {
    if (!ptr) return false;
    MEMORY_BASIC_INFORMATION mbi{};
    if (!VirtualQuery(ptr, &mbi, sizeof(mbi))) return false;
    if (mbi.State != MEM_COMMIT) return false;
    const DWORD prot = mbi.Protect & 0xFF;
    return prot != PAGE_NOACCESS && (mbi.Protect & PAGE_GUARD) == 0;
}

int HexVal(wchar_t c) {
    if (c >= L'0' && c <= L'9') return c - L'0';
    if (c >= L'a' && c <= L'f') return 10 + (c - L'a');
    if (c >= L'A' && c <= L'F') return 10 + (c - L'A');
    return -1;
}

std::wstring UrlDecodeUtf8(const std::wstring& encoded) {
    std::string bytes;
    bytes.reserve(encoded.size());
    for (size_t i = 0; i < encoded.size(); ++i) {
        if (encoded[i] == L'%' && i + 2 < encoded.size()) {
            int hi = HexVal(encoded[i + 1]);
            int lo = HexVal(encoded[i + 2]);
            if (hi >= 0 && lo >= 0) {
                bytes.push_back(static_cast<char>((hi << 4) | lo));
                i += 2;
                continue;
            }
        } else if (encoded[i] == L'+') {
            bytes.push_back(' ');
            continue;
        }
        wchar_t wc = encoded[i];
        char tmp[4]{};
        int n = WideCharToMultiByte(CP_UTF8, 0, &wc, 1, tmp, sizeof(tmp), nullptr, nullptr);
        if (n > 0) bytes.append(tmp, n);
    }

    if (bytes.empty()) return {};
    int wlen = MultiByteToWideChar(CP_UTF8, 0, bytes.data(), static_cast<int>(bytes.size()), nullptr, 0);
    if (wlen <= 0) return {};
    std::wstring out(static_cast<size_t>(wlen), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, bytes.data(), static_cast<int>(bytes.size()), out.data(), wlen);
    return out;
}

std::wstring Trim(const std::wstring& s) {
    size_t start = s.find_first_not_of(L" \t\r\n");
    if (start == std::wstring::npos) return {};
    size_t end = s.find_last_not_of(L" \t\r\n");
    return s.substr(start, end - start + 1);
}

bool LooksLikeFileSystemPath(const std::wstring& path) {
    if (path.size() >= 2 && std::iswalpha(path[0]) && path[1] == L':') {
        return true;
    }
    if (path.size() >= 2 && path[0] == L'\\' && path[1] == L'\\') {
        return true;
    }
    return false;
}

// Parse Windows Explorer search-ms: URI into (scopeDir, keyword)
// Example:
// search-ms:displayname=Search%20Results%20in%20Work&crumb=System.Generic.String%3Ahello&crumb=location:D%3A%5CWork
bool ParseSearchMsUri(const std::wstring& uri, std::wstring& outScope, std::wstring& outKeyword) {
    if (_wcsnicmp(uri.c_str(), L"search-ms:", 10) != 0) {
        return false;
    }

    std::wstring body = uri.substr(10);
    std::vector<std::wstring> keywords;

    size_t pos = 0;
    while (pos < body.size()) {
        size_t amp = body.find(L'&', pos);
        std::wstring part = (amp == std::wstring::npos) ? body.substr(pos) : body.substr(pos, amp - pos);
        pos = (amp == std::wstring::npos) ? body.size() : amp + 1;

        size_t eq = part.find(L'=');
        if (eq == std::wstring::npos) continue;
        std::wstring key = part.substr(0, eq);
        std::wstring val = UrlDecodeUtf8(part.substr(eq + 1));

        if (_wcsicmp(key.c_str(), L"crumb") == 0) {
            if (_wcsnicmp(val.c_str(), L"location:", 9) == 0) {
                std::wstring loc = Trim(val.substr(9));
                if (LooksLikeFileSystemPath(loc)) {
                    outScope = loc;
                }
            } else {
                size_t colon = val.find(L':');
                std::wstring kw = (colon != std::wstring::npos) ? val.substr(colon + 1) : val;
                while (!kw.empty() && (kw[0] == L'~' || kw[0] == L'<' || kw[0] == L'=')) {
                    kw.erase(kw.begin());
                }
                kw = Trim(kw);
                if (!kw.empty()) {
                    keywords.push_back(kw);
                }
            }
        }
    }

    for (size_t i = 0; i < keywords.size(); ++i) {
        if (i > 0) outKeyword.push_back(L' ');
        outKeyword += keywords[i];
    }

    return !outKeyword.empty();
}

std::wstring GetPidlName(PCIDLIST_ABSOLUTE pidl, SIGDN sigdn) {
    if (!pidl) return {};
    PWSTR str = nullptr;
    if (SUCCEEDED(SHGetNameFromIDList(pidl, sigdn, &str)) && str) {
        std::wstring out(str);
        CoTaskMemFree(str);
        return out;
    }
    return {};
}

bool IsSearchFolderPidl(PCIDLIST_ABSOLUTE pidl, const std::wstring& url,
                        const std::wstring& parsing, const std::wstring& display) {
    if (!pidl) return false;

    IPersist* persist = nullptr;
    if (SUCCEEDED(SHBindToObject(nullptr, pidl, nullptr, IID_PPV_ARGS(&persist))) && persist) {
        CLSID clsid{};
        HRESULT hr = persist->GetClassID(&clsid);
        persist->Release();
        if (SUCCEEDED(hr)) {
            if (IsEqualCLSID(clsid, kClsidSearchFolder) || IsEqualCLSID(clsid, kClsidDBFolder)) {
                return true;
            }
            if (IsEqualCLSID(clsid, CLSID_EverythingSearchFolder)) {
                return false;
            }
        }
    }

    // Fallback for Windows 10 Explorer search PIDLs whose parsing name is "<Search Results in X>&<query>"
    if (url.empty() && !display.empty() && parsing.size() > display.size() + 1) {
        size_t pos = parsing.size() - display.size();
        if (parsing[pos - 1] == L'&' && parsing.compare(pos, display.size(), display) == 0) {
            return true;
        }
    }
    return false;
}

// Extract the current folder's filesystem path as search scope.
// If the user is already inside CEverythingSearchFolder, inherit its original scopeDir
// so nested/follow-up searches stay scoped to the original folder.
std::wstring GetCurrentBrowserFolderPath(IShellBrowser* psb) {
    if (!psb) return {};
    IShellView* psv = nullptr;
    if (FAILED(psb->QueryActiveShellView(&psv)) || !psv) return {};

    std::wstring result;
    IFolderView* pfv = nullptr;
    if (SUCCEEDED(psv->QueryInterface(IID_PPV_ARGS(&pfv))) && pfv) {
        IPersistFolder2* ppf2 = nullptr;
        if (SUCCEEDED(pfv->GetFolder(IID_PPV_ARGS(&ppf2))) && ppf2) {
            PIDLIST_ABSOLUTE curPidl = nullptr;
            if (SUCCEEDED(ppf2->GetCurFolder(&curPidl)) && curPidl) {
                CLSID clsid{};
                if (SUCCEEDED(ppf2->GetClassID(&clsid)) &&
                    IsEqualCLSID(clsid, CLSID_EverythingSearchFolder)) {
                    PCUITEMID_CHILD lastChild = ILFindLastID(curPidl);
                    std::wstring q, t, scope;
                    if (ParseQueryFolderChildPidl(lastChild, q, t, &scope)) {
                        result = scope;
                    }
                } else {
                    result = GetPidlName(curPidl, SIGDN_FILESYSPATH);
                }
                ILFree(curPidl);
            }
            ppf2->Release();
        }
        pfv->Release();
    }
    psv->Release();
    return result;
}

HRESULT STDMETHODCALLTYPE HookedBrowseObject(
    IShellBrowser* pThis, PCUIDLIST_RELATIVE pidl, UINT wFlags) {
    const bool isAbsolute =
        pidl != nullptr &&
        (wFlags & (SBSP_RELATIVE | SBSP_PARENT | SBSP_NAVIGATEBACK | SBSP_NAVIGATEFORWARD)) == 0;

    if (!g_inHook && isAbsolute) {
        auto absPidl = reinterpret_cast<PCIDLIST_ABSOLUTE>(pidl);

        // Fast-prune: never re-intercept our own Everything query folder PIDLs
        if (IsValidPidlItem(ILFindLastID(absPidl), PidlItemType::QueryFolder)) {
            return g_origBrowseObject(pThis, pidl, wFlags);
        }

        // Fast-prune: normal filesystem directories (X:\..., \\server\...) and our root CLSID
        // skip SIGDN_URL / SIGDN_NORMALDISPLAY / SHBindToObject completely.
        std::wstring parsing = GetPidlName(absPidl, SIGDN_DESKTOPABSOLUTEPARSING);
        if (LooksLikeFileSystemPath(parsing) ||
            parsing.find(kClsidString) != std::wstring::npos) {
            return g_origBrowseObject(pThis, pidl, wFlags);
        }

        std::wstring scope, keyword;
        bool isSearch = false;

        if (_wcsnicmp(parsing.c_str(), L"search-ms:", 10) == 0) {
            isSearch = ParseSearchMsUri(parsing, scope, keyword);
        } else {
            std::wstring url = GetPidlName(absPidl, SIGDN_URL);
            if (_wcsnicmp(url.c_str(), L"search-ms:", 10) == 0) {
                isSearch = ParseSearchMsUri(url, scope, keyword);
            } else if (_wcsnicmp(url.c_str(), L"file:", 5) != 0) {
                std::wstring display = GetPidlName(absPidl, SIGDN_NORMALDISPLAY);
                if (IsSearchFolderPidl(absPidl, url, parsing, display)) {
                    keyword = Trim(display);
                    if (keyword.empty()) {
                        size_t amp = parsing.rfind(L'&');
                        if (amp != std::wstring::npos && amp + 1 < parsing.size()) {
                            keyword = Trim(parsing.substr(amp + 1));
                        }
                    }
                    if (!keyword.empty()) {
                        scope = GetCurrentBrowserFolderPath(pThis);
                        isSearch = true;
                    }
                }
            }
        }

        if (isSearch && !keyword.empty() && IsEverythingRunning()) {
            PIDLIST_ABSOLUTE evPidl = nullptr;
            {
                ScopedBoolGuard guard(g_inHook);
                evPidl = CreateEverythingSearchAbsolutePidl(scope, keyword);
            }
            if (evPidl) {
                Log(L"BrowseObject -> redirected to Everything! scope='%s', kw='%s'",
                    scope.c_str(), keyword.c_str());
                HRESULT hr = g_origBrowseObject(
                    pThis, reinterpret_cast<PCUIDLIST_RELATIVE>(evPidl), wFlags);
                ILFree(evPidl);
                return hr;
            }
        }
    }

    return g_origBrowseObject(pThis, pidl, wFlags);
}

// Obtain the *real* in-process IShellBrowser of a CabinetWClass window.
// (IShellWindows::Item hands out COM proxies for windows living in other explorer.exe
// processes, so hooking its vtable never intercepts the real navigation.)
// WM_USER+7 on a CabinetWClass/ShellTabWindowClass window returns an IShellBrowser* (no AddRef).
BOOL CALLBACK EnumBrowserChildren(HWND hwnd, LPARAM lp) {
    DWORD_PTR result = 0;
    wchar_t cls[64]{};
    GetClassNameW(hwnd, cls, _countof(cls));
    if (_wcsicmp(cls, L"ShellTabWindowClass") != 0) return TRUE;
    LRESULT ok = SendMessageTimeoutW(hwnd, WM_USER + 7, 0, 0, SMTO_ABORTIFHUNG | SMTO_BLOCK, 1000, &result);
    if (ok && result) {
        *reinterpret_cast<IShellBrowser**>(lp) = reinterpret_cast<IShellBrowser*>(result);
        return FALSE;
    }
    return TRUE;
}

BOOL CALLBACK EnumBrowserWindows(HWND hwnd, LPARAM lp) {
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid != GetCurrentProcessId()) return TRUE;
    wchar_t cls[64]{};
    GetClassNameW(hwnd, cls, _countof(cls));
    if (_wcsicmp(cls, L"CabinetWClass") != 0) return TRUE;
    DWORD_PTR result = 0;
    if (SendMessageTimeoutW(hwnd, WM_USER + 7, 0, 0, SMTO_ABORTIFHUNG | SMTO_BLOCK, 1000, &result) && result) {
        *reinterpret_cast<IShellBrowser**>(lp) = reinterpret_cast<IShellBrowser*>(result);
        return FALSE;
    }
    // Win10: the browser may answer on a child (ShellTabWindowClass)
    EnumChildWindows(hwnd, EnumBrowserChildren, lp);
    return *reinterpret_cast<IShellBrowser**>(lp) ? FALSE : TRUE;
}

bool TryHookShellBrowserVtable() {
    if (g_browseHooked.load()) return true;

    IShellBrowser* psb = nullptr;
    EnumWindows(EnumBrowserWindows, reinterpret_cast<LPARAM>(&psb));
    if (!psb || !IsReadableMemory(psb)) return false;

    void** vtable = *reinterpret_cast<void***>(psb);
    if (!IsReadableMemory(vtable) || !IsReadableMemory(&vtable[11])) return false;

    void* pBrowseObj = vtable[11]; // IShellBrowser::BrowseObject
    if (!pBrowseObj || g_browseHooked.exchange(true)) return g_browseHooked.load();

    MH_STATUS st = MH_CreateHook(
        pBrowseObj, reinterpret_cast<LPVOID>(&HookedBrowseObject),
        reinterpret_cast<LPVOID*>(&g_origBrowseObject));
    if (st == MH_OK) st = MH_EnableHook(pBrowseObj);
    if (st == MH_OK) {
        HMODULE hm = nullptr;
        wchar_t modName[MAX_PATH]{};
        if (GetModuleHandleExW(
                GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                reinterpret_cast<LPCWSTR>(pBrowseObj), &hm)) {
            GetModuleFileNameW(hm, modName, _countof(modName));
        }
        Log(L"Hooked REAL IShellBrowser::BrowseObject at %p (module %s)", pBrowseObj, modName);
        return true;
    }

    g_browseHooked = false;
    Log(L"Failed to hook IShellBrowser::BrowseObject (%d)", static_cast<int>(st));
    return false;
}

DWORD WINAPI ShellBrowserHookWatcher(LPVOID) {
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    Log(L"ShellBrowserHookWatcher started (waiting for an Explorer window to grab IShellBrowser vtable)...");
    while (!g_stopWatcher.load() && !g_browseHooked.load()) {
        if (TryHookShellBrowserVtable()) {
            break;
        }
        Sleep(500);
    }
    CoUninitialize();
    return 0;
}

} // namespace

bool InstallSearchHooks() {
    if (g_hooksInstalled.exchange(true)) {
        return true;
    }

    MH_STATUS st = MH_Initialize();
    if (st != MH_OK && st != MH_ERROR_ALREADY_INITIALIZED) {
        Log(L"InstallSearchHooks: MH_Initialize failed (%d)", static_cast<int>(st));
        g_hooksInstalled = false;
        return false;
    }

    g_stopWatcher = false;
    HANDLE hWatcher = CreateThread(nullptr, 0, ShellBrowserHookWatcher, nullptr, 0, nullptr);
    if (hWatcher) {
        CloseHandle(hWatcher);
    }

    Log(L"InstallSearchHooks complete (BrowseObject-only mode).");
    return true;
}

bool AreSearchHooksInstalled() {
    return g_hooksInstalled.load();
}

void UninstallSearchHooks() {
    g_stopWatcher = true;
    if (!g_hooksInstalled.exchange(false)) {
        return;
    }
    MH_DisableHook(MH_ALL_HOOKS);
    MH_Uninitialize();
    g_browseHooked = false;
    Log(L"UninstallSearchHooks complete.");
}

} // namespace ees
