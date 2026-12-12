#pragma once

#include <windows.h>
#include <cstdio>
#include <cstdarg>
#include <mutex>
#include <string>

namespace ees {

inline void Log(const wchar_t* fmt, ...) {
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

    static std::wstring logPath = []() {
        wchar_t tempDir[MAX_PATH]{};
        GetTempPathW(MAX_PATH, tempDir);
        return std::wstring(tempDir) + L"EverythingExplorerSearch.log";
    }();

    HANDLE hFile = CreateFileW(
        logPath.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
        nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hFile != INVALID_HANDLE_VALUE) {
        int utf8Len = WideCharToMultiByte(CP_UTF8, 0, line, -1, nullptr, 0, nullptr, nullptr);
        if (utf8Len > 1) {
            std::string utf8(static_cast<size_t>(utf8Len - 1), '\0');
            WideCharToMultiByte(CP_UTF8, 0, line, -1, utf8.data(), utf8Len, nullptr, nullptr);
            DWORD written = 0;
            WriteFile(hFile, utf8.data(), static_cast<DWORD>(utf8.size()), &written, nullptr);
        }
        CloseHandle(hFile);
    }
}

} // namespace ees
