#pragma once

#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace iv {

// Called on the scanner thread. An unavailable view leaves natural order intact.
std::vector<std::wstring> explorerView(const std::wstring& directory, const std::function<bool()>& current);

// The Unicode CF_HDROP payload is a sequence of NUL-terminated full paths,
// followed by one more NUL. Discard an incomplete snapshot.
inline std::vector<std::wstring> viewFileNames(std::wstring_view paths, const std::function<bool()>& current) {
    std::vector<std::wstring> names;
    while (!paths.empty() && current()) {
        const auto end = paths.find(L'\0');
        if (end == std::wstring_view::npos) return {};
        if (!end) return names;
        const auto path = paths.substr(0, end);
        names.emplace_back(path.substr(path.find_last_of(L"\\/") + 1));
        paths.remove_prefix(end + 1);
    }
    return {};
}

} // namespace iv
