#include "shell_folder.h"
#include "common_guids.h"
#include "everything_ipc.h"
#include "log.h"
#include "pidl_util.h"
#include "search_hook.h"

#include <propkey.h>
#include <propvarutil.h>
#include <shellapi.h>
#include <shlguid.h>
#include <shlwapi.h>
#include <strsafe.h>
#include <algorithm>
#include <cstring>
#include <cwctype>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace ees {

namespace {

// Windows Shell internal IFolderType interface ({053b4a86-0dc9-40a3-b7ed-bc6a2e951f48})
// Used by Explorer/DefView to determine the FolderType template and Ribbon contextual tabs.
struct __declspec(uuid("053b4a86-0dc9-40a3-b7ed-bc6a2e951f48")) IFolderType : public IUnknown {
    virtual HRESULT STDMETHODCALLTYPE GetFolderType(FOLDERTYPEID* pftid) = 0;
};

enum ColumnIndex : UINT {
    kColName = 0,
    kColFolder = 1,
    kColDateModified = 2,
    kColSize = 3,
    kColType = 4,
    kColCount = 5
};

HRESULT StringToStrRet(const std::wstring& s, STRRET* pStr) {
    if (!pStr) return E_INVALIDARG;
    pStr->uType = STRRET_WSTR;
    return SHStrDupW(s.c_str(), &pStr->pOleStr);
}

std::wstring FormatFileSize(int64_t bytes) {
    if (bytes < 0) return L"";
    wchar_t buf[64]{};
    StrFormatByteSizeW(bytes, buf, _countof(buf));
    return buf;
}

std::wstring FormatFileTime(const FILETIME& ft) {
    if (ft.dwHighDateTime == 0 && ft.dwLowDateTime == 0) return L"";
    if (ft.dwHighDateTime == 0xFFFFFFFF && ft.dwLowDateTime == 0xFFFFFFFF) return L"";

    // EES-016: use historical timezone/DST rules instead of current-time DST rules
    SYSTEMTIME utcSt{};
    SYSTEMTIME localSt{};
    if (!FileTimeToSystemTime(&ft, &utcSt) ||
        !SystemTimeToTzSpecificLocalTime(nullptr, &utcSt, &localSt)) {
        return L"";
    }
    wchar_t buf[64]{};
    _snwprintf_s(buf, _countof(buf), _TRUNCATE, L"%04u/%02u/%02u %02u:%02u",
                 localSt.wYear, localSt.wMonth, localSt.wDay, localSt.wHour, localSt.wMinute);
    return buf;
}

std::wstring GetFileTypeText(const SearchResultItem& item) {
    // EES-017: cache file-type display names by lowercase extension to avoid O(N log N) SHGetFileInfoW calls
    static std::mutex cacheMtx;
    static std::unordered_map<std::wstring, std::wstring> typeCache;

    std::wstring cacheKey;
    bool useCache = true;
    if (item.isFolder) {
        // EES-R06: do not share "<DIR>" cache key with drive roots ("C:\") or UNC share roots ("\\server\share")
        const bool isDriveRoot =
            item.folderPath.empty() && item.fileName.size() == 3 &&
            item.fileName[1] == L':' && item.fileName[2] == L'\\';
        const bool isUncRoot =
            item.folderPath.empty() && item.fileName.size() > 2 &&
            item.fileName[0] == L'\\' && item.fileName[1] == L'\\';
        if (isDriveRoot || isUncRoot) {
            useCache = false;
        } else {
            cacheKey = L"<DIR>";
        }
    } else {
        const wchar_t* ext = PathFindExtensionW(item.fileName.c_str());
        if (ext && *ext) {
            cacheKey.assign(ext);
            for (wchar_t& ch : cacheKey) {
                ch = static_cast<wchar_t>(std::towlower(ch));
            }
        } else {
            cacheKey = L"<NOEXT>";
        }
    }

    if (useCache) {
        std::lock_guard<std::mutex> lock(cacheMtx);
        auto it = typeCache.find(cacheKey);
        if (it != typeCache.end()) {
            return it->second;
        }
    }

    SHFILEINFOW sfi{};
    DWORD attrs = item.isFolder ? FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_NORMAL;
    std::wstring typeText;
    if (SHGetFileInfoW(item.fullPath.c_str(), attrs, &sfi, sizeof(sfi),
                       SHGFI_TYPENAME | SHGFI_USEFILEATTRIBUTES) &&
        sfi.szTypeName[0] != L'\0') {
        typeText = sfi.szTypeName;
    } else {
        typeText = item.isFolder ? L"文件夹" : L"文件";
    }

    if (useCache) {
        std::lock_guard<std::mutex> lock(cacheMtx);
        if (typeCache.size() >= 2048) {
            typeCache.clear();
        }
        typeCache.emplace(std::move(cacheKey), typeText);
    }
    return typeText;
}

class CEnumResultIDList final : public IEnumIDList {
public:
    explicit CEnumResultIDList(std::vector<PITEMID_CHILD> items)
        : m_items(std::move(items)) {
        DllAddRef();
    }

    ~CEnumResultIDList() {
        for (auto* p : m_items) {
            if (p) ILFree(p);
        }
        DllRelease();
    }

