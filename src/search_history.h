#pragma once

#include <string>
#include <vector>

namespace ees {

// Record a search keyword into Windows Explorer's native search box dropdown history
// (HKCU\Software\Microsoft\Windows\CurrentVersion\Explorer\WordWheelQuery).
// Deduplicates case-insensitively and moves the keyword to the top of MRUListEx.
bool RecordSearchHistory(const std::wstring& keyword);

// Read current Windows Explorer search box dropdown history in MRU order.
std::vector<std::wstring> GetSearchHistory(size_t maxCount = 50);

} // namespace ees
