#include "search_hook.h"
#include "everything_ipc.h"
#include "log.h"
#include "shell_folder.h"

#include <MinHook.h>
#include <windows.h>
#include <exdisp.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <structuredquery.h>
#include <structuredquerycondition.h>
#include <atomic>
#include <set>
#include <mutex>
#include <string>
#include <vector>

namespace ees {

namespace {

std::atomic<bool> g_hooksInstalled{false};
thread_local bool g_inHook = false;

using PfnSHParseDisplayName = HRESULT(WINAPI*)(
    PCWSTR pszName, IBindCtx* pbc, PIDLIST_ABSOLUTE* ppidl,
    SFGAOF sfgaoIn, SFGAOF* psfgaoOut);

using PfnSHCreateItemFromParsingName = HRESULT(WINAPI*)(
    PCWSTR pszPath, IBindCtx* pbc, REFIID riid, void** ppv);

using PfnCoCreateInstance = HRESULT(WINAPI*)(
    REFCLSID rclsid, LPUNKNOWN pUnkOuter, DWORD dwClsContext,
    REFIID riid, LPVOID* ppv);

using PfnSHCoCreateInstance = HRESULT(WINAPI*)(
    PCWSTR pszCLSID, const CLSID* pclsid, IUnknown* pUnkOuter,
    REFIID riid, void** ppv);

using PfnSHCoCreateInstanceWorker = HRESULT(WINAPI*)(
    PCWSTR pszCLSID, const CLSID* pclsid, IUnknown* pUnkOuter,
    REFIID riid, void** ppv);

using PfnDllGetClassObject = HRESULT(WINAPI*)(
    REFCLSID rclsid, REFIID riid, LPVOID* ppv);

using PfnBrowseObject = HRESULT(STDMETHODCALLTYPE*)(
    IShellBrowser* pThis, PCUIDLIST_RELATIVE pidl, UINT wFlags);

PfnSHParseDisplayName g_origSHParseDisplayName = nullptr;
PfnSHParseDisplayName g_origWS_SHParseDisplayName = nullptr;
PfnSHCreateItemFromParsingName g_origSHCreateItemFromParsingName = nullptr;
PfnSHCreateItemFromParsingName g_origWS_SHCreateItemFromParsingName = nullptr;
PfnCoCreateInstance g_origCoCreateInstance = nullptr;
PfnSHCoCreateInstance g_origSHCoCreateInstance = nullptr;
PfnSHCoCreateInstanceWorker g_origWS_SHCoCreateInstanceWorker = nullptr;
PfnDllGetClassObject g_origSearchFolderDllGetClassObject = nullptr;
PfnBrowseObject g_origBrowseObject = nullptr;
std::atomic<bool> g_browseHooked{false};
std::atomic<bool> g_stopWatcher{false};

bool IsEverythingRunning() {
    return FindWindowW(L"EVERYTHING_TASKBAR_NOTIFICATION", nullptr) != nullptr;
}

int HexVal(wchar_t c) {
    if (c >= L'0' && c <= L'9') return c - L'0';
    if (c >= L'a' && c <= L'f') return 10 + (c - L'a');
    if (c >= L'A' && c <= L'F') return 10 + (c - L'A');
    return -1;
}

std::wstring UrlDecodeUtf8(const std::wstring& encoded) {
    std::string bytes;
    bytes.reserve(encoded.size());
    for (size_t i = 0; i < encoded.size(); ++i) {
        if (encoded[i] == L'%' && i + 2 < encoded.size()) {
            int hi = HexVal(encoded[i + 1]);
            int lo = HexVal(encoded[i + 2]);
            if (hi >= 0 && lo >= 0) {
                bytes.push_back(static_cast<char>((hi << 4) | lo));
                i += 2;
                continue;
            }
        } else if (encoded[i] == L'+') {
            bytes.push_back(' ');
            continue;
        }
        // Fallback: encode BMP char as UTF-8
        wchar_t wc = encoded[i];
        char tmp[4]{};
        int n = WideCharToMultiByte(CP_UTF8, 0, &wc, 1, tmp, sizeof(tmp), nullptr, nullptr);
        if (n > 0) bytes.append(tmp, n);
    }

    if (bytes.empty()) return {};
    int wlen = MultiByteToWideChar(CP_UTF8, 0, bytes.data(), static_cast<int>(bytes.size()), nullptr, 0);
    if (wlen <= 0) return {};
    std::wstring out(static_cast<size_t>(wlen), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, bytes.data(), static_cast<int>(bytes.size()), out.data(), wlen);
    return out;
}

std::wstring Trim(const std::wstring& s) {
    size_t start = s.find_first_not_of(L" \t\r\n");
    if (start == std::wstring::npos) return {};
    size_t end = s.find_last_not_of(L" \t\r\n");
    return s.substr(start, end - start + 1);
}

// Parse Windows Explorer search-ms: URI into (scopeDir, keyword)
// Example:
// search-ms:displayname=Search%20Results%20in%20Work&crumb=System.Generic.String%3Ahello&crumb=location:D%3A%5CWork
bool ParseSearchMsUri(const std::wstring& uri, std::wstring& outScope, std::wstring& outKeyword) {
    if (_wcsnicmp(uri.c_str(), L"search-ms:", 10) != 0) {
        return false;
    }

    std::wstring body = uri.substr(10);
    std::vector<std::wstring> keywords;

    size_t pos = 0;
    while (pos < body.size()) {
        size_t amp = body.find(L'&', pos);
        std::wstring part = (amp == std::wstring::npos) ? body.substr(pos) : body.substr(pos, amp - pos);
        pos = (amp == std::wstring::npos) ? body.size() : amp + 1;

        size_t eq = part.find(L'=');
        if (eq == std::wstring::npos) continue;
        std::wstring key = part.substr(0, eq);
        std::wstring val = UrlDecodeUtf8(part.substr(eq + 1));

        if (_wcsicmp(key.c_str(), L"crumb") == 0) {
            // Check location:
            if (_wcsnicmp(val.c_str(), L"location:", 9) == 0) {
                std::wstring loc = Trim(val.substr(9));
                // Only use filesystem paths (e.g. C:\... or \\server\...)
                if ((loc.size() >= 2 && loc[1] == L':') ||
                    (loc.size() >= 2 && loc[0] == L'\\' && loc[1] == L'\\')) {
                    outScope = loc;
                }
            } else {
                // Typical crumb: "System.Generic.String:foo" or "foo" or "~<foo"
                size_t colon = val.find(L':');
                std::wstring kw = (colon != std::wstring::npos) ? val.substr(colon + 1) : val;
                // Strip leading AQS operator characters like ~< or =
                while (!kw.empty() && (kw[0] == L'~' || kw[0] == L'<' || kw[0] == L'=')) {
                    kw.erase(kw.begin());
                }
                kw = Trim(kw);
                if (!kw.empty()) {
                    keywords.push_back(kw);
                }
            }
        }
    }

    for (size_t i = 0; i < keywords.size(); ++i) {
        if (i > 0) outKeyword.push_back(L' ');
        outKeyword += keywords[i];
    }

    return !outKeyword.empty();
}

// Extract leaf text terms recursively from a Windows Structured Query ICondition tree
void ExtractConditionTerms(ICondition* cond, std::vector<std::wstring>& outTerms) {
    if (!cond) return;
    CONDITION_TYPE type{};
    if (FAILED(cond->GetConditionType(&type))) return;

    if (type == CT_AND_CONDITION || type == CT_OR_CONDITION) {
        IEnumUnknown* subEnum = nullptr;
        if (SUCCEEDED(cond->GetSubConditions(IID_PPV_ARGS(&subEnum))) && subEnum) {
            IUnknown* unk = nullptr;
            while (subEnum->Next(1, &unk, nullptr) == S_OK) {
                ICondition* subCond = nullptr;
                if (SUCCEEDED(unk->QueryInterface(IID_PPV_ARGS(&subCond))) && subCond) {
                    ExtractConditionTerms(subCond, outTerms);
                    subCond->Release();
                }
                unk->Release();
            }
            subEnum->Release();
        }
    } else if (type == CT_NOT_CONDITION) {
        ICondition* subCond = nullptr;
        if (SUCCEEDED(cond->GetSubConditions(IID_PPV_ARGS(&subCond))) && subCond) {
            ExtractConditionTerms(subCond, outTerms);
            subCond->Release();
        }
    } else if (type == CT_LEAF_CONDITION) {
        PROPVARIANT pv{};
        PropVariantInit(&pv);
        PWSTR propName = nullptr;
        CONDITION_OPERATION op{};
        if (SUCCEEDED(cond->GetComparisonInfo(&propName, &op, &pv))) {
            if (pv.vt == VT_LPWSTR && pv.pwszVal && pv.pwszVal[0] != L'\0') {
                std::wstring term = Trim(pv.pwszVal);
                if (!term.empty()) {
                    outTerms.push_back(term);
                }
            }
            if (propName) CoTaskMemFree(propName);
            PropVariantClear(&pv);
        }
    }
}

// Proxy wrapper for CLSID_SearchFolderItemFactory so we can capture Scope & Condition cleanly
class CProxySearchFolderItemFactory final : public ISearchFolderItemFactory {
public:
    explicit CProxySearchFolderItemFactory(ISearchFolderItemFactory* inner)
        : m_inner(inner) {
        if (m_inner) m_inner->AddRef();
    }

