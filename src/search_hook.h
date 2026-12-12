#pragma once

namespace ees {

// Install MinHook hooks inside explorer.exe to intercept Explorer search box queries.
// Safe to call multiple times (idempotent).
bool InstallSearchHooks();

// Returns true if search hooks are currently active in this process.
bool AreSearchHooksInstalled();

// Remove all installed hooks cleanly.
void UninstallSearchHooks();

} // namespace ees
