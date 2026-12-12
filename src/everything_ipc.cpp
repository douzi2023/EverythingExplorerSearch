#include "everything_ipc.h"
#include "log.h"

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
};

void ParseReplyList2(const BYTE* data, DWORD cbData, SearchQueryResponse& out) {
    if (!data || cbData < sizeof(EverythingIpcList2)) {
        out.errorMessage = L"Invalid Everything IPC reply size";
        return;
    }

    const auto* list = reinterpret_cast<const EverythingIpcList2*>(data);
    out.totalItems = list->totitems;
    out.items.reserve(list->numitems);

    const size_t itemsHeaderEnd =
        sizeof(EverythingIpcList2) + static_cast<size_t>(list->numitems) * sizeof(EverythingIpcItem2);
    if (itemsHeaderEnd > cbData) {
        out.errorMessage = L"Truncated Everything IPC item table";
        return;
    }

    const auto* items = reinterpret_cast<const EverythingIpcItem2*>(data + sizeof(EverythingIpcList2));

    for (DWORD i = 0; i < list->numitems; ++i) {
        size_t off = items[i].data_offset;
        if (off >= cbData) {
            continue;
        }

        SearchResultItem entry{};
        entry.isFolder = ((items[i].flags & (kItemFlagFolder | kItemFlagDrive)) != 0);

        // Order of fields follows bit order of request_flags:
        // FULL_PATH_AND_NAME (0x04), SIZE (0x10), DATE_MODIFIED (0x40)
        if (list->request_flags & kReqFullPathAndName) {
            if (off + sizeof(DWORD) > cbData) {
                continue;
            }
            DWORD charLen = 0;
            std::memcpy(&charLen, data + off, sizeof(DWORD));
            off += sizeof(DWORD);

            const size_t byteLen = static_cast<size_t>(charLen) * sizeof(wchar_t);
            if (off + byteLen + sizeof(wchar_t) > cbData) {
                continue;
            }

            entry.fullPath.assign(reinterpret_cast<const wchar_t*>(data + off), charLen);
            // Advance past string + null terminator
            off += byteLen + sizeof(wchar_t);

            size_t slash = entry.fullPath.find_last_of(L'\\');
            if (slash != std::wstring::npos) {
                entry.fileName = entry.fullPath.substr(slash + 1);
                entry.folderPath = entry.fullPath.substr(0, slash);
                if (entry.folderPath.size() == 2 && entry.folderPath[1] == L':') {
                    entry.folderPath.push_back(L'\\');
                }
            } else {
                entry.fileName = entry.fullPath;
            }
        }

        if (list->request_flags & kReqSize) {
            if (off + sizeof(int64_t) <= cbData) {
                std::memcpy(&entry.fileSize, data + off, sizeof(int64_t));
                off += sizeof(int64_t);
            }
        }

        if (list->request_flags & kReqDateModified) {
            if (off + sizeof(FILETIME) <= cbData) {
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
        auto* ctx = reinterpret_cast<ReplyContext*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        const auto* cds = reinterpret_cast<const COPYDATASTRUCT*>(lParam);
        if (ctx && ctx->response && cds && cds->dwData == kReplyMessageId) {
            ParseReplyList2(static_cast<const BYTE*>(cds->lpData), cds->cbData, *ctx->response);
            ctx->received = true;
            return TRUE;
        }
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

ATOM EnsureReplyWndClass() {
    static ATOM atom = []() -> ATOM {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = ReplyWndProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = L"EES_EverythingReplyWnd";
        ATOM a = RegisterClassExW(&wc);
        if (!a && GetLastError() == ERROR_CLASS_ALREADY_EXISTS) {
            // Find existing class atom via return value 1 sentinel
            return 1;
        }
        return a;
    }();
    return atom;
}

} // namespace

std::wstring BuildEverythingQuery(const std::wstring& scopeDir, const std::wstring& keyword) {
    if (scopeDir.empty()) {
        return keyword;
    }

    std::wstring normalized = scopeDir;
    if (normalized.back() != L'\\') {
        normalized.push_back(L'\\');
    }

    // Quote the directory path so spaces work cleanly in Everything syntax
    std::wstring result = L"\"" + normalized + L"\"";
    if (!keyword.empty()) {
        result.push_back(L' ');
        result += keyword;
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
        0, 0, 0, 0, HWND_MESSAGE, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (!replyHwnd) {
        resp.errorMessage = L"Failed to create IPC reply window";
        return resp;
    }

    ReplyContext ctx{};
    ctx.response = &resp;
    SetWindowLongPtrW(replyHwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(&ctx));

    const size_t queryBytes = (query.size() + 1) * sizeof(wchar_t);
    std::vector<BYTE> buffer(sizeof(EverythingIpcQuery2) + queryBytes, 0);

    auto* q = reinterpret_cast<EverythingIpcQuery2*>(buffer.data());
    q->reply_hwnd = static_cast<DWORD>(reinterpret_cast<ULONG_PTR>(replyHwnd));
    q->reply_copydata_message = kReplyMessageId;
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
        MsgWaitForMultipleObjects(0, nullptr, FALSE, remaining > 50 ? 50 : remaining, QS_ALLINPUT);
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