    ~CProxySearchFolderItemFactory() {
        if (m_inner) m_inner->Release();
    }

    // IUnknown
    IFACEMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, IID_ISearchFolderItemFactory)) {
            *ppv = static_cast<ISearchFolderItemFactory*>(this);
            AddRef();
            return S_OK;
        }
        return m_inner ? m_inner->QueryInterface(riid, ppv) : E_NOINTERFACE;
    }

    IFACEMETHODIMP_(ULONG) AddRef() override {
        return static_cast<ULONG>(InterlockedIncrement(&m_ref));
    }

    IFACEMETHODIMP_(ULONG) Release() override {
        ULONG r = static_cast<ULONG>(InterlockedDecrement(&m_ref));
        if (r == 0) delete this;
        return r;
    }

    // ISearchFolderItemFactory forwarding + capture
    IFACEMETHODIMP SetDisplayName(LPCWSTR pszDisplayName) override {
        if (pszDisplayName) {
            m_displayName = pszDisplayName;
        }
        return m_inner->SetDisplayName(pszDisplayName);
    }

    IFACEMETHODIMP SetFolderTypeID(FOLDERTYPEID ftid) override {
        return m_inner->SetFolderTypeID(ftid);
    }

    IFACEMETHODIMP SetFolderLogicalViewMode(FOLDERLOGICALVIEWMODE flvm) override {
        return m_inner->SetFolderLogicalViewMode(flvm);
    }

    IFACEMETHODIMP SetIconSize(int iIconSize) override {
        return m_inner->SetIconSize(iIconSize);
    }

    IFACEMETHODIMP SetVisibleColumns(UINT cVisibleColumns, const PROPERTYKEY* rgKey) override {
        return m_inner->SetVisibleColumns(cVisibleColumns, rgKey);
    }

    IFACEMETHODIMP SetSortColumns(UINT cSortColumns, SORTCOLUMN* rgSortColumns) override {
        return m_inner->SetSortColumns(cSortColumns, rgSortColumns);
    }

    IFACEMETHODIMP SetGroupColumn(REFPROPERTYKEY keyGroup) override {
        return m_inner->SetGroupColumn(keyGroup);
    }

    IFACEMETHODIMP SetStacks(UINT cStackKeys, PROPERTYKEY* rgStackKeys) override {
        return m_inner->SetStacks(cStackKeys, rgStackKeys);
    }

    IFACEMETHODIMP SetScope(IShellItemArray* psiScope) override {
        m_scopeDir.clear();
        if (psiScope) {
            DWORD count = 0;
            if (SUCCEEDED(psiScope->GetCount(&count)) && count > 0) {
                IShellItem* item = nullptr;
                if (SUCCEEDED(psiScope->GetItemAt(0, &item)) && item) {
                    PWSTR path = nullptr;
                    if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &path)) && path) {
                        m_scopeDir = path;
                        CoTaskMemFree(path);
                    }
                    item->Release();
                }
            }
        }
        Log(L"SearchFactory::SetScope scope='%s'", m_scopeDir.c_str());
        return m_inner->SetScope(psiScope);
    }

    IFACEMETHODIMP SetCondition(ICondition* pCondition) override {
        m_keyword.clear();
        std::vector<std::wstring> terms;
        ExtractConditionTerms(pCondition, terms);
        // Deduplicate simple repeated terms
        for (const auto& t : terms) {
            if (m_keyword.find(t) == std::wstring::npos) {
                if (!m_keyword.empty()) m_keyword.push_back(L' ');
                m_keyword += t;
            }
        }
        Log(L"SearchFactory::SetCondition keyword='%s'", m_keyword.c_str());
        return m_inner->SetCondition(pCondition);
    }

    IFACEMETHODIMP GetShellItem(REFIID riid, void** ppv) override {
        if (!m_keyword.empty() && IsEverythingRunning() && !g_inHook) {
            g_inHook = true;
            PIDLIST_ABSOLUTE pidl = CreateEverythingSearchAbsolutePidl(m_scopeDir, m_keyword);
            g_inHook = false;
            if (pidl) {
                Log(L"SearchFactory::GetShellItem -> redirected to Everything! scope='%s', kw='%s'",
                    m_scopeDir.c_str(), m_keyword.c_str());
                HRESULT hr = SHCreateItemFromIDList(pidl, riid, ppv);
                ILFree(pidl);
                if (SUCCEEDED(hr)) return hr;
            }
        }
        return m_inner->GetShellItem(riid, ppv);
    }

    IFACEMETHODIMP GetIDList(PIDLIST_ABSOLUTE* ppidl) override {
        if (!m_keyword.empty() && IsEverythingRunning() && !g_inHook) {
            g_inHook = true;
            PIDLIST_ABSOLUTE pidl = CreateEverythingSearchAbsolutePidl(m_scopeDir, m_keyword);
            g_inHook = false;
            if (pidl) {
                Log(L"SearchFactory::GetIDList -> redirected to Everything! scope='%s', kw='%s'",
                    m_scopeDir.c_str(), m_keyword.c_str());
                *ppidl = pidl;
                return S_OK;
            }
        }
        return m_inner->GetIDList(ppidl);
    }

