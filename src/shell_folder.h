#pragma once

#include <windows.h>
#include <shlobj.h>
#include <string>

namespace ees {

// Create an instance of the root EverythingSearchFolder (for COM class factory).
HRESULT CreateEverythingSearchFolderInstance(REFIID riid, void** ppv);

// Build an absolute PIDL pointing to an Everything search results view for (scopeDir, keyword).
// Caller owns the returned PIDL and must free it with CoTaskMemFree / ILFree.
PIDLIST_ABSOLUTE CreateEverythingSearchAbsolutePidl(
    const std::wstring& scopeDir,
    const std::wstring& keyword);

} // namespace ees
