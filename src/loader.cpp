#include "everything_ipc.h"
#include "common_guids.h"
#include "pidl_util.h"
#include "search_history.h"

#include <windows.h>
#include <shlguid.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <tlhelp32.h>
#include <shellapi.h>
#include <clocale>
#include <cstdio>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace {

std::vector<DWORD> FindExplorerPids() {
    std::vector<DWORD> pids;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return pids;

    PROCESSENTRY32W pe{};
    pe.dwSize = sizeof(pe);
    if (Process32FirstW(snap, &pe)) {
        do {
            if (_wcsicmp(pe.szExeFile, L"explorer.exe") == 0) {
                pids.push_back(pe.th32ProcessID);
            }
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    return pids;
}

bool IsModuleLoadedInProcess(DWORD pid, const wchar_t* moduleFileName) {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32, pid);
    if (snap == INVALID_HANDLE_VALUE) return false;

    MODULEENTRY32W me{};
    me.dwSize = sizeof(me);
    bool found = false;
    if (Module32FirstW(snap, &me)) {
        do {
            if (_wcsicmp(me.szModule, moduleFileName) == 0) {
                found = true;
                break;
            }
        } while (Module32NextW(snap, &me));
    }
    CloseHandle(snap);
    return found;
}

enum class ExplorerTrust {
    Trusted,
    Untrusted,
    AccessDenied,
};

ExplorerTrust CheckExplorerProcessTrust(DWORD pid) {
    DWORD session = 0, mySession = 0;
    if (!ProcessIdToSessionId(pid, &session) || !ProcessIdToSessionId(GetCurrentProcessId(), &mySession) ||
        session != mySession) {
        return ExplorerTrust::Untrusted;
    }
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!h) {
        return (GetLastError() == ERROR_ACCESS_DENIED) ? ExplorerTrust::AccessDenied : ExplorerTrust::Untrusted;
    }
    ExplorerTrust trust = ExplorerTrust::Untrusted;
    wchar_t path[MAX_PATH * 2]{};
    DWORD len = _countof(path);
    BOOL isWow64 = TRUE;
    if (QueryFullProcessImageNameW(h, 0, path, &len) && IsWow64Process(h, &isWow64) && !isWow64) {
        wchar_t winDir[MAX_PATH]{};
        UINT winLen = GetWindowsDirectoryW(winDir, _countof(winDir));
        if (winLen > 0 && winLen < _countof(winDir)) {
            std::wstring expected = std::wstring(winDir, winLen) + L"\\explorer.exe";
            if (_wcsicmp(path, expected.c_str()) == 0) {
                trust = ExplorerTrust::Trusted;
            }
        }
    }
    CloseHandle(h);
    return trust;
}

bool InjectDll(DWORD pid, const std::wstring& dllPath) {
    ExplorerTrust trust = CheckExplorerProcessTrust(pid);
    if (trust == ExplorerTrust::AccessDenied) {
        wprintf(L"[SKIP] PID=%lu access denied (elevated/protected explorer.exe); run loader elevated if needed.\n", pid);
        return true; // handled for this session; do not spam retries
    }
    if (trust != ExplorerTrust::Trusted) {
        wprintf(L"[SKIP] PID=%lu is not the system explorer.exe of this session/architecture.\n", pid);
        return true; // treated as handled so the watch loop does not retry it every 150ms
    }
    if (IsModuleLoadedInProcess(pid, L"EverythingExplorerSearch.dll")) {
        wprintf(L"[SKIP] explorer.exe (PID=%lu) already has EverythingExplorerSearch.dll loaded.\n", pid);
        return true;
    }

    HANDLE hProc = OpenProcess(
        PROCESS_CREATE_THREAD | PROCESS_QUERY_INFORMATION |
        PROCESS_VM_OPERATION | PROCESS_VM_WRITE | PROCESS_VM_READ,
        FALSE, pid);
    if (!hProc) {
        wprintf(L"[ERROR] OpenProcess(PID=%lu) failed: %lu\n", pid, GetLastError());
        return false;
    }

    const size_t bytes = (dllPath.size() + 1) * sizeof(wchar_t);
    LPVOID remoteMem = VirtualAllocEx(hProc, nullptr, bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!remoteMem) {
        wprintf(L"[ERROR] VirtualAllocEx failed: %lu\n", GetLastError());
        CloseHandle(hProc);
        return false;
    }

    if (!WriteProcessMemory(hProc, remoteMem, dllPath.c_str(), bytes, nullptr)) {
        wprintf(L"[ERROR] WriteProcessMemory failed: %lu\n", GetLastError());
        VirtualFreeEx(hProc, remoteMem, 0, MEM_RELEASE);
        CloseHandle(hProc);
        return false;
    }

    HMODULE hKernel32 = GetModuleHandleW(L"kernel32.dll");
    auto pLoadLibraryW = reinterpret_cast<LPTHREAD_START_ROUTINE>(GetProcAddress(hKernel32, "LoadLibraryW"));

    HANDLE hThread = CreateRemoteThread(hProc, nullptr, 0, pLoadLibraryW, remoteMem, 0, nullptr);
    if (!hThread) {
        wprintf(L"[ERROR] CreateRemoteThread failed: %lu\n", GetLastError());
        VirtualFreeEx(hProc, remoteMem, 0, MEM_RELEASE);
        CloseHandle(hProc);
        return false;
    }

    DWORD waitRc = WaitForSingleObject(hThread, 5000);
    if (waitRc != WAIT_OBJECT_0) {
        // EES-002: remote thread may still be reading remoteMem. Never free it (leak ~512B
        // rather than crash explorer.exe). Report failure so the caller retries later.
        wprintf(L"[ERROR] Remote LoadLibraryW did not finish in time (PID=%lu); leaving remote buffer intact.\n", pid);
        CloseHandle(hThread);
        CloseHandle(hProc);
        return false;
    }
    DWORD exitCode = 0;
    GetExitCodeThread(hThread, &exitCode);

    CloseHandle(hThread);
    VirtualFreeEx(hProc, remoteMem, 0, MEM_RELEASE);
    CloseHandle(hProc);

    if (!IsModuleLoadedInProcess(pid, L"EverythingExplorerSearch.dll")) {
        wprintf(L"[ERROR] LoadLibraryW failed in explorer.exe (PID=%lu), exit code=0x%08lX\n", pid, exitCode);
        return false;
    }

    wprintf(L"[OK] Injected into explorer.exe (PID=%lu), remote module handle (low32)=0x%08lX\n", pid, exitCode);
    return true;
}