private:
    LONG m_ref = 1;
    ISearchFolderItemFactory* m_inner = nullptr;
    std::wstring m_displayName;
    std::wstring m_scopeDir;
    std::wstring m_keyword;
};

HRESULT WINAPI HookedSHParseDisplayNameImpl(
    PfnSHParseDisplayName origFn, const wchar_t* tag,
    PCWSTR pszName, IBindCtx* pbc, PIDLIST_ABSOLUTE* ppidl,
    SFGAOF sfgaoIn, SFGAOF* psfgaoOut) {
    if (!g_inHook && pszName && _wcsnicmp(pszName, L"search-ms:", 10) == 0) {
        Log(L"%s saw: %s", tag, pszName);
        std::wstring scope, keyword;
        if (ParseSearchMsUri(pszName, scope, keyword) && IsEverythingRunning()) {
            g_inHook = true;
            PIDLIST_ABSOLUTE evPidl = CreateEverythingSearchAbsolutePidl(scope, keyword);
            g_inHook = false;
            if (evPidl) {
                Log(L"%s -> redirected! scope='%s', kw='%s'",
                    tag, scope.c_str(), keyword.c_str());
                *ppidl = evPidl;
                if (psfgaoOut) *psfgaoOut = sfgaoIn & (SFGAO_FOLDER | SFGAO_HASSUBFOLDER);
                return S_OK;
            }
        }
    }
    return origFn(pszName, pbc, ppidl, sfgaoIn, psfgaoOut);
}