    // IUnknown
    IFACEMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, IID_IEnumIDList)) {
            *ppv = static_cast<IEnumIDList*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }

    IFACEMETHODIMP_(ULONG) AddRef() override {
        return static_cast<ULONG>(InterlockedIncrement(&m_ref));
    }

    IFACEMETHODIMP_(ULONG) Release() override {
        ULONG r = static_cast<ULONG>(InterlockedDecrement(&m_ref));
        if (r == 0) delete this;
        return r;
    }

    // IEnumIDList
    IFACEMETHODIMP Next(ULONG celt, PITEMID_CHILD* rgelt, ULONG* pceltFetched) override {
        if (!rgelt) return E_POINTER;
        if (celt > 1 && !pceltFetched) return E_INVALIDARG;

        ULONG fetched = 0;
        while (fetched < celt && m_index < m_items.size()) {
            rgelt[fetched] = ILCloneChild(m_items[m_index]);
            if (!rgelt[fetched]) {
                for (ULONG i = 0; i < fetched; ++i) ILFree(rgelt[i]);
                if (pceltFetched) *pceltFetched = 0;
                return E_OUTOFMEMORY;
            }
            ++fetched;
            ++m_index;
        }

        if (pceltFetched) *pceltFetched = fetched;
        return (fetched == celt) ? S_OK : S_FALSE;
    }

    IFACEMETHODIMP Skip(ULONG celt) override {
        const size_t remaining = m_items.size() - m_index;
        if (celt > remaining) {
            m_index = m_items.size();
            return S_FALSE;
        }
        m_index += celt;
        return S_OK;
    }

    IFACEMETHODIMP Reset() override {
        m_index = 0;
        return S_OK;
    }

    IFACEMETHODIMP Clone(IEnumIDList** ppenum) override {
        if (!ppenum) return E_POINTER;
        std::vector<PITEMID_CHILD> copy;
        copy.reserve(m_items.size());
        for (auto* p : m_items) {
            PITEMID_CHILD c = ILCloneChild(p);
            if (!c) {
                for (auto* q : copy) ILFree(q);
                return E_OUTOFMEMORY;
            }
            copy.push_back(c);
        }
        auto* cloned = new (std::nothrow) CEnumResultIDList(std::move(copy));
        if (!cloned) {
            for (auto* q : copy) ILFree(q); // vector is only moved-from on success
            return E_OUTOFMEMORY;
        }
        cloned->m_index = m_index;
        *ppenum = cloned;
        return S_OK;
    }

private:
    LONG m_ref = 1;
    std::vector<PITEMID_CHILD> m_items;
    size_t m_index = 0;
};

// Process-wide override map for live search-as-you-type:
// If Windows 10 CDefCollection caches the initial QueryFolder PIDL across Refresh() calls
// and re-binds it via BindToObject, BindToObject picks up the latest live query for that view.
std::mutex g_liveOverrideMtx;
std::unordered_map<std::wstring, std::wstring> g_liveQueryOverrides;

std::wstring MakeLiveOverrideKey(const std::wstring& scopeDir, const std::wstring& initialQuery) {
    return scopeDir + L"\x1F" + initialQuery;
}

class CEverythingViewCallback final : public IShellFolderViewCB {
public:
    CEverythingViewCallback() { DllAddRef(); }
    ~CEverythingViewCallback() { DllRelease(); }

    IFACEMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, IID_IShellFolderViewCB)) {
            *ppv = static_cast<IShellFolderViewCB*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }

    IFACEMETHODIMP_(ULONG) AddRef() override {
        return static_cast<ULONG>(InterlockedIncrement(&m_ref));
    }

    IFACEMETHODIMP_(ULONG) Release() override {
        ULONG r = static_cast<ULONG>(InterlockedDecrement(&m_ref));
        if (r == 0) delete this;
        return r;
    }

    IFACEMETHODIMP MessageSFVCB(UINT uMsg, WPARAM, LPARAM lParam) override {
        if (uMsg == SFVM_DEFVIEWMODE && lParam) {
            *reinterpret_cast<FOLDERVIEWMODE*>(lParam) = FVM_DETAILS;
            return S_OK;
        }
        return E_NOTIMPL;
    }

private:
    LONG m_ref = 1;
};

