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
    if (!pidl) {
        return false;
    }
    const BYTE* raw = reinterpret_cast<const BYTE*>(pidl);
    USHORT cb = 0;
    std::memcpy(&cb, raw, sizeof(USHORT));
    const size_t minHeader =
        (expectedType == PidlItemType::QueryFolder)
            ? sizeof(QueryFolderItemData)
            : ((expectedType == PidlItemType::ResultItem)
                   ? sizeof(ResultItemData)
                   : (sizeof(USHORT) + sizeof(uint32_t) + sizeof(uint16_t)));
    if (cb < minHeader) {
        return false;
    }
    uint32_t magic = 0;
    uint16_t type = 0;
    std::memcpy(&magic, raw + sizeof(USHORT), sizeof(uint32_t));
    std::memcpy(&type, raw + sizeof(USHORT) + sizeof(uint32_t), sizeof(uint16_t));
    return magic == kPidlMagic && type == static_cast<uint16_t>(expectedType);
}

inline bool ReadPidlWideString(
    const BYTE* base,
    size_t totalBytes,
    size_t& offset,
    uint32_t charLen,
    std::wstring& out) {
    if (charLen > kMaxPidlStringChars) {
        return false;
    }
    const size_t byteLen = static_cast<size_t>(charLen) * sizeof(wchar_t);
    const size_t withNullBytes = byteLen + sizeof(wchar_t);
    if (offset > totalBytes || withNullBytes > totalBytes - offset) {
        return false;
    }
    wchar_t terminator = L'\0';
    std::memcpy(&terminator, base + offset + byteLen, sizeof(wchar_t));
    if (terminator != L'\0') {
        return false;
    }
    std::wstring tmp(charLen, L'\0');
    if (byteLen > 0) {
        std::memcpy(tmp.data(), base + offset, byteLen);
    }
    if (wcsnlen(tmp.data(), charLen) != charLen) {
        return false; // reject embedded NUL characters
    }
    out = std::move(tmp);
    offset += withNullBytes;
    return true;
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
    if (wcsnlen(query.data(), query.size()) != query.size() ||
        wcsnlen(title.data(), title.size()) != title.size() ||
        wcsnlen(scopeDir.data(), scopeDir.size()) != scopeDir.size()) {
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

    QueryFolderItemData hdr{};
    hdr.cb = static_cast<USHORT>(itemSize);
    hdr.magic = kPidlMagic;
    hdr.type = static_cast<uint16_t>(PidlItemType::QueryFolder);
    hdr.queryChars = static_cast<uint32_t>(query.size());
    hdr.titleChars = static_cast<uint32_t>(title.size());
    hdr.scopeChars = static_cast<uint32_t>(scopeDir.size());
    std::memcpy(mem, &hdr, sizeof(hdr));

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
    const BYTE* base = reinterpret_cast<const BYTE*>(pidl);
    QueryFolderItemData hdr{};
    std::memcpy(&hdr, base, sizeof(hdr));

    size_t offset = sizeof(QueryFolderItemData);
    std::wstring query, title, scope;
    if (!ReadPidlWideString(base, hdr.cb, offset, hdr.queryChars, query) ||
        !ReadPidlWideString(base, hdr.cb, offset, hdr.titleChars, title) ||
        !ReadPidlWideString(base, hdr.cb, offset, hdr.scopeChars, scope)) {
        return false;
    }

    outQuery = std::move(query);
    outTitle = std::move(title);
    if (outScope) {
        *outScope = std::move(scope);
    }
    return true;
}

inline PITEMID_CHILD CreateResultItemChildPidl(const SearchResultItem& item) {
    if (item.fullPath.size() > kMaxPidlStringChars) {
        return nullptr;
    }
    if (wcsnlen(item.fullPath.data(), item.fullPath.size()) != item.fullPath.size()) {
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

    ResultItemData hdr{};
    hdr.cb = static_cast<USHORT>(itemSize);
    hdr.magic = kPidlMagic;
    hdr.type = static_cast<uint16_t>(PidlItemType::ResultItem);
    hdr.isFolder = item.isFolder ? 1 : 0;
    hdr.fileSize = item.fileSize;
    hdr.dateModified = item.dateModified;
    hdr.pathChars = static_cast<uint32_t>(item.fullPath.size());
    std::memcpy(mem, &hdr, sizeof(hdr));

    std::memcpy(mem + sizeof(ResultItemData), item.fullPath.c_str(), pathBytes);

    return reinterpret_cast<PITEMID_CHILD>(mem);
}

inline bool ParseResultItemChildPidl(PCUITEMID_CHILD pidl, SearchResultItem& outItem) {
    if (!IsValidPidlItem(pidl, PidlItemType::ResultItem)) {
        return false;
    }
    const BYTE* base = reinterpret_cast<const BYTE*>(pidl);
    ResultItemData hdr{};
    std::memcpy(&hdr, base, sizeof(hdr));

    size_t offset = sizeof(ResultItemData);
    std::wstring fullPath;
    if (!ReadPidlWideString(base, hdr.cb, offset, hdr.pathChars, fullPath)) {
        return false;
    }

    outItem.fullPath = std::move(fullPath);
    outItem.isFolder = (hdr.isFolder != 0);
    outItem.fileSize = hdr.fileSize;
    outItem.dateModified = hdr.dateModified;

    SplitResultPath(outItem.fullPath, outItem.fileName, outItem.folderPath);
    return true;
}

} // namespace ees
