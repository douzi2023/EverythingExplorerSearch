#include "search_hook.h"
#include "common_guids.h"
#include "everything_ipc.h"
#include "log.h"
#include "pidl_util.h"
#include "search_history.h"
#include "shell_folder.h"

#include <MinHook.h>
#include <windows.h>
#include <commctrl.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <uiautomation.h>
#include <atomic>
#include <cwctype>
#include <mutex>
#include <string>
#include <unordered_map>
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

bool IsReadableRange(const void* ptr, size_t size) {
    if (!ptr) return false;
    MEMORY_BASIC_INFORMATION mbi{};
    if (!VirtualQuery(ptr, &mbi, sizeof(mbi))) return false;
    if (mbi.State != MEM_COMMIT) return false;
    if (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) return false;
    constexpr DWORD kReadable = PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY |
                                PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;
    if ((mbi.Protect & kReadable) == 0) return false; // excludes PAGE_EXECUTE (unreadable)
    const auto start = reinterpret_cast<uintptr_t>(ptr);
    const auto base = reinterpret_cast<uintptr_t>(mbi.BaseAddress);
    if (start < base) return false;
    const uintptr_t offset = start - base;
    return mbi.RegionSize >= offset && (mbi.RegionSize - offset) >= size;
}

bool IsReadableMemory(const void* ptr) {
    return IsReadableRange(ptr, sizeof(void*));
}

bool IsExecutableAddress(const void* ptr) {
    MEMORY_BASIC_INFORMATION mbi{};
    if (!ptr || !VirtualQuery(ptr, &mbi, sizeof(mbi)) || mbi.State != MEM_COMMIT) return false;
    return (mbi.Protect & (PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE |
                           PAGE_EXECUTE_WRITECOPY)) != 0;
}