HRESULT WINAPI HookedSHParseDisplayName(
    PCWSTR pszName, IBindCtx* pbc, PIDLIST_ABSOLUTE* ppidl,
    SFGAOF sfgaoIn, SFGAOF* psfgaoOut) {
    return HookedSHParseDisplayNameImpl(
        g_origSHParseDisplayName, L"shell32!SHParseDisplayName",
        pszName, pbc, ppidl, sfgaoIn, psfgaoOut);
}

HRESULT WINAPI HookedWS_SHParseDisplayName(
    PCWSTR pszName, IBindCtx* pbc, PIDLIST_ABSOLUTE* ppidl,
    SFGAOF sfgaoIn, SFGAOF* psfgaoOut) {
    return HookedSHParseDisplayNameImpl(
        g_origWS_SHParseDisplayName, L"windows.storage!SHParseDisplayName",
        pszName, pbc, ppidl, sfgaoIn, psfgaoOut);
}

HRESULT WINAPI HookedSHCreateItemFromParsingNameImpl(
    PfnSHCreateItemFromParsingName origFn, const wchar_t* tag,
    PCWSTR pszPath, IBindCtx* pbc, REFIID riid, void** ppv) {
    if (!g_inHook && pszPath && _wcsnicmp(pszPath, L"search-ms:", 10) == 0) {
        Log(L"%s saw: %s", tag, pszPath);
        std::wstring scope, keyword;
        if (ParseSearchMsUri(pszPath, scope, keyword) && IsEverythingRunning()) {
            g_inHook = true;
            PIDLIST_ABSOLUTE evPidl = CreateEverythingSearchAbsolutePidl(scope, keyword);
            g_inHook = false;
            if (evPidl) {
                Log(L"%s -> redirected! scope='%s', kw='%s'",
                    tag, scope.c_str(), keyword.c_str());
                HRESULT hr = SHCreateItemFromIDList(evPidl, riid, ppv);
                ILFree(evPidl);
                if (SUCCEEDED(hr)) return hr;
            }
        }
    }
    return origFn(pszPath, pbc, riid, ppv);
}

HRESULT WINAPI HookedSHCreateItemFromParsingName(
    PCWSTR pszPath, IBindCtx* pbc, REFIID riid, void** ppv) {
    return HookedSHCreateItemFromParsingNameImpl(
        g_origSHCreateItemFromParsingName, L"shell32!SHCreateItemFromParsingName",
        pszPath, pbc, riid, ppv);
}

