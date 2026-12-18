#pragma once

#include <windows.h>
#include <unknwn.h>

namespace ees {

// Install MinHook hooks inside explorer.exe to intercept Explorer search box queries.
// Safe to call multiple times (idempotent).
bool InstallSearchHooks();

// Returns true if search hooks are currently active in this process.
bool AreSearchHooksInstalled();

// Remove all installed hooks cleanly.
void UninstallSearchHooks();

// Called on the Explorer UI thread when CEverythingSearchFolder creates a DefView,
// ensuring the owning CabinetWClass window is hooked for live search box monitoring.
void NotifySearchViewCreated(HWND hwndOwner);

// Called on the Explorer UI thread by the Explorer BHO (IObjectWithSite::SetSite)
// to immediately hook IShellBrowser::BrowseObject and subclass the CabinetWClass window.
void HookShellBrowserFromSite(IUnknown* pUnkSite);

} // namespace ees