// SEH-guarded read of vtable[11] from an unreferenced IShellBrowser* owned by another thread.
// (No C++ objects with destructors in this function, as required for __try.)
bool SafeReadBrowseObjectSlot(void* psb, void** outFn) {
    __try {
        void** vtable = *reinterpret_cast<void***>(psb);
        if (!IsReadableRange(&vtable[11], sizeof(void*))) return false;
        *outFn = vtable[11];
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// EES-R07: The target must be executable code inside System32\explorerframe.dll (or System32 shell DLLs).
bool IsTrustedBrowseObjectTarget(void* fn) {
    if (!fn || !IsExecutableAddress(fn)) return false;
    HMODULE hm = nullptr;
    if (!GetModuleHandleExW(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCWSTR>(fn), &hm) || !hm) {
        return false;
    }
    wchar_t path[MAX_PATH * 2]{};
    DWORD len = GetModuleFileNameW(hm, path, _countof(path));
    if (len == 0 || len >= _countof(path)) return false;

    wchar_t sysDir[MAX_PATH]{};
    UINT sysLen = GetSystemDirectoryW(sysDir, _countof(sysDir));
    if (sysLen == 0 || sysLen >= _countof(sysDir)) return false;

    std::wstring prefix(sysDir, sysLen);
    if (prefix.back() != L'\\') prefix.push_back(L'\\');
    if (len <= prefix.size() || _wcsnicmp(path, prefix.c_str(), prefix.size()) != 0) {
        return false;
    }

    const wchar_t* relName = path + prefix.size();
    return _wcsicmp(relName, L"explorerframe.dll") == 0 ||
           _wcsicmp(relName, L"shell32.dll") == 0 ||
           _wcsicmp(relName, L"twinui.pcshell.dll") == 0;
}

int HexVal(wchar_t c) {
    if (c >= L'0' && c <= L'9') return c - L'0';
    if (c >= L'a' && c <= L'f') return 10 + (c - L'a');
    if (c >= L'A' && c <= L'F') return 10 + (c - L'A');
    return -1;
}

// EES-011: Decode only %XX UTF-8 sequences while preserving native UTF-16 characters
// (including surrogate pairs) and literal '+' characters.
std::wstring UrlDecodeUtf8(const std::wstring& encoded) {
    std::wstring out;
    out.reserve(encoded.size());
    std::string pctBytes;

    auto flushPct = [&]() {
        if (pctBytes.empty()) return;
        int wlen = MultiByteToWideChar(
            CP_UTF8, 0, pctBytes.data(), static_cast<int>(pctBytes.size()), nullptr, 0);
        if (wlen > 0) {
            size_t oldLen = out.size();
            out.resize(oldLen + static_cast<size_t>(wlen));
            MultiByteToWideChar(
                CP_UTF8, 0, pctBytes.data(), static_cast<int>(pctBytes.size()),
                out.data() + oldLen, wlen);
        }
        pctBytes.clear();
    };

    for (size_t i = 0; i < encoded.size(); ++i) {
        if (encoded[i] == L'%' && i + 2 < encoded.size()) {
            int hi = HexVal(encoded[i + 1]);
            int lo = HexVal(encoded[i + 2]);
            if (hi >= 0 && lo >= 0) {
                pctBytes.push_back(static_cast<char>((hi << 4) | lo));
                i += 2;
                continue;
            }
        }
        flushPct();
        out.push_back(encoded[i]);
    }
    flushPct();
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
    std::vector<std::wstring> scopes;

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
                    scopes.push_back(loc);
                } else if (!loc.empty()) {
                    // Non-filesystem scope (e.g. virtual library/namespace) -> let Windows Search handle it
                    return false;
                }
            } else {
                // EES-010: only accept plain text or System.Generic.String crumbs;
                // fall back to native Windows Search for advanced AQS filters (kind:, datemodified:, size:, etc.).
                constexpr wchar_t kGenericPrefix[] = L"System.Generic.String:";
                constexpr size_t kGenericPrefixLen = _countof(kGenericPrefix) - 1;
                std::wstring kw;
                if (_wcsnicmp(val.c_str(), kGenericPrefix, kGenericPrefixLen) == 0) {
                    kw = val.substr(kGenericPrefixLen);
                    // Strip standard AQS operators (~=, ~<, ~>, =) generated by Explorer,
                    // without stripping literal '~' in filenames like "~$report.docx".
                    if (kw.size() >= 2 && kw[0] == L'~' && (kw[1] == L'=' || kw[1] == L'<' || kw[1] == L'>')) {
                        kw.erase(0, 2);
                    } else if (!kw.empty() && kw[0] == L'=') {
                        kw.erase(0, 1);
                    }
                } else if (val.find(L':') != std::wstring::npos) {
                    // Unsupported AQS property filter -> let Windows Search handle it
                    return false;
                } else {
                    kw = val;
                }
                kw = Trim(kw);
                if (!kw.empty()) {
                    keywords.push_back(kw);
                }
            }
        }
    }

    // EES-R11: Multiple location: crumbs (e.g. Windows Libraries) -> fall back to native Windows Search
    // rather than silently dropping directories.
    if (scopes.size() > 1) {
        return false;
    }
    if (scopes.size() == 1) {
        outScope = scopes[0];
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

    // EES-014: tightened fallback — only match when parsing name does not look like a
    // CLSID namespace (::{...}) and contains search-ms or Search Results indicator alongside &<display>.
    if (url.empty() && !display.empty() && parsing.size() > display.size() + 1 &&
        parsing.compare(0, 2, L"::") != 0) {
        size_t pos = parsing.size() - display.size();
        if (parsing[pos - 1] == L'&' && parsing.compare(pos, display.size(), display) == 0 &&
            (parsing.find(L"search-ms:") != std::wstring::npos ||
             parsing.find(L"Search Results") != std::wstring::npos ||
             parsing.find(L"搜索结果") != std::wstring::npos)) {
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

constexpr UINT WM_EES_LIVE_SEARCH = WM_APP + 0x453;
constexpr UINT_PTR kCabinetSubclassId = 0x45455301;
constexpr UINT_PTR kRestoreFocusTimerId = 0x45455302;
constexpr UINT_PTR kDetailsViewTimerId = 0x45455303;

struct CabinetSearchState {
    HWND wrapperHwnd = nullptr;
    bool subclassed = false;
    std::wstring lastObservedText;
    std::wstring lastAppliedText;
    std::wstring pendingSearchText;
    std::wstring pendingRestoreText;
    ULONGLONG lastChangeTick = 0;
    bool hasUnappliedChange = false;
    bool needRestore = false;
};

std::mutex g_cabinetMtx;
std::unordered_map<HWND, CabinetSearchState> g_cabinetStates;

struct FindChildCtx {
    const wchar_t* targetClass;
    HWND found;
};

BOOL CALLBACK FindChildByClassProc(HWND hwnd, LPARAM lp) {
    auto* ctx = reinterpret_cast<FindChildCtx*>(lp);
    wchar_t cls[64]{};
    if (GetClassNameW(hwnd, cls, _countof(cls)) && _wcsicmp(cls, ctx->targetClass) == 0) {
        ctx->found = hwnd;
        return FALSE;
    }
    return TRUE;
}

HWND FindChildWindowByClass(HWND parent, const wchar_t* className) {
    if (!parent || !IsWindow(parent)) return nullptr;
    FindChildCtx ctx{className, nullptr};
    EnumChildWindows(parent, FindChildByClassProc, reinterpret_cast<LPARAM>(&ctx));
    return ctx.found;
}

bool IsCabinetWindowInCurrentProcess(HWND hwnd) {
    if (!hwnd || !IsWindow(hwnd)) return false;
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid != GetCurrentProcessId()) return false;
    wchar_t cls[64]{};
    return GetClassNameW(hwnd, cls, _countof(cls)) && _wcsicmp(cls, L"CabinetWClass") == 0;
}

HWND GetCabinetHwndFromBrowser(IShellBrowser* psb) {
    if (!psb) return nullptr;
    HWND browserHwnd = nullptr;
    if (FAILED(psb->GetWindow(&browserHwnd)) || !browserHwnd) return nullptr;
    HWND root = GetAncestor(browserHwnd, GA_ROOT);
    return IsCabinetWindowInCurrentProcess(root) ? root : nullptr;
}

// Obtain IShellBrowser* on the UI thread of cabinetHwnd (same-thread SendMessage, safe).
IShellBrowser* GetInThreadShellBrowser(HWND cabinetHwnd) {
    if (!cabinetHwnd || !IsWindow(cabinetHwnd)) return nullptr;
    LRESULT r = SendMessageW(cabinetHwnd, WM_USER + 7, 0, 0);
    if (r) return reinterpret_cast<IShellBrowser*>(r);
    HWND tabHwnd = FindChildWindowByClass(cabinetHwnd, L"ShellTabWindowClass");
    if (tabHwnd) {
        r = SendMessageW(tabHwnd, WM_USER + 7, 0, 0);
        if (r) return reinterpret_cast<IShellBrowser*>(r);
    }
    return nullptr;
}

// Update active CEverythingSearchFolder in place via IEverythingLiveSearch + IShellView::Refresh().
// Returns true if the active view is our EverythingSearchFolder and was refreshed in place.
bool TryInPlaceLiveUpdate(IShellBrowser* psb, const std::wstring& keyword) {
    if (!psb) return false;
    IShellView* psv = nullptr;
    if (FAILED(psb->QueryActiveShellView(&psv)) || !psv) return false;

    bool updated = false;
    IFolderView* pfv = nullptr;
    if (SUCCEEDED(psv->QueryInterface(IID_PPV_ARGS(&pfv))) && pfv) {
        IEverythingLiveSearch* live = nullptr;
        if (SUCCEEDED(pfv->GetFolder(IID_PPV_ARGS(&live))) && live) {
            if (SUCCEEDED(live->UpdateKeyword(keyword.c_str()))) {
                psv->Refresh();
                updated = true;
            }
            live->Release();
        }
        pfv->Release();
    }
    psv->Release();
    return updated;
}

void EnsureDetailsViewMode(IShellBrowser* psb) {
    if (!psb) return;
    IShellView* psv = nullptr;
    if (SUCCEEDED(psb->QueryActiveShellView(&psv)) && psv) {
        IFolderView* pfv = nullptr;
        if (SUCCEEDED(psv->QueryInterface(IID_PPV_ARGS(&pfv))) && pfv) {
            IEverythingLiveSearch* live = nullptr;
            if (SUCCEEDED(pfv->GetFolder(IID_PPV_ARGS(&live))) && live) {
                live->Release();
                pfv->SetCurrentViewMode(FVM_DETAILS);
            }
            pfv->Release();
        }
        psv->Release();
    }
}

bool ExitEverythingSearchToScope(IShellBrowser* psb, HWND cabinetHwnd) {
    if (!psb) return false;
    std::wstring scopeDir;
    bool isEverythingView = false;
    {
        IShellView* psv = nullptr;
        if (SUCCEEDED(psb->QueryActiveShellView(&psv)) && psv) {
            IFolderView* pfv = nullptr;
            if (SUCCEEDED(psv->QueryInterface(IID_PPV_ARGS(&pfv))) && pfv) {
                IEverythingLiveSearch* live = nullptr;
                if (SUCCEEDED(pfv->GetFolder(IID_PPV_ARGS(&live))) && live) {
                    isEverythingView = true;
                    BSTR bScope = nullptr;
                    if (SUCCEEDED(live->GetScopeDir(&bScope)) && bScope) {
                        scopeDir.assign(bScope, SysStringLen(bScope));
                        SysFreeString(bScope);
                    }
                    live->Release();
                }
                pfv->Release();
            }
            psv->Release();
        }
    }
    if (!isEverythingView || !g_origBrowseObject) return false;

    if (cabinetHwnd) {
        std::lock_guard<std::mutex> lock(g_cabinetMtx);
        auto it = g_cabinetStates.find(cabinetHwnd);
        if (it != g_cabinetStates.end()) {
            it->second.lastObservedText.clear();
            it->second.lastAppliedText.clear();
            it->second.pendingSearchText.clear();
            it->second.pendingRestoreText.clear();
            it->second.hasUnappliedChange = false;
            it->second.needRestore = false;
        }
    }

    ScopedBoolGuard guard(g_inHook);
    if (!scopeDir.empty()) {
        PIDLIST_ABSOLUTE scopePidl = nullptr;
        if (SUCCEEDED(SHParseDisplayName(scopeDir.c_str(), nullptr, &scopePidl, 0, nullptr)) && scopePidl) {
            HRESULT hr = g_origBrowseObject(
                psb, reinterpret_cast<PCUIDLIST_RELATIVE>(scopePidl), SBSP_ABSOLUTE | SBSP_SAMEBROWSER);
            ILFree(scopePidl);
            Log(L"ExitEverythingSearchToScope: navigated back to '%s' (hr=0x%08X)", scopeDir.c_str(), hr);
            return SUCCEEDED(hr);
        }
    }

    HRESULT hr = g_origBrowseObject(psb, nullptr, SBSP_NAVIGATEBACK | SBSP_SAMEBROWSER);
    Log(L"ExitEverythingSearchToScope: SBSP_NAVIGATEBACK (hr=0x%08X)", hr);
    return SUCCEEDED(hr);
}

void RestoreFocusToSearchBox(HWND cabinetHwnd) {
    HWND wrapper = FindChildWindowByClass(cabinetHwnd, L"SearchEditBoxWrapperClass");
    if (!wrapper) return;
    HWND editUi = FindWindowExW(wrapper, nullptr, L"DirectUIHWND", nullptr);
    HWND target = editUi ? editUi : wrapper;
    HWND curFocus = GetFocus();
    if (curFocus != target && curFocus != wrapper && !IsChild(wrapper, curFocus)) {
        SetFocus(target);
    }
    // Move caret to end so subsequent typing appends instead of replacing selection
    SendMessageW(target, WM_KEYDOWN, VK_END, 0);
    SendMessageW(target, WM_KEYUP, VK_END, 0);
}

LRESULT CALLBACK CabinetSubclassProc(
    HWND hwnd, UINT uMsg, WPARAM wParam, LPARAM lParam,
    UINT_PTR uIdSubclass, DWORD_PTR) {
    if (uMsg == WM_EES_LIVE_SEARCH) {
        std::wstring text;
        {
            std::lock_guard<std::mutex> lock(g_cabinetMtx);
            auto it = g_cabinetStates.find(hwnd);
            if (it == g_cabinetStates.end()) return 0;
            text = it->second.pendingSearchText;
        }
        if (!IsEverythingRunning()) return 0;

        IShellBrowser* psb = GetInThreadShellBrowser(hwnd);
        if (!psb) return 0;

        std::wstring trimmed = Trim(text);
        if (trimmed.empty()) {
            // Search box was cleared or "Close Search" was clicked -> exit search results back to original folder.
            ExitEverythingSearchToScope(psb, hwnd);
            return 0;
        }

        if (TryInPlaceLiveUpdate(psb, trimmed)) {
            Log(L"LiveSearch: in-place refresh kw='%s'", trimmed.c_str());
            return 0;
        }

        // Not yet in CEverythingSearchFolder: if user typed non-empty text, navigate in and keep focus.
        if (!trimmed.empty() && g_origBrowseObject) {
            std::wstring scope = GetCurrentBrowserFolderPath(psb);
            ScopedBoolGuard guard(g_inHook);
            PIDLIST_ABSOLUTE evPidl = CreateEverythingSearchAbsolutePidl(scope, trimmed);
            if (evPidl) {
                {
                    std::lock_guard<std::mutex> lock(g_cabinetMtx);
                    auto& st = g_cabinetStates[hwnd];
                    st.lastAppliedText = text;
                    st.pendingRestoreText = text;
                    st.needRestore = true;
                }
                g_origBrowseObject(psb, reinterpret_cast<PCUIDLIST_RELATIVE>(evPidl), SBSP_ABSOLUTE);
                ILFree(evPidl);
                SetTimer(hwnd, kRestoreFocusTimerId, 70, nullptr);
            }
        }
        return 0;
    }

    if (uMsg == WM_TIMER && wParam == kRestoreFocusTimerId) {
        KillTimer(hwnd, kRestoreFocusTimerId);
        EnsureDetailsViewMode(GetInThreadShellBrowser(hwnd));
        RestoreFocusToSearchBox(hwnd);
        return 0;
    }

    if (uMsg == WM_TIMER && wParam == kDetailsViewTimerId) {
        KillTimer(hwnd, kDetailsViewTimerId);
        EnsureDetailsViewMode(GetInThreadShellBrowser(hwnd));
        return 0;
    }

    if (uMsg == WM_NCDESTROY) {
        RemoveWindowSubclass(hwnd, CabinetSubclassProc, uIdSubclass);
        std::lock_guard<std::mutex> lock(g_cabinetMtx);
        g_cabinetStates.erase(hwnd);
    }
    return DefSubclassProc(hwnd, uMsg, wParam, lParam);
}

void EnsureCabinetSubclassed(HWND cabinetHwnd) {
    if (!IsCabinetWindowInCurrentProcess(cabinetHwnd)) return;
    // Must be called on cabinetHwnd's UI thread
    if (GetWindowThreadProcessId(cabinetHwnd, nullptr) != GetCurrentThreadId()) return;

    {
        std::lock_guard<std::mutex> lock(g_cabinetMtx);
        if (g_cabinetStates[cabinetHwnd].subclassed) return;
    }

    if (SetWindowSubclass(cabinetHwnd, CabinetSubclassProc, kCabinetSubclassId, 0)) {
        std::lock_guard<std::mutex> lock(g_cabinetMtx);
        g_cabinetStates[cabinetHwnd].subclassed = true;
        Log(L"EnsureCabinetSubclassed: attached live-search subclass to CabinetWClass %p", cabinetHwnd);
    }
}

bool ReadOrRestoreSearchBoxUia(
    IUIAutomation* uia,
    IUIAutomationCondition* editCond,
    HWND wrapperHwnd,
    std::wstring& outText,
    const std::wstring* restoreIfEmpty) {
    if (!uia || !editCond || !wrapperHwnd || !IsWindow(wrapperHwnd)) return false;

    IUIAutomationElement* wrapperElem = nullptr;
    if (FAILED(uia->ElementFromHandle(wrapperHwnd, &wrapperElem)) || !wrapperElem) {
        return false;
    }

    IUIAutomationElement* editElem = nullptr;
    HRESULT hr = wrapperElem->FindFirst(TreeScope_Descendants, editCond, &editElem);
    wrapperElem->Release();
    if (FAILED(hr) || !editElem) {
        return false;
    }

    IUIAutomationValuePattern* valPat = nullptr;
    hr = editElem->GetCurrentPatternAs(UIA_ValuePatternId, IID_PPV_ARGS(&valPat));
    editElem->Release();
    if (FAILED(hr) || !valPat) {
        return false;
    }

    BSTR bstr = nullptr;
    bool ok = false;
    if (SUCCEEDED(valPat->get_CurrentValue(&bstr))) {
        if (bstr) {
            outText.assign(bstr, SysStringLen(bstr));
            SysFreeString(bstr);
        } else {
            outText.clear();
        }
        ok = true;

        // Only restore text if Explorer wiped the box to empty right after initial BrowseObject;
        // never overwrite if the user already typed more characters.
        if (restoreIfEmpty && !restoreIfEmpty->empty() && outText.empty()) {
            BSTR bRestore = SysAllocString(restoreIfEmpty->c_str());
            if (bRestore) {
                if (SUCCEEDED(valPat->SetValue(bRestore))) {
                    outText = *restoreIfEmpty;
                }
                SysFreeString(bRestore);
            }
        }
    }
    valPat->Release();
    return ok;
}

DWORD WINAPI LiveSearchWatcherThread(LPVOID) {
    HRESULT hrCo = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    IUIAutomation* uia = nullptr;
    IUIAutomationCondition* editCond = nullptr;

    if (SUCCEEDED(CoCreateInstance(CLSID_CUIAutomation, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&uia))) && uia) {
        VARIANT vt{};
        vt.vt = VT_I4;
        vt.lVal = UIA_EditControlTypeId;
        uia->CreatePropertyCondition(UIA_ControlTypePropertyId, vt, &editCond);
    }

    if (!uia || !editCond) {
        Log(L"LiveSearchWatcherThread: failed to initialize UIAutomation");
        if (editCond) editCond->Release();
        if (uia) uia->Release();
        if (SUCCEEDED(hrCo)) CoUninitialize();
        return 0;
    }

    Log(L"LiveSearchWatcherThread started.");

    while (!g_stopWatcher.load()) {
        HWND fg = GetForegroundWindow();
        if (!IsCabinetWindowInCurrentProcess(fg)) {
            Sleep(120);
            continue;
        }

        HWND wrapper = nullptr;
        bool isTracked = false;
        bool needRestore = false;
        std::wstring restoreText;
        {
            std::lock_guard<std::mutex> lock(g_cabinetMtx);
            auto it = g_cabinetStates.find(fg);
            if (it != g_cabinetStates.end() && it->second.subclassed) {
                isTracked = true;
                wrapper = it->second.wrapperHwnd;
                needRestore = it->second.needRestore;
                if (needRestore) {
                    restoreText = it->second.pendingRestoreText;
                }
            }
        }

        if (!isTracked) {
            Sleep(100);
            continue;
        }

        if (!wrapper || !IsWindow(wrapper)) {
            wrapper = FindChildWindowByClass(fg, L"SearchEditBoxWrapperClass");
            if (wrapper) {
                std::lock_guard<std::mutex> lock(g_cabinetMtx);
                auto it = g_cabinetStates.find(fg);
                if (it != g_cabinetStates.end()) {
                    it->second.wrapperHwnd = wrapper;
                }
            }
        }

        if (wrapper) {
            std::wstring curText;
            if (ReadOrRestoreSearchBoxUia(uia, editCond, wrapper, curText, needRestore ? &restoreText : nullptr)) {
                bool shouldPost = false;
                const ULONGLONG now = GetTickCount64();
                {
                    std::lock_guard<std::mutex> lock(g_cabinetMtx);
                    auto it = g_cabinetStates.find(fg);
                    if (it != g_cabinetStates.end()) {
                        auto& st = it->second;
                        if (needRestore) {
                            st.needRestore = false;
                            st.lastObservedText = curText;
                            if (curText == restoreText) {
                                st.lastAppliedText = curText;
                                st.hasUnappliedChange = false;
                            }
                        }
                        if (curText != st.lastObservedText) {
                            st.lastObservedText = curText;
                            st.lastChangeTick = now;
                            st.hasUnappliedChange = true;
                        }
                        // 100ms debounce while typing; 30ms fast path when cleared/closed
                        const ULONGLONG debounceMs = curText.empty() ? 30 : 100;
                        if (st.hasUnappliedChange && curText != st.lastAppliedText &&
                            (now - st.lastChangeTick) >= debounceMs) {
                            st.pendingSearchText = curText;
                            st.lastAppliedText = curText;
                            st.hasUnappliedChange = false;
                            shouldPost = true;
                        }
                    }
                }
                if (needRestore) {
                    // Ensure caret stays at end after UIA SetValue
                    HWND editUi = FindWindowExW(wrapper, nullptr, L"DirectUIHWND", nullptr);
                    HWND target = editUi ? editUi : wrapper;
                    PostMessageW(target, WM_KEYDOWN, VK_END, 0);
                    PostMessageW(target, WM_KEYUP, VK_END, 0);
                }
                if (shouldPost) {
                    PostMessageW(fg, WM_EES_LIVE_SEARCH, 0, 0);
                }
            }
        }

        Sleep(70);
    }

    editCond->Release();
    uia->Release();
    if (SUCCEEDED(hrCo)) CoUninitialize();
    return 0;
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
            HWND cabinetHwnd = GetCabinetHwndFromBrowser(pThis);
            if (cabinetHwnd) {
                EnsureCabinetSubclassed(cabinetHwnd);
            }

            // If the active view is ALREADY our EverythingSearchFolder (e.g. user pressed Enter
            // inside the search results page), update and refresh in place without rebuilding the view.
            if (TryInPlaceLiveUpdate(pThis, keyword)) {
                RecordSearchHistory(keyword);
                if (cabinetHwnd) {
                    std::lock_guard<std::mutex> lock(g_cabinetMtx);
                    auto& st = g_cabinetStates[cabinetHwnd];
                    st.lastObservedText = keyword;
                    st.lastAppliedText = keyword;
                    st.hasUnappliedChange = false;
                }
                Log(L"BrowseObject -> in-place live update kw='%s'", keyword.c_str());
                return S_OK;
            }

            // EES-014: extend re-entrancy guard to cover g_origBrowseObject as well
            ScopedBoolGuard guard(g_inHook);
            PIDLIST_ABSOLUTE evPidl = CreateEverythingSearchAbsolutePidl(scope, keyword);
            if (evPidl) {
                RecordSearchHistory(keyword);
                if (cabinetHwnd) {
                    std::lock_guard<std::mutex> lock(g_cabinetMtx);
                    auto& st = g_cabinetStates[cabinetHwnd];
                    st.lastObservedText = keyword;
                    st.lastAppliedText = keyword;
                    st.pendingRestoreText = keyword;
                    st.hasUnappliedChange = false;
                    st.needRestore = true;
                }
                Log(L"BrowseObject -> redirected to Everything! scope='%s', kw='%s'",
                    scope.c_str(), keyword.c_str());
                HRESULT hr = g_origBrowseObject(
                    pThis, reinterpret_cast<PCUIDLIST_RELATIVE>(evPidl), wFlags);
                ILFree(evPidl);
                if (cabinetHwnd) {
                    SetTimer(cabinetHwnd, kRestoreFocusTimerId, 70, nullptr);
                }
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

    void* pBrowseObj = nullptr; // IShellBrowser::BrowseObject (vtable slot 11)
    if (!SafeReadBrowseObjectSlot(psb, &pBrowseObj)) return false;
    if (!IsTrustedBrowseObjectTarget(pBrowseObj)) {
        Log(L"TryHookShellBrowserVtable: BrowseObject target %p is not in a trusted shell module; skipping", pBrowseObj);
        return false;
    }
    if (g_browseHooked.exchange(true)) return g_browseHooked.load();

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
    // EES-015: only call CoUninitialize if CoInitializeEx succeeded
    HRESULT hrCoInit = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    Log(L"ShellBrowserHookWatcher started (waiting for an Explorer window to grab IShellBrowser vtable)...");
    // EES-014: exponential backoff up to 10s so desktop-only explorer.exe does not spin every 500ms forever
    DWORD delayMs = 500;
    while (!g_stopWatcher.load() && !g_browseHooked.load()) {
        if (TryHookShellBrowserVtable()) {
            break;
        }
        Sleep(delayMs);
        if (delayMs < 10000) {
            delayMs = (delayMs * 2 > 10000) ? 10000 : (delayMs * 2);
        }
    }
    if (SUCCEEDED(hrCoInit)) {
        CoUninitialize();
    }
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
    HANDLE hLive = CreateThread(nullptr, 0, LiveSearchWatcherThread, nullptr, 0, nullptr);
    if (hLive) {
        CloseHandle(hLive);
    }

    Log(L"InstallSearchHooks complete (BrowseObject + LiveSearch mode).");
    return true;
}

void NotifySearchViewCreated(HWND hwndOwner) {
    if (!hwndOwner) return;
    HWND cab = GetAncestor(hwndOwner, GA_ROOT);
    if (cab) {
        EnsureCabinetSubclassed(cab);
        SetTimer(cab, kDetailsViewTimerId, 40, nullptr);
    }
}

void HookShellBrowserFromSite(IUnknown* pUnkSite) {
    if (!pUnkSite) return;
    InstallSearchHooks();

    IServiceProvider* sp = nullptr;
    if (FAILED(pUnkSite->QueryInterface(IID_PPV_ARGS(&sp))) || !sp) return;

    IShellBrowser* psb = nullptr;
    if (SUCCEEDED(sp->QueryService(SID_STopLevelBrowser, IID_PPV_ARGS(&psb))) && psb) {
        HWND cab = GetCabinetHwndFromBrowser(psb);
        if (cab) {
            EnsureCabinetSubclassed(cab);
        }
        if (!g_browseHooked.load() && IsReadableMemory(psb)) {
            void* pBrowseObj = nullptr;
            if (SafeReadBrowseObjectSlot(psb, &pBrowseObj) &&
                IsTrustedBrowseObjectTarget(pBrowseObj) &&
                !g_browseHooked.exchange(true)) {
                MH_STATUS st = MH_CreateHook(
                    pBrowseObj, reinterpret_cast<LPVOID>(&HookedBrowseObject),
                    reinterpret_cast<LPVOID*>(&g_origBrowseObject));
                if (st == MH_OK) st = MH_EnableHook(pBrowseObj);
                if (st == MH_OK) {
                    Log(L"HookShellBrowserFromSite: hooked IShellBrowser::BrowseObject at %p directly via BHO", pBrowseObj);
                } else {
                    g_browseHooked = false;
                    Log(L"HookShellBrowserFromSite: MH hook failed (%d)", static_cast<int>(st));
                }
            }
        }
        psb->Release();
    }
    sp->Release();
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