HRESULT WINAPI HookedWS_SHCreateItemFromParsingName(
    PCWSTR pszPath, IBindCtx* pbc, REFIID riid, void** ppv) {
    return HookedSHCreateItemFromParsingNameImpl(
        g_origWS_SHCreateItemFromParsingName, L"windows.storage!SHCreateItemFromParsingName",
        pszPath, pbc, riid, ppv);
}

void MaybeWrapSearchFactory(const wchar_t* tag, REFIID riid, void** ppv) {
    if (!ppv || !*ppv) return;
    wchar_t iidStr[64]{};
    StringFromGUID2(riid, iidStr, _countof(iidStr));
    Log(L"%s intercepted CLSID_SearchFolderItemFactory, riid=%s", tag, iidStr);

    auto* unk = static_cast<IUnknown*>(*ppv);
    ISearchFolderItemFactory* rawFactory = nullptr;
    if (SUCCEEDED(unk->QueryInterface(IID_PPV_ARGS(&rawFactory))) && rawFactory) {
        auto* proxy = new (std::nothrow) CProxySearchFolderItemFactory(rawFactory);
        rawFactory->Release();
        if (proxy) {
            void* wrapped = nullptr;
            if (SUCCEEDED(proxy->QueryInterface(riid, &wrapped)) && wrapped) {
                unk->Release();
                *ppv = wrapped;
                Log(L"%s wrapped CLSID_SearchFolderItemFactory OK", tag);
            }
            proxy->Release();
        }
    }
}

HRESULT WINAPI HookedCoCreateInstance(
    REFCLSID rclsid, LPUNKNOWN pUnkOuter, DWORD dwClsContext,
    REFIID riid, LPVOID* ppv) {
    HRESULT hr = g_origCoCreateInstance(rclsid, pUnkOuter, dwClsContext, riid, ppv);
    if (SUCCEEDED(hr) && ppv && *ppv &&
        !g_inHook &&
        IsEqualCLSID(rclsid, CLSID_SearchFolderItemFactory)) {
        MaybeWrapSearchFactory(L"combase!CoCreateInstance", riid, ppv);
    }
    return hr;
}

HRESULT WINAPI HookedSHCoCreateInstance(
    PCWSTR pszCLSID, const CLSID* pclsid, IUnknown* pUnkOuter,
    REFIID riid, void** ppv) {
    HRESULT hr = g_origSHCoCreateInstance(pszCLSID, pclsid, pUnkOuter, riid, ppv);
    if (SUCCEEDED(hr) && ppv && *ppv && !g_inHook) {
        bool isFactory = (pclsid && IsEqualCLSID(*pclsid, CLSID_SearchFolderItemFactory));
        if (!isFactory && pszCLSID) {
            CLSID parsed{};
            if (SUCCEEDED(CLSIDFromString(pszCLSID, &parsed))) {
                isFactory = IsEqualCLSID(parsed, CLSID_SearchFolderItemFactory);
            }
        }
        if (isFactory) {
            MaybeWrapSearchFactory(L"shell32!SHCoCreateInstance", riid, ppv);
        }
    }
    return hr;
}

HRESULT WINAPI HookedWS_SHCoCreateInstanceWorker(
    PCWSTR pszCLSID, const CLSID* pclsid, IUnknown* pUnkOuter,
    REFIID riid, void** ppv) {
    HRESULT hr = g_origWS_SHCoCreateInstanceWorker(pszCLSID, pclsid, pUnkOuter, riid, ppv);
    if (SUCCEEDED(hr) && ppv && *ppv && !g_inHook) {
        bool isFactory = (pclsid && IsEqualCLSID(*pclsid, CLSID_SearchFolderItemFactory));
        if (!isFactory && pszCLSID) {
            CLSID parsed{};
            if (SUCCEEDED(CLSIDFromString(pszCLSID, &parsed))) {
                isFactory = IsEqualCLSID(parsed, CLSID_SearchFolderItemFactory);
            }
        }
        if (isFactory) {
            MaybeWrapSearchFactory(L"windows.storage!SHCoCreateInstanceWorker", riid, ppv);
        }
    }
    return hr;
}

HRESULT WINAPI HookedSearchFolderDllGetClassObject(
    REFCLSID rclsid, REFIID riid, LPVOID* ppv) {
    wchar_t clsidStr[64]{}, iidStr[64]{};
    StringFromGUID2(rclsid, clsidStr, _countof(clsidStr));
    StringFromGUID2(riid, iidStr, _countof(iidStr));
    Log(L"SearchFolder!DllGetClassObject clsid=%s riid=%s", clsidStr, iidStr);
    return g_origSearchFolderDllGetClassObject(rclsid, riid, ppv);
}