unsigned long long ProcessCreateTime(DWORD pid) {
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!h) return 0;
    FILETIME c{}, e{}, k{}, u{};
    unsigned long long r = 0;
    if (GetProcessTimes(h, &c, &e, &k, &u)) {
        r = (static_cast<unsigned long long>(c.dwHighDateTime) << 32) | c.dwLowDateTime;
    }
    CloseHandle(h);
    return r;
}

std::wstring GetSiblingDllPath() {
    std::vector<wchar_t> buf(MAX_PATH, L'\0');
    std::wstring dir;
    for (;;) {
        DWORD n = GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
        if (n == 0) return L"EverythingExplorerSearch.dll";
        if (n < buf.size() - 1) {
            dir.assign(buf.data(), n);
            break;
        }
        if (buf.size() >= 32768) return L"EverythingExplorerSearch.dll";
        buf.resize(buf.size() * 2, L'\0');
    }
    size_t slash = dir.find_last_of(L'\\');
    if (slash != std::wstring::npos) {
        dir = dir.substr(0, slash + 1);
    }
    return dir + L"EverythingExplorerSearch.dll";
}

} // namespace

int wmain(int argc, wchar_t* argv[]) {
    setlocale(LC_ALL, "");
    if (argc >= 2 && _wcsicmp(argv[1], L"--test-com") == 0) {
        HRESULT hrCoInit = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        std::wstring rootParsing = std::wstring(L"shell:::") + ees::kClsidString;
        PIDLIST_ABSOLUTE rootPidl = nullptr;
        HRESULT hr = SHParseDisplayName(rootParsing.c_str(), nullptr, &rootPidl, 0, nullptr);
        wprintf(L"1. SHParseDisplayName('%s') -> hr=0x%08lX\n", rootParsing.c_str(), static_cast<unsigned long>(hr));
        if (SUCCEEDED(hr) && rootPidl) {
            IShellFolder* rootFolder = nullptr;
            hr = SHBindToObject(nullptr, rootPidl, nullptr, IID_PPV_ARGS(&rootFolder));
            wprintf(L"2. SHBindToObject(root) -> hr=0x%08lX\n", static_cast<unsigned long>(hr));
            if (SUCCEEDED(hr) && rootFolder) {
                PITEMID_CHILD child = ees::CreateQueryFolderChildPidl(
                    L"\"C:\\Windows\\System32\\\" notepad.exe",
                    L"Everything: notepad.exe",
                    L"C:\\Windows\\System32");
                std::wstring parsedQ, parsedT, parsedScope;
                bool parsedOk = ees::ParseQueryFolderChildPidl(child, parsedQ, parsedT, &parsedScope);
                wprintf(L"2b. ParseQueryFolderChildPidl -> ok=%d scope='%s'\n",
                        parsedOk ? 1 : 0, parsedScope.c_str());

                IShellFolder* subFolder = nullptr;
                hr = rootFolder->BindToObject(child, nullptr, IID_PPV_ARGS(&subFolder));
                wprintf(L"3. BindToObject(QueryFolder) -> hr=0x%08lX\n", static_cast<unsigned long>(hr));
                if (SUCCEEDED(hr) && subFolder) {
                    // Test multi-selection across different directories (IDataObject + IContextMenu)
                    ees::SearchResultItem item1{};
                    item1.fullPath = L"C:\\Windows\\notepad.exe";
                    item1.fileName = L"notepad.exe";
                    item1.folderPath = L"C:\\Windows";
                    ees::SearchResultItem item2{};
                    item2.fullPath = L"C:\\Windows\\System32\\calc.exe";
                    item2.fileName = L"calc.exe";
                    item2.folderPath = L"C:\\Windows\\System32";
                    PITEMID_CHILD r1 = ees::CreateResultItemChildPidl(item1);
                    PITEMID_CHILD r2 = ees::CreateResultItemChildPidl(item2);
                    PCUITEMID_CHILD multiArr[2] = { r1, r2 };

                    IDataObject* dataObj = nullptr;
                    HRESULT hrData = subFolder->GetUIObjectOf(
                        nullptr, 2, multiArr, IID_IDataObject, nullptr, reinterpret_cast<void**>(&dataObj));
                    wprintf(L"3b. Multi-folder GetUIObjectOf(IDataObject) -> hr=0x%08lX\n",
                            static_cast<unsigned long>(hrData));
                    if (dataObj) dataObj->Release();

                    IContextMenu* ctxMenu = nullptr;
                    HRESULT hrMenu = subFolder->GetUIObjectOf(
                        nullptr, 2, multiArr, IID_IContextMenu, nullptr, reinterpret_cast<void**>(&ctxMenu));
                    wprintf(L"3c. Multi-folder GetUIObjectOf(IContextMenu) -> hr=0x%08lX\n",
                            static_cast<unsigned long>(hrMenu));
                    if (ctxMenu) ctxMenu->Release();

                    IExplorerPaneVisibility* paneVis = nullptr;
                    HRESULT hrPane = subFolder->CreateViewObject(nullptr, IID_PPV_ARGS(&paneVis));
                    EXPLORERPANESTATE eps = EPS_DONTCARE;
                    if (SUCCEEDED(hrPane) && paneVis) {
                        paneVis->GetPaneState(EP_Ribbon, &eps);
                        paneVis->Release();
                    }
                    wprintf(L"3d. CreateViewObject(IExplorerPaneVisibility) -> hr=0x%08lX, EP_Ribbon=0x%08lX\n",
                            static_cast<unsigned long>(hrPane), static_cast<unsigned long>(eps));

                    if (r1) ILFree(r1);
                    if (r2) ILFree(r2);
                    subFolder->Release();
                }

                IQueryAssociations* qa = nullptr;
                PCUITEMID_CHILD childArr[1] = { child };
                hr = rootFolder->GetUIObjectOf(nullptr, 1, childArr, IID_IQueryAssociations, nullptr, reinterpret_cast<void**>(&qa));
                wprintf(L"4. GetUIObjectOf(IQueryAssociations) -> hr=0x%08lX\n", static_cast<unsigned long>(hr));
                if (qa) qa->Release();

                ILFree(child);
                rootFolder->Release();
            }
            ILFree(rootPidl);
        }
        if (SUCCEEDED(hrCoInit)) CoUninitialize();
        return 0;
    }

    if (argc >= 2 && _wcsicmp(argv[1], L"--test-ipc") == 0) {
        std::wstring query = (argc >= 3) ? argv[2] : L"notepad.exe";
        wprintf(L"Testing Everything 1.4 IPC query: '%s'\n", query.c_str());
        auto resp = ees::QueryEverything14(query, 10, 2500);
        if (!resp.ok) {
            wprintf(L"[FAIL] %s\n", resp.errorMessage.c_str());
            return 1;
        }
        wprintf(L"[OK] Total matches: %lu, showing %zu:\n", resp.totalItems, resp.items.size());
        for (const auto& it : resp.items) {
            wprintf(L"  [%s] %s (size=%lld)\n",
                    it.isFolder ? L"DIR " : L"FILE",
                    it.fullPath.c_str(),
                    static_cast<long long>(it.fileSize));
        }
        return 0;
    }

    if (argc >= 2 && _wcsicmp(argv[1], L"--history") == 0) {
        auto history = ees::GetSearchHistory(30);
        wprintf(L"Explorer search box dropdown history (WordWheelQuery, showing %zu):\n", history.size());
        for (size_t i = 0; i < history.size(); ++i) {
            wprintf(L"  %2zu. %s\n", i + 1, history[i].c_str());
        }
        return 0;
    }

    if (argc >= 2 && _wcsicmp(argv[1], L"--open-demo") == 0) {
        HRESULT hrCoInit = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        std::wstring query = (argc >= 3) ? argv[2] : L"notepad.exe";
        ees::RecordSearchHistory(query);
        std::wstring rootParsing = std::wstring(L"shell:::") + ees::kClsidString;
        PIDLIST_ABSOLUTE rootPidl = nullptr;
        HRESULT hr = SHParseDisplayName(rootParsing.c_str(), nullptr, &rootPidl, 0, nullptr);
        if (FAILED(hr) || !rootPidl) {
            wprintf(L"[ERROR] SHParseDisplayName('%s') failed: 0x%08lX (did you run register.bat?)\n",
                    rootParsing.c_str(), static_cast<unsigned long>(hr));
            if (SUCCEEDED(hrCoInit)) CoUninitialize();
            return 1;
        }
        PITEMID_CHILD childPidl = ees::CreateQueryFolderChildPidl(query, L"Everything: " + query);
        PIDLIST_ABSOLUTE fullPidl = ILCombine(rootPidl, childPidl);
        ILFree(rootPidl);
        ILFree(childPidl);

        wprintf(L"Opening Explorer native DefView via PIDL for query: '%s'\n", query.c_str());
        SHELLEXECUTEINFOW sei{};
        sei.cbSize = sizeof(sei);
        sei.fMask = SEE_MASK_IDLIST;
        sei.lpVerb = L"open";
        sei.lpIDList = fullPidl;
        sei.nShow = SW_SHOWNORMAL;
        if (!ShellExecuteExW(&sei)) {
            wprintf(L"[ERROR] ShellExecuteExW failed: %lu\n", GetLastError());
        }
        ILFree(fullPidl);
        if (SUCCEEDED(hrCoInit)) CoUninitialize();
        return 0;
    }

    std::wstring dllPath = GetSiblingDllPath();
    if (GetFileAttributesW(dllPath.c_str()) == INVALID_FILE_ATTRIBUTES) {
        wprintf(L"[ERROR] DLL not found: %s\n", dllPath.c_str());
        return 1;
    }

    const bool once = (argc >= 2 && _wcsicmp(argv[1], L"--once") == 0);

    // Windows 10 hosts folder windows in extra `explorer.exe /factory,{...} -Embedding`
    // processes that are spawned on demand. Injecting only into the processes that exist now
    // is not enough, so by default we keep running and inject into every new explorer.exe.
    using ProcKey = std::pair<DWORD, unsigned long long>;
    struct RetryState {
        unsigned attempts = 0;
        ULONGLONG nextTryTick = 0;
    };
    constexpr unsigned kMaxRetryAttempts = 10;

    wprintf(L"Target DLL: %s\n", dllPath.c_str());
    std::set<ProcKey> done;
    std::map<ProcKey, RetryState> retries;
    bool loggedWait = false;
    for (;;) {
        const ULONGLONG now = GetTickCount64();
        std::set<ProcKey> alive;
        for (DWORD pid : FindExplorerPids()) {
            unsigned long long created = ProcessCreateTime(pid);
            ProcKey key{pid, created};
            alive.insert(key);
            if (done.count(key)) continue;

            auto rit = retries.find(key);
            if (rit != retries.end()) {
                if (rit->second.attempts >= kMaxRetryAttempts || now < rit->second.nextTryTick) {
                    continue;
                }
            }

            if (InjectDll(pid, dllPath)) {
                done.insert(key);
                retries.erase(key);
            } else {
                auto& st = retries[key];
                ++st.attempts;
                ULONGLONG backoff = 1000ULL << (st.attempts > 5 ? 5 : st.attempts - 1);
                if (backoff > 30000ULL) backoff = 30000ULL;
                st.nextTryTick = now + backoff;
            }
        }
        // EES-015: prune exited processes so done/retries never grow unbounded
        for (auto it = done.begin(); it != done.end(); ) {
            if (!alive.count(*it)) it = done.erase(it);
            else ++it;
        }
        for (auto it = retries.begin(); it != retries.end(); ) {
            if (!alive.count(it->first)) it = retries.erase(it);
            else ++it;
        }
        if (once) break;
        if (!loggedWait) {
            wprintf(L"\nWatching for new explorer.exe processes (Ctrl+C to stop)...\n");
            loggedWait = true;
        }
        Sleep(150);
    }

    wprintf(L"\nDone! Check log at %%TEMP%%\\EverythingExplorerSearch.log\n");
    return 0;
}