class CEverythingSearchFolder final
    : public IShellFolder2,
      public IPersistFolder2,
      public IExplorerPaneVisibility,
      public IFolderType,
      public IEverythingLiveSearch {
public:
    CEverythingSearchFolder(
        bool isQueryNode = false,
        std::wstring query = {},
        std::wstring title = {},
        std::wstring scopeDir = {})
        : m_isQueryNode(isQueryNode),
          m_query(std::move(query)),
          m_initialQuery(m_query),
          m_title(std::move(title)),
          m_scopeDir(std::move(scopeDir)) {
        DllAddRef();
    }

    ~CEverythingSearchFolder() {
        if (m_pidlRoot) {
            ILFree(m_pidlRoot);
        }
        DllRelease();
    }

    // IUnknown
    IFACEMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (IsEqualIID(riid, IID_IUnknown) ||
            IsEqualIID(riid, IID_IShellFolder) ||
            IsEqualIID(riid, IID_IShellFolder2)) {
            *ppv = static_cast<IShellFolder2*>(this);
            AddRef();
            return S_OK;
        }
        if (IsEqualIID(riid, IID_IPersist) ||
            IsEqualIID(riid, IID_IPersistFolder) ||
            IsEqualIID(riid, IID_IPersistFolder2)) {
            *ppv = static_cast<IPersistFolder2*>(this);
            AddRef();
            return S_OK;
        }
        if (IsEqualIID(riid, IID_IExplorerPaneVisibility)) {
            *ppv = static_cast<IExplorerPaneVisibility*>(this);
            AddRef();
            return S_OK;
        }
        if (IsEqualIID(riid, __uuidof(IFolderType))) {
            *ppv = static_cast<IFolderType*>(this);
            AddRef();
            return S_OK;
        }
        if (IsEqualIID(riid, __uuidof(IEverythingLiveSearch))) {
            if (!m_isQueryNode) {
                *ppv = nullptr;
                return E_NOINTERFACE;
            }
            *ppv = static_cast<IEverythingLiveSearch*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }

    IFACEMETHODIMP_(ULONG) AddRef() override {
        return static_cast<ULONG>(InterlockedIncrement(&m_ref));
    }

    IFACEMETHODIMP_(ULONG) Release() override {
        ULONG r = static_cast<ULONG>(InterlockedDecrement(&m_ref));
        if (r == 0) delete this;
        return r;
    }

    // IPersist
    IFACEMETHODIMP GetClassID(CLSID* pClassID) override {
        if (!pClassID) return E_POINTER;
        *pClassID = CLSID_EverythingSearchFolder;
        return S_OK;
    }

    // IPersistFolder
    IFACEMETHODIMP Initialize(PCIDLIST_ABSOLUTE pidl) override {
        PIDLIST_ABSOLUTE fresh = pidl ? ILCloneFull(pidl) : nullptr;
        if (pidl && !fresh) return E_OUTOFMEMORY;
        AcquireSRWLockExclusive(&m_rootLock);
        PIDLIST_ABSOLUTE old = m_pidlRoot;
        m_pidlRoot = fresh;
        ReleaseSRWLockExclusive(&m_rootLock);
        if (old) ILFree(old);
        return S_OK;
    }

    // IPersistFolder2
    IFACEMETHODIMP GetCurFolder(PIDLIST_ABSOLUTE* ppidl) override {
        if (!ppidl) return E_POINTER;
        AcquireSRWLockShared(&m_rootLock);
        *ppidl = m_pidlRoot ? ILCloneFull(m_pidlRoot) : nullptr;
        const bool had = (m_pidlRoot != nullptr);
        ReleaseSRWLockShared(&m_rootLock);
        if (!had) return S_FALSE;
        return *ppidl ? S_OK : E_OUTOFMEMORY;
    }

    // IExplorerPaneVisibility — opt into the native Windows 10 Explorer Ribbon
    IFACEMETHODIMP GetPaneState(REFEXPLORERPANE ep, EXPLORERPANESTATE* peps) override {
        if (!peps) return E_POINTER;
        if (IsEqualGUID(ep, EP_Ribbon)) {
            *peps = EPS_DEFAULT_ON | EPS_FORCE;
            return S_OK;
        }
        *peps = EPS_DONTCARE;
        return S_OK;
    }

    // IFolderType — report GenericSearchResults so Explorer applies Search Results template/Ribbon
    IFACEMETHODIMP GetFolderType(FOLDERTYPEID* pftid) override {
        if (!pftid) return E_POINTER;
        *pftid = m_isQueryNode ? FOLDERTYPEID_GenericSearchResults : FOLDERTYPEID_Generic;
        return S_OK;
    }

    // IEverythingLiveSearch — in-place query update for live search-as-you-type
    IFACEMETHODIMP UpdateKeyword(LPCWSTR pszKeyword) override {
        if (!m_isQueryNode) return E_FAIL;
        std::wstring kw = pszKeyword ? pszKeyword : L"";
        std::wstring newQuery;
        std::wstring newTitle;
        std::wstring scopeCopy;
        std::wstring initQueryCopy;
        {
            AcquireSRWLockExclusive(&m_queryLock);
            m_keyword = kw;
            if (kw.empty() && m_scopeDir.empty()) {
                m_query.clear();
            } else {
                m_query = BuildEverythingQuery(m_scopeDir, kw);
            }
            m_title = L"Everything: " + (kw.empty() ? m_scopeDir : kw);
            newQuery = m_query;
            newTitle = m_title;
            scopeCopy = m_scopeDir;
            initQueryCopy = m_initialQuery;
            ReleaseSRWLockExclusive(&m_queryLock);
        }

        // Update override map so even if CDefCollection re-binds the cached initial PIDL,
        // BindToObject will construct the refreshed folder with the latest query.
        {
            std::lock_guard<std::mutex> lock(g_liveOverrideMtx);
            if (g_liveQueryOverrides.size() >= 128) {
                g_liveQueryOverrides.clear();
            }
            g_liveQueryOverrides[MakeLiveOverrideKey(scopeCopy, initQueryCopy)] = newQuery;
        }

        // Critical: Windows 10 DefView (CDefCollection) enumerates asynchronously by calling
        // IPersistFolder2::GetCurFolder() -> SHBindToObject(m_pidlRoot) on a worker thread.
        // We MUST rebuild m_pidlRoot with the new QueryFolderChildPidl so Refresh() enumerates
        // the updated query instead of the stale initial PIDL!
        PIDLIST_ABSOLUTE parentRoot = nullptr;
        if (SUCCEEDED(GetCurFolder(&parentRoot)) && parentRoot) {
            if (ILRemoveLastID(parentRoot)) {
                PITEMID_CHILD newChild = CreateQueryFolderChildPidl(newQuery, newTitle, scopeCopy);
                if (newChild) {
                    PIDLIST_ABSOLUTE newRoot = ILCombine(parentRoot, newChild);
                    ILFree(newChild);
                    if (newRoot) {
                        Initialize(newRoot);
                        ILFree(newRoot);
                    }
                }
            }
            ILFree(parentRoot);
        }
        return S_OK;
    }

    IFACEMETHODIMP GetCurrentKeyword(BSTR* pbstrKeyword) override {
        if (!pbstrKeyword) return E_POINTER;
        AcquireSRWLockShared(&m_queryLock);
        std::wstring kw = m_keyword;
        ReleaseSRWLockShared(&m_queryLock);
        *pbstrKeyword = SysAllocString(kw.c_str());
        return *pbstrKeyword ? S_OK : E_OUTOFMEMORY;
    }

    IFACEMETHODIMP GetScopeDir(BSTR* pbstrScopeDir) override {
        if (!pbstrScopeDir) return E_POINTER;
        AcquireSRWLockShared(&m_queryLock);
        std::wstring scope = m_scopeDir;
        ReleaseSRWLockShared(&m_queryLock);
        *pbstrScopeDir = SysAllocString(scope.c_str());
        return *pbstrScopeDir ? S_OK : E_OUTOFMEMORY;
    }

    // IShellFolder
    IFACEMETHODIMP ParseDisplayName(
        HWND, IBindCtx*, PWSTR pszDisplayName, ULONG* pchEaten,
        PIDLIST_RELATIVE* ppidl, ULONG* pdwAttributes) override {
        if (!pszDisplayName || !ppidl) return E_INVALIDARG;
        *ppidl = nullptr;

        if (!m_isQueryNode) {
            // Treat display name under root as an Everything query directly
            std::wstring query(pszDisplayName);
            std::wstring title = L"Everything: " + query;
            PITEMID_CHILD child = CreateQueryFolderChildPidl(query, title);
            if (!child) return E_OUTOFMEMORY;
            *ppidl = child;
            if (pchEaten) *pchEaten = static_cast<ULONG>(query.size());
            if (pdwAttributes) {
                *pdwAttributes &= (SFGAO_FOLDER | SFGAO_HASSUBFOLDER);
            }
            return S_OK;
        }

        return E_NOTIMPL;
    }

    IFACEMETHODIMP EnumObjects(HWND, SHCONTF grfFlags, IEnumIDList** ppenumIDList) override {
        if (!ppenumIDList) return E_POINTER;
        *ppenumIDList = nullptr;

        std::vector<PITEMID_CHILD> pidls;
        std::wstring localQuery;
        if (m_isQueryNode) {
            AcquireSRWLockShared(&m_queryLock);
            localQuery = m_query;
            ReleaseSRWLockShared(&m_queryLock);
        }
        if (m_isQueryNode && !localQuery.empty()) {
            Log(L"CEverythingSearchFolder::EnumObjects query='%s'", localQuery.c_str());
            SearchQueryResponse resp = QueryEverything14(localQuery, 500, 2500);
            if (resp.ok) {
                const bool wantFolders = (grfFlags & SHCONTF_FOLDERS) != 0;
                const bool wantNonFolders = (grfFlags & SHCONTF_NONFOLDERS) != 0;
                for (const auto& item : resp.items) {
                    if (item.isFolder && !wantFolders) continue;
                    if (!item.isFolder && !wantNonFolders) continue;
                    PITEMID_CHILD child = CreateResultItemChildPidl(item);
                    if (child) pidls.push_back(child);
                }
            }
        }

        auto* enumerator = new (std::nothrow) CEnumResultIDList(std::move(pidls));
        if (!enumerator) {
            for (auto* p : pidls) ILFree(p); // not moved-from when allocation failed
            return E_OUTOFMEMORY;
        }
        *ppenumIDList = enumerator;
        return S_OK;
    }

    IFACEMETHODIMP BindToObject(
        PCUIDLIST_RELATIVE pidl, IBindCtx* pbc, REFIID riid, void** ppv) override {
        if (!pidl || !ppv) return E_INVALIDARG;
        *ppv = nullptr;

        // Handle QueryFolder child under root
        if (!m_isQueryNode) {
            std::wstring query, title, scopeDir;
            if (ParseQueryFolderChildPidl(reinterpret_cast<PCUITEMID_CHILD>(pidl), query, title, &scopeDir)) {
                std::wstring effectiveQuery = query;
                {
                    std::lock_guard<std::mutex> lock(g_liveOverrideMtx);
                    auto it = g_liveQueryOverrides.find(MakeLiveOverrideKey(scopeDir, query));
                    if (it != g_liveQueryOverrides.end()) {
                        effectiveQuery = it->second;
                    }
                }
                auto* sub = new (std::nothrow) CEverythingSearchFolder(true, effectiveQuery, title, scopeDir);
                if (!sub) return E_OUTOFMEMORY;

                {
                    PITEMID_CHILD first = ILCloneFirst(pidl);
                    if (first) {
                        AcquireSRWLockShared(&m_rootLock);
                        PIDLIST_ABSOLUTE full = m_pidlRoot ? ILCombine(m_pidlRoot, first) : nullptr;
                        ReleaseSRWLockShared(&m_rootLock);
                        ILFree(first);
                        if (full) {
                            sub->Initialize(full);
                            ILFree(full);
                        }
                    }
                }

                // If there are deeper segments, delegate to sub
                PCUIDLIST_RELATIVE next = ILNext(pidl);
                HRESULT hr = S_OK;
                if (next && !ILIsEmpty(next)) {
                    hr = sub->BindToObject(next, pbc, riid, ppv);
                } else {
                    hr = sub->QueryInterface(riid, ppv);
                }
                sub->Release();
                return hr;
            }
            return E_INVALIDARG;
        }

        // Under a QueryFolder, binding to a ResultItem (e.g., double-clicking a matched folder)
        // delegates directly to the real filesystem folder!
        SearchResultItem item{};
        if (ParseResultItemChildPidl(reinterpret_cast<PCUITEMID_CHILD>(pidl), item)) {
            PCUIDLIST_RELATIVE nextSeg = ILNext(pidl);
            if (nextSeg && !ILIsEmpty(nextSeg)) return E_INVALIDARG; // result items have no sub-segments
            PIDLIST_ABSOLUTE realPidl = nullptr;
            HRESULT hr = SHParseDisplayName(item.fullPath.c_str(), pbc, &realPidl, 0, nullptr);
            if (SUCCEEDED(hr) && realPidl) {
                hr = SHBindToObject(nullptr, realPidl, pbc, riid, ppv);
                ILFree(realPidl);
                return hr;
            }
            return FAILED(hr) ? hr : E_FAIL;
        }

        return E_INVALIDARG;
    }

    IFACEMETHODIMP BindToStorage(
        PCUIDLIST_RELATIVE pidl, IBindCtx* pbc, REFIID riid, void** ppv) override {
        return BindToObject(pidl, pbc, riid, ppv);
    }

    IFACEMETHODIMP CompareIDs(
        LPARAM lParam, PCUIDLIST_RELATIVE pidl1, PCUIDLIST_RELATIVE pidl2) override {
        if (!pidl1 || !pidl2) return E_INVALIDARG;

        // EES-017: define a deterministic strict weak ordering across all PIDL types
        SearchResultItem a{}, b{};
        bool isResA = ParseResultItemChildPidl(reinterpret_cast<PCUITEMID_CHILD>(pidl1), a);
        bool isResB = ParseResultItemChildPidl(reinterpret_cast<PCUITEMID_CHILD>(pidl2), b);

        std::wstring q1, t1, s1, q2, t2, s2;
        bool isQryA = !isResA && ParseQueryFolderChildPidl(reinterpret_cast<PCUITEMID_CHILD>(pidl1), q1, t1, &s1);
        bool isQryB = !isResB && ParseQueryFolderChildPidl(reinterpret_cast<PCUITEMID_CHILD>(pidl2), q2, t2, &s2);

        const int rankA = isQryA ? 0 : (isResA ? 1 : 2);
        const int rankB = isQryB ? 0 : (isResB ? 1 : 2);
        if (rankA != rankB) {
            return MAKE_HRESULT(SEVERITY_SUCCESS, 0, static_cast<USHORT>(rankA < rankB ? -1 : 1));
        }

        if (isResA && isResB) {
            // Folders first
            if (a.isFolder != b.isFolder) {
                return MAKE_HRESULT(SEVERITY_SUCCESS, 0, a.isFolder ? static_cast<USHORT>(-1) : 1);
            }

            const UINT col = static_cast<UINT>(lParam & SHCIDS_COLUMNMASK);
            int cmp = 0;
            switch (col) {
                case kColFolder:
                    cmp = StrCmpLogicalW(a.folderPath.c_str(), b.folderPath.c_str());
                    break;
                case kColDateModified:
                    cmp = CompareFileTime(&a.dateModified, &b.dateModified);
                    break;
                case kColSize:
                    cmp = (a.fileSize < b.fileSize) ? -1 : ((a.fileSize > b.fileSize) ? 1 : 0);
                    break;
                case kColType:
                    cmp = StrCmpLogicalW(GetFileTypeText(a).c_str(), GetFileTypeText(b).c_str());
                    break;
                case kColName:
                default:
                    cmp = StrCmpLogicalW(a.fileName.c_str(), b.fileName.c_str());
                    break;
            }
            if (cmp == 0) {
                cmp = StrCmpLogicalW(a.fullPath.c_str(), b.fullPath.c_str());
            }
            return MAKE_HRESULT(SEVERITY_SUCCESS, 0, static_cast<USHORT>(cmp < 0 ? -1 : (cmp > 0 ? 1 : 0)));
        }

        if (isQryA && isQryB) {
            int cmp = _wcsicmp(q1.c_str(), q2.c_str());
            if (cmp == 0) cmp = _wcsicmp(s1.c_str(), s2.c_str());
            if (cmp == 0) cmp = _wcsicmp(t1.c_str(), t2.c_str());
            return MAKE_HRESULT(SEVERITY_SUCCESS, 0, static_cast<USHORT>(cmp < 0 ? -1 : (cmp > 0 ? 1 : 0)));
        }

        // Unknown/unparsed PIDLs: compare by raw length then bytes
        USHORT cb1 = 0, cb2 = 0;
        std::memcpy(&cb1, pidl1, sizeof(USHORT));
        std::memcpy(&cb2, pidl2, sizeof(USHORT));
        if (cb1 != cb2) {
            return MAKE_HRESULT(SEVERITY_SUCCESS, 0, static_cast<USHORT>(cb1 < cb2 ? -1 : 1));
        }
        int cmp = (cb1 > 0) ? std::memcmp(pidl1, pidl2, cb1) : 0;
        return MAKE_HRESULT(SEVERITY_SUCCESS, 0, static_cast<USHORT>(cmp < 0 ? -1 : (cmp > 0 ? 1 : 0)));
    }

    IFACEMETHODIMP CreateViewObject(HWND hwndOwner, REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        *ppv = nullptr;

        if (IsEqualIID(riid, IID_IShellView)) {
            if (m_isQueryNode && hwndOwner) {
                NotifySearchViewCreated(hwndOwner);
            }
            SFV_CREATE sfv{};
            sfv.cbSize = sizeof(sfv);
            sfv.pshf = static_cast<IShellFolder*>(this);
            auto* viewCb = new (std::nothrow) CEverythingViewCallback();
            sfv.psfvcb = viewCb;
            IShellView* psv = nullptr;
            HRESULT hr = SHCreateShellFolderView(&sfv, &psv);
            if (viewCb) viewCb->Release();
            if (SUCCEEDED(hr) && psv) {
                *ppv = psv;
            }
            return hr;
        }
        if (IsEqualIID(riid, IID_IExplorerPaneVisibility)) {
            *ppv = static_cast<IExplorerPaneVisibility*>(this);
            AddRef();
            return S_OK;
        }
        if (IsEqualIID(riid, IID_IContextMenu)) {
            PIDLIST_ABSOLUTE localRoot = nullptr;
            GetCurFolder(&localRoot);
            DEFCONTEXTMENU dcm{};
            dcm.hwnd = hwndOwner;
            dcm.pidlFolder = localRoot;
            dcm.psf = static_cast<IShellFolder*>(this);
            HRESULT hr = SHCreateDefaultContextMenu(&dcm, riid, ppv);
            if (localRoot) ILFree(localRoot);
            return hr;
        }
        return E_NOINTERFACE;
    }

    IFACEMETHODIMP GetAttributesOf(
        UINT cidl, PCUITEMID_CHILD_ARRAY apidl, SFGAOF* rgfInOut) override {
        if (!rgfInOut) return E_INVALIDARG;
        if (cidl == 0 || !apidl) {
            *rgfInOut &= (SFGAO_FOLDER | SFGAO_HASSUBFOLDER);
            return S_OK;
        }

        SFGAOF common = *rgfInOut;
        for (UINT i = 0; i < cidl; ++i) {
            SearchResultItem item{};
            if (ParseResultItemChildPidl(apidl[i], item)) {
                // No SFGAO_CANRENAME (SetNameOf unimplemented) and no SFGAO_FILESYSTEM (virtual items)
                SFGAOF attrs = SFGAO_CANCOPY | SFGAO_CANMOVE | SFGAO_CANDELETE | SFGAO_HASPROPSHEET;
                if (item.isFolder) {
                    attrs |= SFGAO_FOLDER | SFGAO_HASSUBFOLDER;
                }
                common &= attrs;
            } else if (IsValidPidlItem(apidl[i], PidlItemType::QueryFolder)) {
                common &= (SFGAO_FOLDER | SFGAO_HASSUBFOLDER);
            } else {
                common = 0;
            }
        }
        *rgfInOut = common;
        return S_OK;
    }

    IFACEMETHODIMP GetUIObjectOf(
        HWND hwndOwner, UINT cidl, PCUITEMID_CHILD_ARRAY apidl,
        REFIID riid, UINT* rgfReserved, void** ppv) override {
        if (!ppv) return E_POINTER;
        *ppv = nullptr;
        if (cidl == 0 || !apidl) return E_INVALIDARG;
        for (UINT i = 1; i < cidl; ++i) {
            if (IsValidPidlItem(apidl[0], PidlItemType::QueryFolder) !=
                IsValidPidlItem(apidl[i], PidlItemType::QueryFolder)) {
                return E_INVALIDARG;
            }
        }

        // If the child is a QueryFolder node, provide standard Folder associations / context menu
        // so ShellExecuteExW(SEE_MASK_IDLIST) and Explorer can open it as a native folder!
        if (IsValidPidlItem(apidl[0], PidlItemType::QueryFolder)) {
            if (IsEqualIID(riid, IID_IQueryAssociations)) {
                ASSOCIATIONELEMENT elem{};
                elem.ac = ASSOCCLASS_FOLDER;
                return AssocCreateForClasses(&elem, 1, riid, ppv);
            }
            if (IsEqualIID(riid, IID_IContextMenu)) {
                HKEY hKeys[1]{};
                UINT cKeys = 0;
                if (RegOpenKeyExW(HKEY_CLASSES_ROOT, L"Folder", 0, KEY_READ, &hKeys[0]) == ERROR_SUCCESS) {
                    cKeys = 1;
                }
                PIDLIST_ABSOLUTE localRoot = nullptr;
                GetCurFolder(&localRoot);
                DEFCONTEXTMENU dcm{};
                dcm.hwnd = hwndOwner;
                dcm.pidlFolder = localRoot;
                dcm.psf = static_cast<IShellFolder*>(this);
                dcm.cidl = cidl;
                dcm.apidl = apidl;
                dcm.cKeys = cKeys;
                dcm.aKeys = cKeys ? hKeys : nullptr;
                HRESULT hr = SHCreateDefaultContextMenu(&dcm, riid, ppv);
                if (localRoot) ILFree(localRoot);
                if (cKeys) RegCloseKey(hKeys[0]);
                return hr;
            }
            return E_NOINTERFACE;
        }

        // Resolve all selected ResultItems to real filesystem absolute PIDLs
        std::vector<PIDLIST_ABSOLUTE> realPidls;
        realPidls.reserve(cidl);
        std::wstring firstParentDir;
        bool sameParent = true;
        bool allFolders = true;

        for (UINT i = 0; i < cidl; ++i) {
            SearchResultItem item{};
            if (!ParseResultItemChildPidl(apidl[i], item)) {
                continue;
            }
            PIDLIST_ABSOLUTE realPidl = nullptr;
            if (SUCCEEDED(SHParseDisplayName(item.fullPath.c_str(), nullptr, &realPidl, 0, nullptr)) && realPidl) {
                if (realPidls.empty()) {
                    firstParentDir = item.folderPath;
                } else if (_wcsicmp(firstParentDir.c_str(), item.folderPath.c_str()) != 0) {
                    sameParent = false;
                }
                if (!item.isFolder) {
                    allFolders = false;
                }
                realPidls.push_back(realPidl);
            }
        }

        if (realPidls.empty()) {
            return E_NOINTERFACE;
        }

        auto freeRealPidls = [&]() {
            for (auto* p : realPidls) {
                if (p) ILFree(p);
            }
            realPidls.clear();
        };

        // Single item or multiple items from the SAME real folder:
        // Delegate directly to the real parent IShellFolder for 100% native UI objects.
        if (realPidls.size() == 1 || sameParent) {
            IShellFolder* realParent = nullptr;
            HRESULT hr = SHBindToParent(realPidls[0], IID_PPV_ARGS(&realParent), nullptr);
            if (SUCCEEDED(hr) && realParent) {
                std::vector<PCUITEMID_CHILD> realChildren;
                realChildren.reserve(realPidls.size());
                for (auto* p : realPidls) {
                    realChildren.push_back(ILFindLastID(p));
                }
                hr = realParent->GetUIObjectOf(
                    hwndOwner,
                    static_cast<UINT>(realChildren.size()),
                    realChildren.data(),
                    riid, rgfReserved, ppv);
                realParent->Release();
            }
            freeRealPidls();
            return hr;
        }

        // Multiple items spanning DIFFERENT folders:
        // Use IShellItemArray for native multi-folder IDataObject (Copy/Cut/Drag/Delete/Properties),
        // and SHCreateDefaultContextMenu backed by our multi-folder IDataObject for context menus.
        if (IsEqualIID(riid, IID_IDataObject)) {
            IShellItemArray* sia = nullptr;
            HRESULT hr = SHCreateShellItemArrayFromIDLists(
                static_cast<UINT>(realPidls.size()),
                const_cast<PCIDLIST_ABSOLUTE_ARRAY>(realPidls.data()),
                &sia);
            if (SUCCEEDED(hr) && sia) {
                hr = sia->BindToHandler(nullptr, BHID_DataObject, riid, ppv);
                sia->Release();
            }
            freeRealPidls();
            return hr;
        }

        if (IsEqualIID(riid, IID_IContextMenu) ||
            IsEqualIID(riid, IID_IContextMenu2) ||
            IsEqualIID(riid, IID_IContextMenu3)) {
            freeRealPidls();

            HKEY hKeys[2]{};
            UINT cKeys = 0;
            const wchar_t* primaryKey = allFolders ? L"Directory" : L"*";
            if (RegOpenKeyExW(HKEY_CLASSES_ROOT, primaryKey, 0, KEY_READ, &hKeys[cKeys]) == ERROR_SUCCESS) {
                ++cKeys;
            }
            if (RegOpenKeyExW(HKEY_CLASSES_ROOT, L"AllFilesystemObjects", 0, KEY_READ, &hKeys[cKeys]) == ERROR_SUCCESS) {
                ++cKeys;
            }

            PIDLIST_ABSOLUTE localRoot = nullptr;
            GetCurFolder(&localRoot);
            DEFCONTEXTMENU dcm{};
            dcm.hwnd = hwndOwner;
            dcm.pidlFolder = localRoot;
            dcm.psf = static_cast<IShellFolder*>(this);
            dcm.cidl = cidl;
            dcm.apidl = apidl;
            dcm.cKeys = cKeys;
            dcm.aKeys = cKeys ? hKeys : nullptr;
            HRESULT hr = SHCreateDefaultContextMenu(&dcm, riid, ppv);
            if (localRoot) ILFree(localRoot);
            for (UINT i = 0; i < cKeys; ++i) {
                RegCloseKey(hKeys[i]);
            }
            return hr;
        }

        if (IsEqualIID(riid, IID_IQueryAssociations)) {
            freeRealPidls();
            ASSOCIATIONELEMENT elems[2]{};
            UINT count = 0;
            elems[count++].ac = allFolders ? ASSOCCLASS_FOLDER : ASSOCCLASS_STAR;
            elems[count].ac = ASSOCCLASS_PROGID_STR;
            elems[count].pszClass = L"AllFilesystemObjects";
            ++count;
            return AssocCreateForClasses(elems, count, riid, ppv);
        }

        // Other interfaces (e.g. IQueryInfo): fall back to first item's real parent
        IShellFolder* realParent = nullptr;
        PCUITEMID_CHILD realChild = nullptr;
        HRESULT hr = SHBindToParent(realPidls[0], IID_PPV_ARGS(&realParent), &realChild);
        if (SUCCEEDED(hr) && realParent) {
            if (realChild) {
                hr = realParent->GetUIObjectOf(hwndOwner, 1, &realChild, riid, rgfReserved, ppv);
            } else {
                hr = E_FAIL;
            }
            realParent->Release();
        }
        freeRealPidls();
        return hr;
    }

    IFACEMETHODIMP GetDisplayNameOf(
        PCUITEMID_CHILD pidl, SHGDNF uFlags, STRRET* pName) override {
        if (!pidl || !pName) return E_INVALIDARG;

        std::wstring query, title;
        if (ParseQueryFolderChildPidl(pidl, query, title)) {
            if (uFlags & SHGDN_FORPARSING) {
                return StringToStrRet(query, pName);
            }
            return StringToStrRet(title, pName);
        }

        SearchResultItem item{};
        if (ParseResultItemChildPidl(pidl, item)) {
            if (uFlags & SHGDN_FORPARSING) {
                return StringToStrRet(item.fullPath, pName);
            }
            return StringToStrRet(item.fileName, pName);
        }

        return E_INVALIDARG;
    }

    IFACEMETHODIMP SetNameOf(
        HWND, PCUITEMID_CHILD, LPCWSTR, SHGDNF, PITEMID_CHILD*) override {
        return E_NOTIMPL;
    }

    // IShellFolder2
    IFACEMETHODIMP GetDefaultSearchGUID(GUID* pguid) override {
        if (!pguid) return E_POINTER;
        *pguid = GUID_NULL;
        return E_NOTIMPL;
    }

    IFACEMETHODIMP EnumSearches(IEnumExtraSearch** ppenum) override {
        if (!ppenum) return E_POINTER;
        *ppenum = nullptr;
        return E_NOTIMPL;
    }

    IFACEMETHODIMP GetDefaultColumn(DWORD, ULONG* pSort, ULONG* pDisplay) override {
        if (pSort) *pSort = kColName;
        if (pDisplay) *pDisplay = kColName;
        return S_OK;
    }

    IFACEMETHODIMP GetDefaultColumnState(UINT iColumn, SHCOLSTATEF* pcsFlags) override {
        if (!pcsFlags) return E_INVALIDARG;
        if (iColumn >= kColCount) return E_INVALIDARG;
        switch (iColumn) {
            case kColName:
            case kColFolder:
            case kColType:
                *pcsFlags = SHCOLSTATE_TYPE_STR | SHCOLSTATE_ONBYDEFAULT;
                return S_OK;
            case kColDateModified:
                *pcsFlags = SHCOLSTATE_TYPE_DATE | SHCOLSTATE_ONBYDEFAULT;
                return S_OK;
            case kColSize:
                *pcsFlags = SHCOLSTATE_TYPE_INT | SHCOLSTATE_ONBYDEFAULT;
                return S_OK;
            default:
                return E_INVALIDARG;
        }
    }

    IFACEMETHODIMP GetDetailsEx(
        PCUITEMID_CHILD pidl, const SHCOLUMNID* pscid, VARIANT* pv) override {
        if (!pidl || !pscid || !pv) return E_INVALIDARG;
        VariantInit(pv);

        SearchResultItem item{};
        if (!ParseResultItemChildPidl(pidl, item)) {
            std::wstring query, title, scopeDir;
            if (ParseQueryFolderChildPidl(pidl, query, title, &scopeDir)) {
                if (IsEqualPropertyKey(*pscid, PKEY_ItemNameDisplay)) {
                    return InitVariantFromString(title.c_str(), pv);
                }
                if (IsEqualPropertyKey(*pscid, PKEY_ItemFolderPathDisplay)) {
                    return InitVariantFromString(scopeDir.c_str(), pv);
                }
                if (IsEqualPropertyKey(*pscid, PKEY_ParsingPath)) {
                    return InitVariantFromString(query.c_str(), pv);
                }
                if (IsEqualPropertyKey(*pscid, PKEY_ItemTypeText)) {
                    return InitVariantFromString(L"搜索文件夹", pv);
                }
                return E_NOTIMPL;
            }
            return E_INVALIDARG;
        }

        if (IsEqualPropertyKey(*pscid, PKEY_ItemNameDisplay)) {
            return InitVariantFromString(item.fileName.c_str(), pv);
        }
        if (IsEqualPropertyKey(*pscid, PKEY_ItemFolderPathDisplay)) {
            return InitVariantFromString(item.folderPath.c_str(), pv);
        }
        if (IsEqualPropertyKey(*pscid, PKEY_ParsingPath)) {
            return InitVariantFromString(item.fullPath.c_str(), pv);
        }
        if (IsEqualPropertyKey(*pscid, PKEY_Size)) {
            if (!item.isFolder && item.fileSize >= 0) {
                return InitVariantFromUInt64(static_cast<ULONGLONG>(item.fileSize), pv);
            }
            return S_OK;
        }
        if (IsEqualPropertyKey(*pscid, PKEY_DateModified)) {
            if (item.dateModified.dwHighDateTime != 0 || item.dateModified.dwLowDateTime != 0) {
                return InitVariantFromFileTime(&item.dateModified, pv);
            }
            return S_OK;
        }
        if (IsEqualPropertyKey(*pscid, PKEY_ItemTypeText)) {
            std::wstring typeText = GetFileTypeText(item);
            return InitVariantFromString(typeText.c_str(), pv);
        }

        return E_NOTIMPL;
    }

    IFACEMETHODIMP GetDetailsOf(
        PCUITEMID_CHILD pidl, UINT iColumn, SHELLDETAILS* psd) override {
        if (!psd) return E_INVALIDARG;
        if (iColumn >= kColCount) return E_FAIL;

        if (!pidl) {
            // Column headers
            switch (iColumn) {
                case kColName:
                    psd->fmt = LVCFMT_LEFT;
                    psd->cxChar = 30;
                    return StringToStrRet(L"名称", &psd->str);
                case kColFolder:
                    psd->fmt = LVCFMT_LEFT;
                    psd->cxChar = 40;
                    return StringToStrRet(L"所在文件夹", &psd->str);
                case kColDateModified:
                    psd->fmt = LVCFMT_LEFT;
                    psd->cxChar = 20;
                    return StringToStrRet(L"修改日期", &psd->str);
                case kColSize:
                    psd->fmt = LVCFMT_RIGHT;
                    psd->cxChar = 14;
                    return StringToStrRet(L"大小", &psd->str);
                case kColType:
                    psd->fmt = LVCFMT_LEFT;
                    psd->cxChar = 18;
                    return StringToStrRet(L"类型", &psd->str);
                default:
                    return E_FAIL;
            }
        }

        SearchResultItem item{};
        if (!ParseResultItemChildPidl(pidl, item)) {
            std::wstring query, title, scopeDir;
            if (ParseQueryFolderChildPidl(pidl, query, title, &scopeDir)) {
                switch (iColumn) {
                    case kColName:   return StringToStrRet(title, &psd->str);
                    case kColFolder: return StringToStrRet(scopeDir, &psd->str);
                    case kColType:   return StringToStrRet(L"搜索文件夹", &psd->str);
                    default:         return StringToStrRet(L"", &psd->str);
                }
            }
            return E_INVALIDARG;
        }

        switch (iColumn) {
            case kColName:
                return StringToStrRet(item.fileName, &psd->str);
            case kColFolder:
                return StringToStrRet(item.folderPath, &psd->str);
            case kColDateModified:
                return StringToStrRet(FormatFileTime(item.dateModified), &psd->str);
            case kColSize:
                return StringToStrRet(item.isFolder ? L"" : FormatFileSize(item.fileSize), &psd->str);
            case kColType:
                return StringToStrRet(GetFileTypeText(item), &psd->str);
            default:
                return E_FAIL;
        }
    }

    IFACEMETHODIMP MapColumnToSCID(UINT iColumn, SHCOLUMNID* pscid) override {
        if (!pscid) return E_INVALIDARG;
        switch (iColumn) {
            case kColName:         *pscid = PKEY_ItemNameDisplay; return S_OK;
            case kColFolder:       *pscid = PKEY_ItemFolderPathDisplay; return S_OK;
            case kColDateModified: *pscid = PKEY_DateModified; return S_OK;
            case kColSize:         *pscid = PKEY_Size; return S_OK;
            case kColType:         *pscid = PKEY_ItemTypeText; return S_OK;
            default:               return E_FAIL;
        }
    }

private:
    LONG m_ref = 1;
    PIDLIST_ABSOLUTE m_pidlRoot = nullptr;
    SRWLOCK m_rootLock = SRWLOCK_INIT;
    SRWLOCK m_queryLock = SRWLOCK_INIT;
    bool m_isQueryNode = false;
    std::wstring m_query;
    std::wstring m_initialQuery;
    std::wstring m_keyword;
    std::wstring m_title;
    std::wstring m_scopeDir;
};

} // namespace

