#pragma once

#include <windows.h>
#include <cstdint>
#include <string>
#include <vector>

namespace ees {

struct SearchResultItem {
    std::wstring fullPath;
    std::wstring fileName;
    std::wstring folderPath;
    bool isFolder = false;
    int64_t fileSize = -1; // -1 means unknown or folder
    FILETIME dateModified{};
};

struct SearchQueryResponse {
    bool ok = false;
    bool everythingRunning = false;
    DWORD totalItems = 0;
    std::vector<SearchResultItem> items;
    std::wstring errorMessage;
};

// Split a full filesystem path into (fileName, folderPath), properly handling
// drive roots (e.g. "C:\") and UNC share roots (e.g. "\\server\share").
inline void SplitResultPath(
    const std::wstring& fullPath,
    std::wstring& outFileName,
    std::wstring& outFolderPath) {
    outFileName.clear();
    outFolderPath.clear();
    if (fullPath.empty()) return;

    // Drive root: "C:" or "C:\" (with optional extra trailing slashes)
    if (fullPath.size() >= 2 && fullPath[1] == L':') {
        size_t trimmedLen = fullPath.size();
        while (trimmedLen > 3 && fullPath[trimmedLen - 1] == L'\\') {
            --trimmedLen;
        }
        if (trimmedLen == 2 || (trimmedLen == 3 && fullPath[2] == L'\\')) {
            outFileName = fullPath.substr(0, 2) + L"\\";
            return;
        }
    }

    // Strip redundant trailing backslashes for non-root paths
    std::wstring path = fullPath;
    while (path.size() > 1 && path.back() == L'\\') {
        if (path.size() == 3 && path[1] == L':') break;
        if (path.size() == 2 && path[0] == L'\\' && path[1] == L'\\') break;
        path.pop_back();
    }

    // UNC share root: "\\server\share" -> keep whole share as fileName, folderPath empty
    if (path.size() > 2 && path[0] == L'\\' && path[1] == L'\\') {
        size_t serverEnd = path.find(L'\\', 2);
        if (serverEnd == std::wstring::npos) {
            outFileName = path;
            return;
        }
        size_t shareEnd = path.find(L'\\', serverEnd + 1);
        if (shareEnd == std::wstring::npos) {
            outFileName = path;
            return;
        }
    }

    size_t slash = path.find_last_of(L'\\');
    if (slash != std::wstring::npos) {
        outFileName = path.substr(slash + 1);
        outFolderPath = path.substr(0, slash);
        if (outFolderPath.size() == 2 && outFolderPath[1] == L':') {
            outFolderPath.push_back(L'\\');
        }
    } else {
        outFileName = path;
    }
}

// Build an Everything query string combining an optional directory scope and keyword.
std::wstring BuildEverythingQuery(const std::wstring& scopeDir, const std::wstring& keyword);

// Query Everything 1.4 via WM_COPYDATA IPC (EVERYTHING_IPC_COPYDATA_QUERY2W).
SearchQueryResponse QueryEverything14(
    const std::wstring& query,
    DWORD maxResults = 500,
    DWORD timeoutMs = 2500);

// Unregister the IPC reply window class (safe to call on non-explorer DLL detach).
void UnregisterReplyWndClass();

} // namespace ees
