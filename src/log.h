#pragma once

#include <windows.h>
#include <cstdio>
#include <cstdarg>
#include <mutex>
#include <string>

namespace ees {

inline bool IsLoggingEnabled() {
#ifdef _DEBUG
    return true;
#else
    static bool enabled = []() {
        wchar_t val[16]{};
        DWORD n = GetEnvironmentVariableW(L"EES_DEBUG_LOG", val, _countof(val));
        return n > 0 && n < _countof(val) && (val[0] == L'1' || val[0] == L'y' || val[0] == L'Y');
    }();
    return enabled;
#endif
}

inline void Log(const wchar_t* fmt, ...) {
    if (!IsLoggingEnabled()) {
        return;
    }

    static std::mutex mtx;
    std::lock_guard<std::mutex> lock(mtx);

    wchar_t buf[2048];
    va_list args;
    va_start(args, fmt);
    _vsnwprintf_s(buf, _countof(buf), _TRUNCATE, fmt, args);
    va_end(args);

    SYSTEMTIME st{};
    GetLocalTime(&st);

    wchar_t line[2300];
    _snwprintf_s(
        line, _countof(line), _TRUNCATE,
        L"[%02u:%02u:%02u.%03u][PID:%lu][TID:%lu] %s\r\n",
        st.wHour, st.wMinute, st.wSecond, st.wMilliseconds,
        GetCurrentProcessId(), GetCurrentThreadId(), buf);

    OutputDebugStringW(line);

    static std::wstring logPath = []() -> std::wstring {
        wchar_t tempDir[MAX_PATH]{};
        DWORD len = GetTempPathW(MAX_PATH, tempDir);
        if (len == 0 || len >= MAX_PATH) {
            return {};
        }
        return std::wstring(tempDir, len) + L"EverythingExplorerSearch.log";
    }();
    if (logPath.empty()) {
        return;
    }

    // EES-013 / EES-R09: open with FILE_APPEND_DATA (without FILE_WRITE_DATA) so Windows
    // guarantees atomic cross-process append, and use FILE_FLAG_OPEN_REPARSE_POINT to reject symlinks.
    auto openLogForAppend = [&]() -> HANDLE {
        return CreateFileW(
            logPath.c_str(),
            FILE_APPEND_DATA | FILE_READ_ATTRIBUTES,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
            nullptr,
            OPEN_ALWAYS,
            FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT,
            nullptr);
    };

    HANDLE hFile = openLogForAppend();
    if (hFile != INVALID_HANDLE_VALUE) {
        BY_HANDLE_FILE_INFORMATION fi{};
        bool safeFile = GetFileInformationByHandle(hFile, &fi) &&
                        (fi.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) == 0 &&
                        (fi.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0;
        if (safeFile) {
            // Rotate via cross-process mutex + atomic rename when log exceeds 2 MB
            constexpr LONGLONG kMaxLogBytes = 2LL * 1024 * 1024;
            LARGE_INTEGER fileSize{};
            if (GetFileSizeEx(hFile, &fileSize) && fileSize.QuadPart >= kMaxLogBytes) {
                HANDLE hRotMtx = CreateMutexW(nullptr, FALSE, L"Local\\EES_LogRotate_Lock");
                if (hRotMtx) {
                    DWORD rc = WaitForSingleObject(hRotMtx, 200);
                    if (rc == WAIT_OBJECT_0 || rc == WAIT_ABANDONED) {
                        CloseHandle(hFile);
                        hFile = INVALID_HANDLE_VALUE;

                        // EES-R14: double-check file size under the mutex so a second process does not
                        // overwrite the freshly rotated .1 backup with a tiny new log file.
                        WIN32_FILE_ATTRIBUTE_DATA curAttr{};
                        bool stillNeedsRotate = false;
                        if (GetFileAttributesExW(logPath.c_str(), GetFileExInfoStandard, &curAttr) &&
                            (curAttr.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)) == 0) {
                            LONGLONG curSize = (static_cast<LONGLONG>(curAttr.nFileSizeHigh) << 32) |
                                               static_cast<LONGLONG>(curAttr.nFileSizeLow);
                            stillNeedsRotate = (curSize >= kMaxLogBytes);
                        }

                        if (stillNeedsRotate) {
                            std::wstring backupPath = logPath + L".1";
                            DWORD backupAttr = GetFileAttributesW(backupPath.c_str());
                            bool backupSafe = (backupAttr == INVALID_FILE_ATTRIBUTES) ||
                                              ((backupAttr & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)) == 0);
                            if (backupSafe) {
                                MoveFileExW(logPath.c_str(), backupPath.c_str(), MOVEFILE_REPLACE_EXISTING);
                            }
                        }
                        ReleaseMutex(hRotMtx);
                        hFile = openLogForAppend();
                        if (hFile != INVALID_HANDLE_VALUE) {
                            safeFile = GetFileInformationByHandle(hFile, &fi) &&
                                       (fi.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) == 0 &&
                                       (fi.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0;
                        } else {
                            safeFile = false;
                        }
                    }
                    CloseHandle(hRotMtx);
                }
            }
            if (safeFile && hFile != INVALID_HANDLE_VALUE) {
                int utf8Len = WideCharToMultiByte(CP_UTF8, 0, line, -1, nullptr, 0, nullptr, nullptr);
                if (utf8Len > 1) {
                    std::string utf8(static_cast<size_t>(utf8Len - 1), '\0');
                    WideCharToMultiByte(CP_UTF8, 0, line, -1, utf8.data(), utf8Len, nullptr, nullptr);
                    DWORD written = 0;
                    WriteFile(hFile, utf8.data(), static_cast<DWORD>(utf8.size()), &written, nullptr);
                }
            }
        }
        if (hFile != INVALID_HANDLE_VALUE) {
            CloseHandle(hFile);
        }
    }
}

} // namespace ees
