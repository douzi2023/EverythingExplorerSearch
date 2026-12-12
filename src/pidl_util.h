#pragma once

#include "everything_ipc.h"

#include <windows.h>
#include <shlobj.h>
#include <cstdint>
#include <cstring>
#include <string>

namespace ees {

constexpr uint32_t kPidlMagic = 0x45455333; // 'EES3'
constexpr uint32_t kMaxPidlStringChars = 0x7000;

enum class PidlItemType : uint16_t {
    QueryFolder = 1,
    ResultItem  = 2,
};

#pragma pack(push, 1)
struct QueryFolderItemData {
    USHORT cb;
    uint32_t magic;
    uint16_t type;       // PidlItemType::QueryFolder
    uint32_t queryChars; // wchar count excluding null
    uint32_t titleChars; // wchar count excluding null
    uint32_t scopeChars; // wchar count excluding null
    // followed by wchar_t query[queryChars + 1]
    // followed by wchar_t title[titleChars + 1]
    // followed by wchar_t scope[scopeChars + 1]
};

struct ResultItemData {
    USHORT cb;
    uint32_t magic;
    uint16_t type;        // PidlItemType::ResultItem
    uint8_t isFolder;
    uint8_t reserved;
    int64_t fileSize;
    FILETIME dateModified;
    uint32_t pathChars;   // wchar count excluding null
    // followed by wchar_t fullPath[pathChars + 1]
};
#pragma pack(pop)

inline bool IsValidPidlItem(PCUITEMID_CHILD pidl, PidlItemType expectedType) {
    if (!pidl || pidl->mkid.cb < sizeof(USHORT) + sizeof(uint32_t) + sizeof(uint16_t)) {
        return false;
    }
    const BYTE* raw = reinterpret_cast<const BYTE*>(pidl);
    uint32_t magic = 0;
    uint16_t type = 0;
    std::memcpy(&magic, raw + sizeof(USHORT), sizeof(uint32_t));
    std::memcpy(&type, raw + sizeof(USHORT) + sizeof(uint32_t), sizeof(uint16_t));
    return magic == kPidlMagic && type == static_cast<uint16_t>(expectedType);
}

inline PITEMID_CHILD CreateQueryFolderChildPidl(
    const std::wstring& query,
    const std::wstring& title,
    const std::wstring& scopeDir = {}) {
    if (query.size() > kMaxPidlStringChars ||
        title.size() > kMaxPidlStringChars ||
        scopeDir.size() > kMaxPidlStringChars) {
        return nullptr;
    }
    const size_t queryBytes = (query.size() + 1) * sizeof(wchar_t);
    const size_t titleBytes = (title.size() + 1) * sizeof(wchar_t);
    const size_t scopeBytes = (scopeDir.size() + 1) * sizeof(wchar_t);
    const size_t itemSize = sizeof(QueryFolderItemData) + queryBytes + titleBytes + scopeBytes;
    if (itemSize > 0xFF00) {
        return nullptr;
    }

    auto* mem = static_cast<BYTE*>(CoTaskMemAlloc(itemSize + sizeof(USHORT)));
    if (!mem) {
        return nullptr;
    }
    std::memset(mem, 0, itemSize + sizeof(USHORT));

    auto* hdr = reinterpret_cast<QueryFolderItemData*>(mem);
    hdr->cb = static_cast<USHORT>(itemSize);
    hdr->magic = kPidlMagic;
    hdr->type = static_cast<uint16_t>(PidlItemType::QueryFolder);
    hdr->queryChars = static_cast<uint32_t>(query.size());
    hdr->titleChars = static_cast<uint32_t>(title.size());
    hdr->scopeChars = static_cast<uint32_t>(scopeDir.size());

    size_t offset = sizeof(QueryFolderItemData);
    std::memcpy(mem + offset, query.c_str(), queryBytes);
    offset += queryBytes;
    std::memcpy(mem + offset, title.c_str(), titleBytes);
    offset += titleBytes;
    std::memcpy(mem + offset, scopeDir.c_str(), scopeBytes);

    return reinterpret_cast<PITEMID_CHILD>(mem);
}

inline bool ParseQueryFolderChildPidl(
    PCUITEMID_CHILD pidl,
    std::wstring& outQuery,
    std::wstring& outTitle,
    std::wstring* outScope = nullptr) {
    if (!IsValidPidlItem(pidl, PidlItemType::QueryFolder)) {
        return false;
    }
    if (pidl->mkid.cb < sizeof(QueryFolderItemData)) {
        return false;
    }
    const auto* hdr = reinterpret_cast<const QueryFolderItemData*>(pidl);
    if (hdr->queryChars > kMaxPidlStringChars ||
        hdr->titleChars > kMaxPidlStringChars ||
        hdr->scopeChars > kMaxPidlStringChars) {
        return false;
    }
    const size_t queryBytes = (static_cast<size_t>(hdr->queryChars) + 1) * sizeof(wchar_t);
    const size_t titleBytes = (static_cast<size_t>(hdr->titleChars) + 1) * sizeof(wchar_t);
    const size_t scopeBytes = (static_cast<size_t>(hdr->scopeChars) + 1) * sizeof(wchar_t);
    if (sizeof(QueryFolderItemData) + queryBytes + titleBytes + scopeBytes > hdr->cb) {
        return false;
    }

    const BYTE* base = reinterpret_cast<const BYTE*>(pidl);
    size_t offset = sizeof(QueryFolderItemData);
    outQuery.assign(reinterpret_cast<const wchar_t*>(base + offset), hdr->queryChars);
    offset += queryBytes;
    outTitle.assign(reinterpret_cast<const wchar_t*>(base + offset), hdr->titleChars);
    offset += titleBytes;
    if (outScope) {
        outScope->assign(reinterpret_cast<const wchar_t*>(base + offset), hdr->scopeChars);
    }
    return true;
}

inline PITEMID_CHILD CreateResultItemChildPidl(const SearchResultItem& item) {
    if (item.fullPath.size() > kMaxPidlStringChars) {
        return nullptr;
    }
    const size_t pathBytes = (item.fullPath.size() + 1) * sizeof(wchar_t);
    const size_t itemSize = sizeof(ResultItemData) + pathBytes;
    if (itemSize > 0xFF00) {
        return nullptr;
    }

    auto* mem = static_cast<BYTE*>(CoTaskMemAlloc(itemSize + sizeof(USHORT)));
    if (!mem) {
        return nullptr;
    }
    std::memset(mem, 0, itemSize + sizeof(USHORT));

    auto* hdr = reinterpret_cast<ResultItemData*>(mem);
    hdr->cb = static_cast<USHORT>(itemSize);
    hdr->magic = kPidlMagic;
    hdr->type = static_cast<uint16_t>(PidlItemType::ResultItem);
    hdr->isFolder = item.isFolder ? 1 : 0;
    hdr->fileSize = item.fileSize;
    hdr->dateModified = item.dateModified;
    hdr->pathChars = static_cast<uint32_t>(item.fullPath.size());

    std::memcpy(mem + sizeof(ResultItemData), item.fullPath.c_str(), pathBytes);

    return reinterpret_cast<PITEMID_CHILD>(mem);
}

inline bool ParseResultItemChildPidl(PCUITEMID_CHILD pidl, SearchResultItem& outItem) {
    if (!IsValidPidlItem(pidl, PidlItemType::ResultItem)) {
        return false;
    }
    if (pidl->mkid.cb < sizeof(ResultItemData)) {
        return false;
    }
    const auto* hdr = reinterpret_cast<const ResultItemData*>(pidl);
    if (hdr->pathChars > kMaxPidlStringChars) {
        return false;
    }
    const size_t pathBytes = (static_cast<size_t>(hdr->pathChars) + 1) * sizeof(wchar_t);
    if (sizeof(ResultItemData) + pathBytes > hdr->cb) {
        return false;
    }

    const BYTE* base = reinterpret_cast<const BYTE*>(pidl);
    outItem.fullPath.assign(reinterpret_cast<const wchar_t*>(base + sizeof(ResultItemData)), hdr->pathChars);
    outItem.isFolder = (hdr->isFolder != 0);
    outItem.fileSize = hdr->fileSize;
    outItem.dateModified = hdr->dateModified;

    size_t slash = outItem.fullPath.find_last_of(L'\\');
    if (slash != std::wstring::npos) {
        outItem.fileName = outItem.fullPath.substr(slash + 1);
        outItem.folderPath = outItem.fullPath.substr(0, slash);
        if (outItem.folderPath.size() == 2 && outItem.folderPath[1] == L':') {
            outItem.folderPath.push_back(L'\\');
        }
    } else {
        outItem.fileName = outItem.fullPath;
        outItem.folderPath.clear();
    }
    return true;
}

} // namespace ees
