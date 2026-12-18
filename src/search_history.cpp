#include "search_history.h"
#include "log.h"

#include <windows.h>
#include <algorithm>
#include <cstdint>
#include <mutex>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

namespace ees {

namespace {

constexpr wchar_t kWordWheelQueryKey[] =
    L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\WordWheelQuery";
constexpr uint32_t kMruTerminator = 0xFFFFFFFFu;
constexpr size_t kDefaultMaxHistory = 50;

std::mutex g_historyMtx;

std::wstring TrimHistoryKeyword(const std::wstring& s) {
    size_t start = s.find_first_not_of(L" \t\r\n");
    if (start == std::wstring::npos) return {};
    size_t end = s.find_last_not_of(L" \t\r\n");
    return s.substr(start, end - start + 1);
}

// Returns false on a real read failure (caller must NOT overwrite the stored list).
// A missing value is a success with an empty list.
bool ReadMruListEx(HKEY hKey, std::vector<uint32_t>& ids) {
    ids.clear();
    std::vector<uint32_t> raw;
    bool got = false;
    for (int attempt = 0; attempt < 8 && !got; ++attempt) {
        DWORD type = 0;
        DWORD cbData = 0;
        LSTATUS st = RegQueryValueExW(hKey, L"MRUListEx", nullptr, &type, nullptr, &cbData);
        if (st == ERROR_FILE_NOT_FOUND) return true;
        if (st != ERROR_SUCCESS) return false;
        if (type != REG_BINARY) return false;
        if (cbData < sizeof(uint32_t)) return true;

        cbData += sizeof(uint32_t); // slack in case it grows between calls
        raw.assign((cbData + sizeof(uint32_t) - 1) / sizeof(uint32_t), kMruTerminator);
        DWORD cb2 = static_cast<DWORD>(raw.size() * sizeof(uint32_t));
        st = RegQueryValueExW(hKey, L"MRUListEx", nullptr, &type,
                              reinterpret_cast<BYTE*>(raw.data()), &cb2);
        if (st == ERROR_MORE_DATA) continue;
        if (st != ERROR_SUCCESS) return false;
        raw.resize(cb2 / sizeof(uint32_t));
        got = true;
    }
    if (!got) return false;

    std::set<uint32_t> seen;
    for (uint32_t id : raw) {
        if (id == kMruTerminator) break;
        if (seen.insert(id).second) {
            ids.push_back(id);
        }
    }
    return true;
}

struct CrossProcessLock {
    HANDLE h = nullptr;
    bool acquired = false;
    CrossProcessLock() {
        h = CreateMutexW(nullptr, FALSE, L"Local\\EES_WordWheelQuery_Lock");
        if (h) {
            DWORD rc = WaitForSingleObject(h, 2000);
            acquired = (rc == WAIT_OBJECT_0 || rc == WAIT_ABANDONED);
        }
    }
    ~CrossProcessLock() {
        if (h) {
            if (acquired) ReleaseMutex(h);
            CloseHandle(h);
        }
    }
    bool isAcquired() const { return acquired; }
};

bool WriteMruListEx(HKEY hKey, const std::vector<uint32_t>& ids) {
    std::vector<uint32_t> raw = ids;
    raw.push_back(kMruTerminator);
    LSTATUS st = RegSetValueExW(
        hKey, L"MRUListEx", 0, REG_BINARY,
        reinterpret_cast<const BYTE*>(raw.data()),
        static_cast<DWORD>(raw.size() * sizeof(uint32_t)));
    return st == ERROR_SUCCESS;
}

std::wstring ReadSlotString(HKEY hKey, uint32_t id) {
    std::wstring name = std::to_wstring(id);
    for (int attempt = 0; attempt < 8; ++attempt) {
        DWORD type = 0;
        DWORD cbData = 0;
        LSTATUS st = RegQueryValueExW(hKey, name.c_str(), nullptr, &type, nullptr, &cbData);
        if (st != ERROR_SUCCESS || type != REG_BINARY || cbData < sizeof(wchar_t)) {
            return {};
        }

        std::vector<wchar_t> buf(cbData / sizeof(wchar_t) + 2, L'\0');
        DWORD cb2 = static_cast<DWORD>(buf.size() * sizeof(wchar_t));
        st = RegQueryValueExW(
            hKey, name.c_str(), nullptr, &type,
            reinterpret_cast<BYTE*>(buf.data()), &cb2);
        if (st == ERROR_MORE_DATA) {
            continue;
        }
        if (st != ERROR_SUCCESS || type != REG_BINARY) {
            return {};
        }

        // Stop at first null terminator
        size_t len = wcsnlen(buf.data(), cb2 / sizeof(wchar_t));
        return std::wstring(buf.data(), len);
    }
    return {};
}

bool WriteSlotString(HKEY hKey, uint32_t id, const std::wstring& text) {
    std::wstring name = std::to_wstring(id);
    const DWORD cbData = static_cast<DWORD>((text.size() + 1) * sizeof(wchar_t));
    LSTATUS st = RegSetValueExW(
        hKey, name.c_str(), 0, REG_BINARY,
        reinterpret_cast<const BYTE*>(text.c_str()), cbData);
    return st == ERROR_SUCCESS;
}

} // namespace

bool RecordSearchHistory(const std::wstring& keyword) {
    std::wstring clean = TrimHistoryKeyword(keyword);
    if (clean.empty()) return false;

    std::lock_guard<std::mutex> lock(g_historyMtx);
    CrossProcessLock xlock;
    if (!xlock.isAcquired()) {
        Log(L"RecordSearchHistory: failed to acquire cross-process lock; skipping write");
        return false;
    }

    HKEY hKey = nullptr;
    LSTATUS st = RegCreateKeyExW(
        HKEY_CURRENT_USER, kWordWheelQueryKey, 0, nullptr, 0,
        KEY_READ | KEY_WRITE, nullptr, &hKey, nullptr);
    if (st != ERROR_SUCCESS || !hKey) {
        Log(L"RecordSearchHistory: RegCreateKeyExW failed (%ld)", st);
        return false;
    }

    std::vector<uint32_t> mru;
    if (!ReadMruListEx(hKey, mru)) {
        Log(L"RecordSearchHistory: failed to read MRUListEx; aborting to avoid wiping history");
        RegCloseKey(hKey);
        return false;
    }

    // Find if the keyword already exists (case-insensitive)
    uint32_t targetId = kMruTerminator;
    for (auto it = mru.begin(); it != mru.end(); ++it) {
        std::wstring existing = ReadSlotString(hKey, *it);
        if (!existing.empty() && _wcsicmp(existing.c_str(), clean.c_str()) == 0) {
            targetId = *it;
            mru.erase(it);
            break;
        }
    }

    if (targetId == kMruTerminator) {
        const size_t cap = std::max(kDefaultMaxHistory, mru.size());
        if (mru.size() >= cap && !mru.empty()) {
            // Reuse oldest slot when at capacity
            targetId = mru.back();
            mru.pop_back();
        } else {
            // Pick smallest unused slot ID
            std::set<uint32_t> used(mru.begin(), mru.end());
            uint32_t candidate = 0;
            while (used.count(candidate) != 0) {
                ++candidate;
            }
            targetId = candidate;
        }
    }

    bool ok = WriteSlotString(hKey, targetId, clean);
    if (ok) {
        mru.insert(mru.begin(), targetId);
        ok = WriteMruListEx(hKey, mru);
    }

    RegCloseKey(hKey);
    return ok;
}

std::vector<std::wstring> GetSearchHistory(size_t maxCount) {
    std::lock_guard<std::mutex> lock(g_historyMtx);
    CrossProcessLock xlock;
    std::vector<std::wstring> out;

    HKEY hKey = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kWordWheelQueryKey, 0, KEY_READ, &hKey) != ERROR_SUCCESS || !hKey) {
        return out;
    }

    std::vector<uint32_t> mru;
    ReadMruListEx(hKey, mru);
    for (uint32_t id : mru) {
        if (out.size() >= maxCount) break;
        std::wstring text = ReadSlotString(hKey, id);
        if (!text.empty()) {
            out.push_back(std::move(text));
        }
    }

    RegCloseKey(hKey);
    return out;
}

} // namespace ees
