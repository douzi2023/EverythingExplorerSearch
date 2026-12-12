#pragma once

namespace ees {

// Install MinHook hooks inside explorer.exe to intercept Explorer search box queries.
// Safe to call multiple times (idempotent).
bool InstallSearchHooks();

// Remove all installed hooks cleanly.
void UninstallSearchHooks();

} // namespace ees
