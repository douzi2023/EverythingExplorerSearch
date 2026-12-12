#include "shell_folder.h"
#include "common_guids.h"
#include "everything_ipc.h"
#include "log.h"
#include "pidl_util.h"

#include <propkey.h>
#include <propvarutil.h>
#include <shellapi.h>
#include <shlwapi.h>
#include <strsafe.h>
#include <algorithm>
#include <vector>

namespace ees {

namespace {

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

    FILETIME localFt{};
    SYSTEMTIME st{};
    if (!FileTimeToLocalFileTime(&ft, &localFt) || !FileTimeToSystemTime(&localFt, &st)) {
        return L"";
    }
    wchar_t buf[64]{};
    _snwprintf_s(buf, _countof(buf), _TRUNCATE, L"%04u/%02u/%02u %02u:%02u",
                 st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute);
    return buf;
}

std::wstring GetFileTypeText(const SearchResultItem& item) {
    SHFILEINFOW sfi{};
    DWORD attrs = item.isFolder ? FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_NORMAL;
    if (SHGetFileInfoW(item.fullPath.c_str(), attrs, &sfi, sizeof(sfi),
                       SHGFI_TYPENAME | SHGFI_USEFILEATTRIBUTES)) {
        return sfi.szTypeName;
    }
    return item.isFolder ? L"文件夹" : L"文件";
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
        m_index = (m_index + celt < m_items.size()) ? (m_index + celt) : m_items.size();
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
            copy.push_back(ILCloneChild(p));
        }
        auto* cloned = new (std::nothrow) CEnumResultIDList(std::move(copy));
        if (!cloned) return E_OUTOFMEMORY;
        cloned->m_index = m_index;
        *ppenum = cloned;
        return S_OK;
    }

private:
    LONG m_ref = 1;
    std::vector<PITEMID_CHILD> m_items;
    size_t m_index = 0;
};

class CEverythingSearchFolder final : public IShellFolder2, public IPersistFolder2 {
public:
    CEverythingSearchFolder(bool isQueryNode = false, std::wstring query = {}, std::wstring title = {})
        : m_isQueryNode(isQueryNode), m_query(std::move(query)), m_title(std::move(title)) {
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
        if (m_pidlRoot) {
            ILFree(m_pidlRoot);
            m_pidlRoot = nullptr;
        }
        if (pidl) {
            m_pidlRoot = ILCloneFull(pidl);
            if (!m_pidlRoot) return E_OUTOFMEMORY;
        }
        return S_OK;
    }