std::wstring GetPidlName(PCIDLIST_ABSOLUTE pidl, SIGDN sigdn) {
    if (!pidl) return {};
    PWSTR str = nullptr;
    if (SUCCEEDED(SHGetNameFromIDList(pidl, sigdn, &str)) && str) {
        std::wstring out(str);
        CoTaskMemFree(str);
        return out;
    }
    return {};
}

// {04731B67-D933-450A-90E6-4ACD2E9408FE} CLSID_SearchFolder
constexpr CLSID kClsidSearchFolder = {
    0x04731b67, 0xd933, 0x450a, { 0x90, 0xe6, 0x4a, 0xcd, 0x2e, 0x94, 0x08, 0xfe }
};
// {B2952B16-0E07-4E5A-B993-58C52CB94CAE} CLSID_DBFolder (Windows 10 Search Results)
constexpr CLSID kClsidDBFolder = {
    0xb2952b16, 0x0e07, 0x4e5a, { 0xb9, 0x93, 0x58, 0xc5, 0x2c, 0xb9, 0x4c, 0xae }
};

bool IsSearchFolderPidl(PCIDLIST_ABSOLUTE pidl, const std::wstring& url,
                        const std::wstring& parsing, const std::wstring& display) {
    if (!pidl) return false;
    IPersist* persist = nullptr;
    if (SUCCEEDED(SHBindToObject(nullptr, pidl, nullptr, IID_PPV_ARGS(&persist))) && persist) {
        CLSID clsid{};
        HRESULT hr = persist->GetClassID(&clsid);
        persist->Release();
        if (SUCCEEDED(hr)) {
            if (IsEqualCLSID(clsid, kClsidSearchFolder) || IsEqualCLSID(clsid, kClsidDBFolder)) {
                return true;
            }
        }
    }
    // Fallback for Windows 10 Explorer search PIDLs whose parsing name is "<Search Results in X>&<query>"
    if (url.empty() && !display.empty() && parsing.size() > display.size() + 1) {
        size_t pos = parsing.size() - display.size();
        if (parsing[pos - 1] == L'&' && parsing.compare(pos, display.size(), display) == 0) {
            return true;
        }
    }
    return false;
}

std::wstring GetCurrentBrowserFolderPath(IShellBrowser* psb) {
    if (!psb) return {};
    IShellView* psv = nullptr;
    if (FAILED(psb->QueryActiveShellView(&psv)) || !psv) return {};
    std::wstring result;
    IFolderView* pfv = nullptr;
    if (SUCCEEDED(psv->QueryInterface(IID_PPV_ARGS(&pfv))) && pfv) {
        IPersistFolder2* ppf2 = nullptr;
        if (SUCCEEDED(pfv->GetFolder(IID_PPV_ARGS(&ppf2))) && ppf2) {
            PIDLIST_ABSOLUTE curPidl = nullptr;
            if (SUCCEEDED(ppf2->GetCurFolder(&curPidl)) && curPidl) {
                result = GetPidlName(curPidl, SIGDN_FILESYSPATH);
                ILFree(curPidl);
            }
            ppf2->Release();
        }
        pfv->Release();
    }
    psv->Release();
    return result;
}

HRESULT STDMETHODCALLTYPE HookedBrowseObject(
    IShellBrowser* pThis, PCUIDLIST_RELATIVE pidl, UINT wFlags) {
    const bool isAbsolute =
        pidl != nullptr &&
        (wFlags & (SBSP_RELATIVE | SBSP_PARENT | SBSP_NAVIGATEBACK | SBSP_NAVIGATEFORWARD)) == 0;
    if (!g_inHook && isAbsolute) {
        auto absPidl = reinterpret_cast<PCIDLIST_ABSOLUTE>(pidl);
        std::wstring url = GetPidlName(absPidl, SIGDN_URL);
        std::wstring parsing = GetPidlName(absPidl, SIGDN_DESKTOPABSOLUTEPARSING);
        std::wstring display = GetPidlName(absPidl, SIGDN_NORMALDISPLAY);

        Log(L"BrowseObject wFlags=0x%X display='%s' url='%s' parsing='%s'",
            wFlags, display.c_str(), url.c_str(), parsing.c_str());

        std::wstring scope, keyword;
        bool isSearch = false;

        const std::wstring* searchUri = nullptr;
        if (_wcsnicmp(url.c_str(), L"search-ms:", 10) == 0) {
            searchUri = &url;
        } else if (_wcsnicmp(parsing.c_str(), L"search-ms:", 10) == 0) {
            searchUri = &parsing;
        }

        if (searchUri) {
            isSearch = ParseSearchMsUri(*searchUri, scope, keyword);
        } else if (IsSearchFolderPidl(absPidl, url, parsing, display)) {
            keyword = Trim(display);
            if (keyword.empty()) {
                size_t amp = parsing.rfind(L'&');
                if (amp != std::wstring::npos && amp + 1 < parsing.size()) {
                    keyword = Trim(parsing.substr(amp + 1));
                }
            }
            if (!keyword.empty()) {
                scope = GetCurrentBrowserFolderPath(pThis);
                isSearch = true;
            }
        }

        if (isSearch && !keyword.empty() && IsEverythingRunning()) {
            g_inHook = true;
            PIDLIST_ABSOLUTE evPidl = CreateEverythingSearchAbsolutePidl(scope, keyword);
            g_inHook = false;
            if (evPidl) {
                Log(L"BrowseObject -> redirected to Everything! scope='%s', kw='%s'",
                    scope.c_str(), keyword.c_str());
                HRESULT hr = g_origBrowseObject(
                    pThis, reinterpret_cast<PCUIDLIST_RELATIVE>(evPidl), wFlags);
                ILFree(evPidl);
                return hr;
            }
        }
    }
    return g_origBrowseObject(pThis, pidl, wFlags);
}

