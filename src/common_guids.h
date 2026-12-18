#pragma once

#include <windows.h>

namespace ees {

// {E5E7A1B2-4F90-4C6D-9B21-8A4C6F1E2D30}
inline constexpr GUID CLSID_EverythingSearchFolder = {
    0xe5e7a1b2, 0x4f90, 0x4c6d, { 0x9b, 0x21, 0x8a, 0x4c, 0x6f, 0x1e, 0x2d, 0x30 }
};

inline constexpr wchar_t kClsidString[] = L"{E5E7A1B2-4F90-4C6D-9B21-8A4C6F1E2D30}";

// {E5E7A1B2-4F90-4C6D-9B21-8A4C6F1E2D31} — Explorer BHO for native auto-loading into explorer.exe
inline constexpr GUID CLSID_EverythingSearchBho = {
    0xe5e7a1b2, 0x4f90, 0x4c6d, { 0x9b, 0x21, 0x8a, 0x4c, 0x6f, 0x1e, 0x2d, 0x31 }
};

inline constexpr wchar_t kBhoClsidString[] = L"{E5E7A1B2-4F90-4C6D-9B21-8A4C6F1E2D31}";

// Global DLL module handle and COM lock count (defined in dllmain.cpp)
extern HINSTANCE g_hInstance;
extern LONG g_comRefCount;

inline void DllAddRef() { InterlockedIncrement(&g_comRefCount); }
inline void DllRelease() { InterlockedDecrement(&g_comRefCount); }

} // namespace ees
