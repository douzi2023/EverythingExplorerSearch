#include "everything_ipc.h"
#include "log.h"

#include <bcrypt.h>
#include <atomic>
#include <cstring>

namespace ees {

namespace {

constexpr wchar_t kEverythingIpcWndClass[] = L"EVERYTHING_TASKBAR_NOTIFICATION";
constexpr ULONG_PTR kCopyDataQuery2W = 18;
constexpr DWORD kReplyMessageId = 0x45455331; // 'EES1'

constexpr DWORD kReqFullPathAndName = 0x00000004;
constexpr DWORD kReqSize            = 0x00000010;
constexpr DWORD kReqDateModified    = 0x00000040;

constexpr DWORD kSortNameAscending  = 1;

constexpr DWORD kItemFlagFolder     = 0x00000001;
constexpr DWORD kItemFlagDrive      = 0x00000002;

#pragma pack(push, 1)
struct EverythingIpcQuery2 {
    DWORD reply_hwnd;
    DWORD reply_copydata_message;
    DWORD search_flags;
    DWORD offset;
    DWORD max_results;
    DWORD request_flags;
    DWORD sort_type;
};

struct EverythingIpcItem2 {
    DWORD flags;
    DWORD data_offset;
};

struct EverythingIpcList2 {
    DWORD totitems;
    DWORD numitems;
    DWORD offset;
    DWORD request_flags;
    DWORD sort_type;
};
#pragma pack(pop)

struct ReplyContext {
    bool received = false;
    SearchQueryResponse* response = nullptr;
    DWORD nonce = 0;
    DWORD evPid = 0;
    DWORD maxItems = 0;
};

void ParseReplyList2(const BYTE* data, DWORD cbData, DWORD maxItems, SearchQueryResponse& out) {
    if (!data || cbData < sizeof(EverythingIpcList2)) {
        out.errorMessage = L"Invalid Everything IPC reply size";
        return;
    }

    EverythingIpcList2 list{};
    std::memcpy(&list, data, sizeof(list));
    out.totalItems = list.totitems;

    // EES-003: validate sizes BEFORE reserving (64-bit math, no overflow on 32-bit builds)
    if (list.numitems > maxItems) {
        out.errorMessage = L"Everything IPC reply has more items than requested";
        return;
    }
    const unsigned long long itemsHeaderEnd =
        sizeof(EverythingIpcList2) + static_cast<unsigned long long>(list.numitems) * sizeof(EverythingIpcItem2);
    if (itemsHeaderEnd > cbData) {
        out.errorMessage = L"Truncated Everything IPC item table";
        return;
    }
    out.items.reserve(list.numitems);

    const BYTE* itemsBase = data + sizeof(EverythingIpcList2);

    for (DWORD i = 0; i < list.numitems; ++i) {
        EverythingIpcItem2 itemHdr{};
        std::memcpy(&itemHdr, itemsBase + static_cast<size_t>(i) * sizeof(EverythingIpcItem2), sizeof(itemHdr));

        size_t off = itemHdr.data_offset;
        if (off >= cbData) {
            continue;
        }

        SearchResultItem entry{};
        entry.isFolder = ((itemHdr.flags & (kItemFlagFolder | kItemFlagDrive)) != 0);

        // Order of fields follows bit order of request_flags:
        // FULL_PATH_AND_NAME (0x04), SIZE (0x10), DATE_MODIFIED (0x40)
        if (list.request_flags & kReqFullPathAndName) {
            if (cbData - off < sizeof(DWORD)) {
                continue;
            }
            DWORD charLen = 0;
            std::memcpy(&charLen, data + off, sizeof(DWORD));
            off += sizeof(DWORD);

            const unsigned long long byteLen = static_cast<unsigned long long>(charLen) * sizeof(wchar_t);
            if (static_cast<unsigned long long>(cbData - off) < byteLen + sizeof(wchar_t)) {
                continue;
            }

            // EES-012: avoid unaligned wchar_t* access, verify null terminator and no embedded NUL
            wchar_t term = L'\0';
            std::memcpy(&term, data + off + static_cast<size_t>(byteLen), sizeof(wchar_t));
            if (term != L'\0') {
                continue;
            }
            entry.fullPath.resize(charLen);
            if (byteLen > 0) {
                std::memcpy(entry.fullPath.data(), data + off, static_cast<size_t>(byteLen));
            }
            if (wcsnlen(entry.fullPath.data(), charLen) != charLen) {
                continue;
            }
            // Advance past string + null terminator
            off += static_cast<size_t>(byteLen) + sizeof(wchar_t);

            SplitResultPath(entry.fullPath, entry.fileName, entry.folderPath);
        }

        if (list.request_flags & kReqSize) {
            if (cbData - off >= sizeof(int64_t)) {
                std::memcpy(&entry.fileSize, data + off, sizeof(int64_t));
                off += sizeof(int64_t);
            }
        }

        if (list.request_flags & kReqDateModified) {
            if (cbData - off >= sizeof(FILETIME)) {
                std::memcpy(&entry.dateModified, data + off, sizeof(FILETIME));
                off += sizeof(FILETIME);
            }
        }

        if (!entry.fullPath.empty()) {
            out.items.push_back(std::move(entry));
        }
    }

    out.ok = true;
}

LRESULT CALLBACK ReplyWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (msg == WM_COPYDATA) {
        // Never let a C++ exception cross the Win32 callback boundary.
        try {
            auto* ctx = reinterpret_cast<ReplyContext*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
            const auto* cds = reinterpret_cast<const COPYDATASTRUCT*>(lParam);
            if (ctx && ctx->response && !ctx->received && cds && cds->dwData == ctx->nonce) {
                // Sender (if it identifies itself as a window) must belong to Everything's process.
                HWND sender = reinterpret_cast<HWND>(wParam);
                if (sender && IsWindow(sender)) {
                    DWORD senderPid = 0;
                    GetWindowThreadProcessId(sender, &senderPid);
                    if (senderPid != ctx->evPid) return FALSE;
                }
                ParseReplyList2(static_cast<const BYTE*>(cds->lpData), cds->cbData, ctx->maxItems, *ctx->response);
                ctx->received = true;
                return TRUE;
            }
        } catch (...) {
        }
        return FALSE;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

HINSTANCE ThisModule() {
    static HINSTANCE h = []() -> HINSTANCE {
        HMODULE m = nullptr;
        GetModuleHandleExW(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCWSTR>(&ReplyWndProc), &m);
        return m ? m : GetModuleHandleW(nullptr);
    }();
    return h;
}

std::atomic<bool> g_replyClassRegistered{false};

ATOM EnsureReplyWndClass() {
    static ATOM atom = []() -> ATOM {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = ReplyWndProc;
        wc.hInstance = ThisModule(); // EES-006: bind to this module, not the host exe
        wc.lpszClassName = L"EES_EverythingReplyWnd";
        ATOM a = RegisterClassExW(&wc);
        if (a) {
            g_replyClassRegistered.store(true);
            return a;
        }
        if (GetLastError() == ERROR_CLASS_ALREADY_EXISTS) {
            // Find existing class atom via return value 1 sentinel
            return 1;
        }
        return 0;
    }();
    return atom;
}

DWORD GenerateCryptoNonce() {
    DWORD val = 0;
    if (BCryptGenRandom(nullptr, reinterpret_cast<PUCHAR>(&val), sizeof(val),
                        BCRYPT_USE_SYSTEM_PREFERRED_RNG) == 0 &&
        val != 0 && val != kCopyDataQuery2W) {
        return val;
    }
    LARGE_INTEGER qpc{};
    QueryPerformanceCounter(&qpc);
    val = (static_cast<DWORD>(qpc.LowPart) * 2654435761u) ^ GetTickCount() ^ (GetCurrentThreadId() << 16);
    if (val == 0 || val == kCopyDataQuery2W) val = kReplyMessageId;
    return val;
}

} // namespace

void UnregisterReplyWndClass() {
    if (g_replyClassRegistered.exchange(false)) {
        UnregisterClassW(L"EES_EverythingReplyWnd", ThisModule());
    }
}

std::wstring BuildEverythingQuery(const std::wstring& scopeDir, const std::wstring& keyword) {
    // EES-010: strip quotes from scopeDir so it cannot break out of quoted path syntax
    std::wstring normalized;
    normalized.reserve(scopeDir.size() + 1);
    for (wchar_t ch : scopeDir) {
        if (ch != L'"' && ch != L'\0') {
            normalized.push_back(ch);
        }
    }
    if (normalized.empty()) {
        return keyword;
    }

    if (normalized.back() != L'\\') {
        normalized.push_back(L'\\');
    }

    const std::wstring quotedScope = L"\"" + normalized + L"\"";
    if (keyword.empty()) {
        return quotedScope;
    }

    // EES-R04 / EES-R13:
    // Everything 1.4 defaults to OR > AND precedence, and users may also configure AND > OR.
    // 1) Identify properly paired grouping '<'/'>' outside quotes (ignoring ':<' / ':>' comparison ops).
    // 2) Split keyword on top-level '|' (outside quotes and outside paired '<...>').
    // 3) If there is no top-level '|', emit `"scope\" keyword` directly (preserving all syntax like size:>10mb).
    // 4) If there are multiple top-level '|' branches, wrap each branch as `<"scope\" branch>` and strip
    //    any unpaired grouping '<'/'>' inside each branch so nothing can break out of `<...>` under either
    //    OR > AND or AND > OR precedence.
    const size_t n = keyword.size();
    std::vector<bool> isGroupOpen(n, false);
    std::vector<bool> isGroupClose(n, false);
    std::vector<bool> isUnpairedAngle(n, false);
    {
        bool inQuotes = false;
        std::vector<size_t> openStack;
        for (size_t i = 0; i < n; ++i) {
            wchar_t ch = keyword[i];
            if (ch == L'"') {
                inQuotes = !inQuotes;
            } else if (!inQuotes && ch == L'<' && (i == 0 || keyword[i - 1] != L':')) {
                openStack.push_back(i);
            } else if (!inQuotes && ch == L'>' && (i == 0 || keyword[i - 1] != L':')) {
                if (!openStack.empty()) {
                    size_t openIdx = openStack.back();
                    openStack.pop_back();
                    isGroupOpen[openIdx] = true;
                    isGroupClose[i] = true;
                } else {
                    isUnpairedAngle[i] = true;
                }
            }
        }
        for (size_t openIdx : openStack) {
            isUnpairedAngle[openIdx] = true;
        }
    }

    std::vector<std::wstring> branches;
    {
        bool inQuotes = false;
        int groupDepth = 0;
        std::wstring current;
        auto pushTrimmed = [&]() {
            size_t s = current.find_first_not_of(L" \t");
            if (s != std::wstring::npos) {
                size_t e = current.find_last_not_of(L" \t");
                branches.push_back(current.substr(s, e - s + 1));
            }
            current.clear();
        };
        for (size_t i = 0; i < n; ++i) {
            wchar_t ch = keyword[i];
            if (ch == L'"') {
                inQuotes = !inQuotes;
                current.push_back(ch);
            } else if (!inQuotes && isGroupOpen[i]) {
                ++groupDepth;
                current.push_back(ch);
            } else if (!inQuotes && isGroupClose[i]) {
                if (groupDepth > 0) --groupDepth;
                current.push_back(ch);
            } else if (!inQuotes && isUnpairedAngle[i]) {
                // Drop unpaired '<' or '>' so it cannot close or corrupt our outer grouping
            } else if (!inQuotes && groupDepth == 0 && ch == L'|') {
                pushTrimmed();
            } else {
                current.push_back(ch);
            }
        }
        pushTrimmed();
    }

    if (branches.empty()) {
        return quotedScope;
    }
    if (branches.size() == 1) {
        return quotedScope + L" " + keyword;
    }

    std::wstring result;
    for (size_t i = 0; i < branches.size(); ++i) {
        if (i > 0) result += L" | ";
        result.push_back(L'<');
        result += quotedScope;
        result.push_back(L' ');
        result += branches[i];
        result.push_back(L'>');
    }
    return result;
}

SearchQueryResponse QueryEverything14(
    const std::wstring& query,
    DWORD maxResults,
    DWORD timeoutMs) {
    SearchQueryResponse resp{};

    HWND evHwnd = FindWindowW(kEverythingIpcWndClass, nullptr);
    if (!evHwnd) {
        resp.everythingRunning = false;
        resp.errorMessage = L"Everything 1.4 is not running (EVERYTHING_TASKBAR_NOTIFICATION window not found)";
        Log(L"QueryEverything14: %s", resp.errorMessage.c_str());
        return resp;
    }
    resp.everythingRunning = true;

    if (!EnsureReplyWndClass()) {
        resp.errorMessage = L"Failed to register IPC reply window class";
        return resp;
    }

    HWND replyHwnd = CreateWindowExW(
        0, L"EES_EverythingReplyWnd", L"", 0,
        0, 0, 0, 0, HWND_MESSAGE, nullptr, ThisModule(), nullptr);
    if (!replyHwnd) {
        resp.errorMessage = L"Failed to create IPC reply window";
        return resp;
    }
    // EES-006: allow WM_COPYDATA from a lower-integrity Everything.exe (UIPI)
    ChangeWindowMessageFilterEx(replyHwnd, WM_COPYDATA, MSGFLT_ALLOW, nullptr);

    ReplyContext ctx{};
    ctx.response = &resp;
    ctx.nonce = GenerateCryptoNonce();
    GetWindowThreadProcessId(evHwnd, &ctx.evPid);
    ctx.maxItems = maxResults;
    SetWindowLongPtrW(replyHwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(&ctx));

    const size_t queryBytes = (query.size() + 1) * sizeof(wchar_t);
    std::vector<BYTE> buffer(sizeof(EverythingIpcQuery2) + queryBytes, 0);

    auto* q = reinterpret_cast<EverythingIpcQuery2*>(buffer.data());
    q->reply_hwnd = static_cast<DWORD>(reinterpret_cast<ULONG_PTR>(replyHwnd));
    q->reply_copydata_message = ctx.nonce;
    q->search_flags = 0;
    q->offset = 0;
    q->max_results = maxResults;
    q->request_flags = kReqFullPathAndName | kReqSize | kReqDateModified;
    q->sort_type = kSortNameAscending;

    std::memcpy(buffer.data() + sizeof(EverythingIpcQuery2), query.c_str(), queryBytes);

    COPYDATASTRUCT cds{};
    cds.dwData = kCopyDataQuery2W;
    cds.cbData = static_cast<DWORD>(buffer.size());
    cds.lpData = buffer.data();

    DWORD_PTR sendResult = 0;
    LRESULT ok = SendMessageTimeoutW(
        evHwnd, WM_COPYDATA,
        reinterpret_cast<WPARAM>(replyHwnd),
        reinterpret_cast<LPARAM>(&cds),
        SMTO_NORMAL, timeoutMs, &sendResult);

    if (!ok) {
        resp.errorMessage = L"SendMessageTimeoutW to Everything failed";
        Log(L"QueryEverything14: SendMessageTimeoutW failed, err=%lu", GetLastError());
        DestroyWindow(replyHwnd);
        return resp;
    }

    const ULONGLONG deadline = GetTickCount64() + timeoutMs;
    while (!ctx.received) {
        ULONGLONG now = GetTickCount64();
        if (now >= deadline) {
            break;
        }

        MSG msg{};
        while (PeekMessageW(&msg, replyHwnd, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
            if (ctx.received) {
                break;
            }
        }
        if (ctx.received) {
            break;
        }

        DWORD remaining = static_cast<DWORD>(deadline - now);
        MsgWaitForMultipleObjects(0, nullptr, FALSE, remaining > 50 ? 50 : remaining, QS_SENDMESSAGE);
    }

    DestroyWindow(replyHwnd);

    if (!ctx.received) {
        resp.errorMessage = L"Timed out waiting for Everything reply";
        Log(L"QueryEverything14: timeout for query='%s'", query.c_str());
    } else {
        Log(L"QueryEverything14: query='%s' -> total=%lu, returned=%zu",
            query.c_str(), resp.totalItems, resp.items.size());
    }

    return resp;
}

} // namespace ees