// Obtain the *real* in-process IShellBrowser of a CabinetWClass window.
// (IShellWindows::Item hands out COM proxies for windows living in other explorer.exe
// processes, so hooking its vtable never intercepts the real navigation.)
// WM_USER+7 on a CabinetWClass/ShellTabWindowClass window returns an IShellBrowser* (no AddRef).
BOOL CALLBACK EnumBrowserChildren(HWND hwnd, LPARAM lp) {
    DWORD_PTR result = 0;
    wchar_t cls[64]{};
    GetClassNameW(hwnd, cls, _countof(cls));
    if (_wcsicmp(cls, L"ShellTabWindowClass") != 0) return TRUE;
    LRESULT ok = SendMessageTimeoutW(hwnd, WM_USER + 7, 0, 0, SMTO_ABORTIFHUNG | SMTO_BLOCK, 1000, &result);
    if (ok && result) {
        *reinterpret_cast<IShellBrowser**>(lp) = reinterpret_cast<IShellBrowser*>(result);
        return FALSE;
    }
    return TRUE;
}

BOOL CALLBACK EnumBrowserWindows(HWND hwnd, LPARAM lp) {
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid != GetCurrentProcessId()) return TRUE;
    wchar_t cls[64]{};
    GetClassNameW(hwnd, cls, _countof(cls));
    if (_wcsicmp(cls, L"CabinetWClass") != 0) return TRUE;
    DWORD_PTR result = 0;
    if (SendMessageTimeoutW(hwnd, WM_USER + 7, 0, 0, SMTO_ABORTIFHUNG | SMTO_BLOCK, 1000, &result) && result) {
        *reinterpret_cast<IShellBrowser**>(lp) = reinterpret_cast<IShellBrowser*>(result);
        return FALSE;
    }
    // Win10: the browser may answer on a child (ShellTabWindowClass)
    EnumChildWindows(hwnd, EnumBrowserChildren, lp);
    return *reinterpret_cast<IShellBrowser**>(lp) ? FALSE : TRUE;
}
bool TryHookShellBrowserVtable() {
    if (g_browseHooked.load()) return true;

    IShellBrowser* psb = nullptr;
    EnumWindows(EnumBrowserWindows, reinterpret_cast<LPARAM>(&psb));
    if (!psb) return false;

    {
        MEMORY_BASIC_INFORMATION mbi{};
        if (!VirtualQuery(psb, &mbi, sizeof(mbi)) || mbi.State != MEM_COMMIT) return false;
    }
    void** vtable = *reinterpret_cast<void***>(psb);
    void* pBrowseObj = vtable[11]; // IShellBrowser::BrowseObject
    if (!pBrowseObj || g_browseHooked.exchange(true)) return g_browseHooked.load();

    MH_STATUS st = MH_CreateHook(
        pBrowseObj, reinterpret_cast<LPVOID>(&HookedBrowseObject),
        reinterpret_cast<LPVOID*>(&g_origBrowseObject));
    if (st == MH_OK) st = MH_EnableHook(pBrowseObj);
    if (st == MH_OK) {
        HMODULE hm = nullptr;
        wchar_t modName[MAX_PATH]{};
        if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               reinterpret_cast<LPCWSTR>(pBrowseObj), &hm)) {
            GetModuleFileNameW(hm, modName, _countof(modName));
        }
        Log(L"Hooked REAL IShellBrowser::BrowseObject at %p (module %s)", pBrowseObj, modName);
        return true;
    }
    g_browseHooked = false;
    Log(L"Failed to hook IShellBrowser::BrowseObject (%d)", static_cast<int>(st));
    return false;
}
DWORD WINAPI ShellBrowserHookWatcher(LPVOID) {
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    Log(L"ShellBrowserHookWatcher started (waiting for an Explorer window to grab IShellBrowser vtable)...");
    while (!g_stopWatcher.load() && !g_browseHooked.load()) {
        if (TryHookShellBrowserVtable()) {
            break;
        }
        Sleep(500);
    }
    CoUninitialize();
    return 0;
}

} // namespace