HRESULT CreateEverythingSearchFolderInstance(REFIID riid, void** ppv) {
    auto* folder = new (std::nothrow) CEverythingSearchFolder(false);
    if (!folder) return E_OUTOFMEMORY;
    HRESULT hr = folder->QueryInterface(riid, ppv);
    folder->Release();
    return hr;
}

PIDLIST_ABSOLUTE CreateEverythingSearchAbsolutePidl(
    const std::wstring& scopeDir,
    const std::wstring& keyword) {
    std::wstring rootParsing = std::wstring(L"shell:::") + kClsidString;
    PIDLIST_ABSOLUTE rootPidl = nullptr;
    HRESULT hr = SHParseDisplayName(rootParsing.c_str(), nullptr, &rootPidl, 0, nullptr);
    if (FAILED(hr) || !rootPidl) {
        Log(L"CreateEverythingSearchAbsolutePidl: SHParseDisplayName('%s') failed hr=0x%08X",
            rootParsing.c_str(), hr);
        return nullptr;
    }

    std::wstring query = BuildEverythingQuery(scopeDir, keyword);
    {
        std::lock_guard<std::mutex> lock(g_liveOverrideMtx);
        g_liveQueryOverrides.erase(MakeLiveOverrideKey(scopeDir, query));
    }
    std::wstring title = L"Everything: " + (keyword.empty() ? scopeDir : keyword);
    PITEMID_CHILD childPidl = CreateQueryFolderChildPidl(query, title, scopeDir);
    if (!childPidl) {
        ILFree(rootPidl);
        return nullptr;
    }

    PIDLIST_ABSOLUTE combined = ILCombine(rootPidl, childPidl);
    ILFree(rootPidl);
    ILFree(childPidl);
    return combined;
}

} // namespace ees
