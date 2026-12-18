#pragma once

#include <windows.h>
#include <shlobj.h>
#include <string>

namespace ees {

// Internal COM interface allowing in-place live search updates on an active
// CEverythingSearchFolder view without rebuilding the IShellView or stealing focus.
struct __declspec(uuid("7A3D9E41-5C12-4F8B-9A2E-1B6D8E3F4C50")) IEverythingLiveSearch : public IUnknown {
    virtual HRESULT STDMETHODCALLTYPE UpdateKeyword(LPCWSTR pszKeyword) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetCurrentKeyword(BSTR* pbstrKeyword) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetScopeDir(BSTR* pbstrScopeDir) = 0;
};

// Create an instance of the root EverythingSearchFolder (for COM class factory).
HRESULT CreateEverythingSearchFolderInstance(REFIID riid, void** ppv);

// Build an absolute PIDL pointing to an Everything search results view for (scopeDir, keyword).
// Caller owns the returned PIDL and must free it with CoTaskMemFree / ILFree.
PIDLIST_ABSOLUTE CreateEverythingSearchAbsolutePidl(
    const std::wstring& scopeDir,
    const std::wstring& keyword);

} // namespace ees