bool InstallSearchHooks() {
    if (g_hooksInstalled.exchange(true)) {
        return true;
    }

    MH_STATUS st = MH_Initialize();
    if (st != MH_OK && st != MH_ERROR_ALREADY_INITIALIZED) {
        Log(L"InstallSearchHooks: MH_Initialize failed (%d)", static_cast<int>(st));
        g_hooksInstalled = false;
        return false;
    }

    if (MH_CreateHookApi(L"shell32.dll", "SHParseDisplayName",
                         reinterpret_cast<LPVOID>(&HookedSHParseDisplayName),
                         reinterpret_cast<LPVOID*>(&g_origSHParseDisplayName)) == MH_OK) {
        Log(L"Hooked shell32!SHParseDisplayName");
    }

    if (MH_CreateHookApi(L"windows.storage.dll", "SHParseDisplayName",
                         reinterpret_cast<LPVOID>(&HookedWS_SHParseDisplayName),
                         reinterpret_cast<LPVOID*>(&g_origWS_SHParseDisplayName)) == MH_OK) {
        Log(L"Hooked windows.storage!SHParseDisplayName");
    }

    if (MH_CreateHookApi(L"shell32.dll", "SHCreateItemFromParsingName",
                         reinterpret_cast<LPVOID>(&HookedSHCreateItemFromParsingName),
                         reinterpret_cast<LPVOID*>(&g_origSHCreateItemFromParsingName)) == MH_OK) {
        Log(L"Hooked shell32!SHCreateItemFromParsingName");
    }

    if (MH_CreateHookApi(L"windows.storage.dll", "SHCreateItemFromParsingName",
                         reinterpret_cast<LPVOID>(&HookedWS_SHCreateItemFromParsingName),
                         reinterpret_cast<LPVOID*>(&g_origWS_SHCreateItemFromParsingName)) == MH_OK) {
        Log(L"Hooked windows.storage!SHCreateItemFromParsingName");
    }

    if (MH_CreateHookApi(L"combase.dll", "CoCreateInstance",
                         reinterpret_cast<LPVOID>(&HookedCoCreateInstance),
                         reinterpret_cast<LPVOID*>(&g_origCoCreateInstance)) == MH_OK) {
        Log(L"Hooked combase!CoCreateInstance");
    }

    if (MH_CreateHookApi(L"shell32.dll", "SHCoCreateInstance",
                         reinterpret_cast<LPVOID>(&HookedSHCoCreateInstance),
                         reinterpret_cast<LPVOID*>(&g_origSHCoCreateInstance)) == MH_OK) {
        Log(L"Hooked shell32!SHCoCreateInstance");
    }

    if (MH_CreateHookApi(L"windows.storage.dll", "SHCoCreateInstanceWorker",
                         reinterpret_cast<LPVOID>(&HookedWS_SHCoCreateInstanceWorker),
                         reinterpret_cast<LPVOID*>(&g_origWS_SHCoCreateInstanceWorker)) == MH_OK) {
        Log(L"Hooked windows.storage!SHCoCreateInstanceWorker");
    }

    if (LoadLibraryW(L"SearchFolder.dll")) {
        if (MH_CreateHookApi(L"SearchFolder.dll", "DllGetClassObject",
                             reinterpret_cast<LPVOID>(&HookedSearchFolderDllGetClassObject),
                             reinterpret_cast<LPVOID*>(&g_origSearchFolderDllGetClassObject)) == MH_OK) {
            Log(L"Hooked SearchFolder!DllGetClassObject");
        }
    }

    MH_EnableHook(MH_ALL_HOOKS);

    g_stopWatcher = false;
    HANDLE hWatcher = CreateThread(nullptr, 0, ShellBrowserHookWatcher, nullptr, 0, nullptr);
    if (hWatcher) CloseHandle(hWatcher);

    Log(L"InstallSearchHooks complete.");
    return true;
}

void UninstallSearchHooks() {
    g_stopWatcher = true;
    if (!g_hooksInstalled.exchange(false)) {
        return;
    }
    MH_DisableHook(MH_ALL_HOOKS);
    MH_Uninitialize();
    g_browseHooked = false;
    Log(L"UninstallSearchHooks complete.");
}

} // namespace ees