    // IPersistFolder2
    IFACEMETHODIMP GetCurFolder(PIDLIST_ABSOLUTE* ppidl) override {
        if (!ppidl) return E_POINTER;
        if (!m_pidlRoot) {
            *ppidl = nullptr;
            return S_FALSE;
        }
        *ppidl = ILCloneFull(m_pidlRoot);
        return *ppidl ? S_OK : E_OUTOFMEMORY;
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
        if (m_isQueryNode && !m_query.empty()) {
            Log(L"CEverythingSearchFolder::EnumObjects query='%s'", m_query.c_str());
            SearchQueryResponse resp = QueryEverything14(m_query, 500, 2500);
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
        if (!enumerator) return E_OUTOFMEMORY;
        *ppenumIDList = enumerator;
        return S_OK;
    }

    IFACEMETHODIMP BindToObject(
        PCUIDLIST_RELATIVE pidl, IBindCtx* pbc, REFIID riid, void** ppv) override {
        if (!pidl || !ppv) return E_INVALIDARG;
        *ppv = nullptr;

        // Handle QueryFolder child under root
        if (!m_isQueryNode) {
            std::wstring query, title;
            if (ParseQueryFolderChildPidl(reinterpret_cast<PCUITEMID_CHILD>(pidl), query, title)) {
                auto* sub = new (std::nothrow) CEverythingSearchFolder(true, query, title);
                if (!sub) return E_OUTOFMEMORY;

                if (m_pidlRoot) {
                    PIDLIST_ABSOLUTE full = ILCombine(m_pidlRoot, pidl);
                    if (full) {
                        sub->Initialize(full);
                        ILFree(full);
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
            PIDLIST_ABSOLUTE realPidl = nullptr;
            HRESULT hr = SHParseDisplayName(item.fullPath.c_str(), pbc, &realPidl, 0, nullptr);
            if (SUCCEEDED(hr) && realPidl) {
                hr = SHBindToObject(nullptr, realPidl, pbc, riid, ppv);
                ILFree(realPidl);
                return hr;
            }
            return hr;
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

        SearchResultItem a{}, b{};
        bool okA = ParseResultItemChildPidl(reinterpret_cast<PCUITEMID_CHILD>(pidl1), a);
        bool okB = ParseResultItemChildPidl(reinterpret_cast<PCUITEMID_CHILD>(pidl2), b);
        if (okA && okB) {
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

        std::wstring q1, t1, q2, t2;
        if (ParseQueryFolderChildPidl(reinterpret_cast<PCUITEMID_CHILD>(pidl1), q1, t1) &&
            ParseQueryFolderChildPidl(reinterpret_cast<PCUITEMID_CHILD>(pidl2), q2, t2)) {
            int cmp = _wcsicmp(q1.c_str(), q2.c_str());
            return MAKE_HRESULT(SEVERITY_SUCCESS, 0, static_cast<USHORT>(cmp < 0 ? -1 : (cmp > 0 ? 1 : 0)));
        }

        return MAKE_HRESULT(SEVERITY_SUCCESS, 0, 0);
    }

    IFACEMETHODIMP CreateViewObject(HWND hwndOwner, REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        *ppv = nullptr;

        if (IsEqualIID(riid, IID_IShellView)) {
            SFV_CREATE sfv{};
            sfv.cbSize = sizeof(sfv);
            sfv.pshf = static_cast<IShellFolder*>(this);
            IShellView* psv = nullptr;
            HRESULT hr = SHCreateShellFolderView(&sfv, &psv);
            if (SUCCEEDED(hr) && psv) {
                *ppv = psv;
            }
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
                SFGAOF attrs = SFGAO_CANCOPY | SFGAO_CANMOVE | SFGAO_CANDELETE |
                               SFGAO_CANRENAME | SFGAO_HASPROPSHEET | SFGAO_FILESYSTEM;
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
                DEFCONTEXTMENU dcm{};
                dcm.hwnd = hwndOwner;
                dcm.pidlFolder = m_pidlRoot;
                dcm.psf = static_cast<IShellFolder*>(this);
                dcm.cidl = cidl;
                dcm.apidl = apidl;
                dcm.cKeys = cKeys;
                dcm.aKeys = cKeys ? hKeys : nullptr;
                HRESULT hr = SHCreateDefaultContextMenu(&dcm, riid, ppv);
                if (cKeys) RegCloseKey(hKeys[0]);
                return hr;
            }
            return E_NOINTERFACE;
        }

        // Delegate UI objects (IExtractIconW, IContextMenu, IDataObject, IQueryInfo, etc.)
        // for the first item directly to its real parent filesystem IShellFolder.
        // This gives 100% native icons, double-click open, and full context menu!
        SearchResultItem item{};
        if (ParseResultItemChildPidl(apidl[0], item)) {
            PIDLIST_ABSOLUTE realPidl = nullptr;
            HRESULT hr = SHParseDisplayName(item.fullPath.c_str(), nullptr, &realPidl, 0, nullptr);
            if (SUCCEEDED(hr) && realPidl) {
                IShellFolder* realParent = nullptr;
                PCUITEMID_CHILD realChild = nullptr;
                hr = SHBindToParent(realPidl, IID_PPV_ARGS(&realParent), &realChild);
                if (SUCCEEDED(hr) && realParent && realChild) {
                    hr = realParent->GetUIObjectOf(hwndOwner, 1, &realChild, riid, rgfReserved, ppv);
                    realParent->Release();
                }
                ILFree(realPidl);
                return hr;
            }
            return hr;
        }

        return E_NOINTERFACE;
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
    bool m_isQueryNode = false;
    std::wstring m_query;
    std::wstring m_title;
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
    std::wstring title = L"Everything: " + (keyword.empty() ? scopeDir : keyword);
    PITEMID_CHILD childPidl = CreateQueryFolderChildPidl(query, title);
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
