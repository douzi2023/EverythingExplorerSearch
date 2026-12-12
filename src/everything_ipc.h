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

// Build an Everything query string combining an optional directory scope and keyword.
std::wstring BuildEverythingQuery(const std::wstring& scopeDir, const std::wstring& keyword);

// Query Everything 1.4 via WM_COPYDATA IPC (EVERYTHING_IPC_COPYDATA_QUERY2W).
SearchQueryResponse QueryEverything14(
    const std::wstring& query,
    DWORD maxResults = 500,
    DWORD timeoutMs = 2500);

} // namespace ees
