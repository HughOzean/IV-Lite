#pragma once

#include <cstddef>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace iv {

// Keep the directory scan sorted by name for binary search. Only the optional
// Explorer view needs a mapping between name indices and browsing positions.
class FolderOrder {
    std::vector<size_t> indices, positions;
public:
    FolderOrder() = default;
    FolderOrder(const std::vector<std::wstring>& names, const std::vector<std::wstring>& view) {
        if (view.empty()) return;
        std::unordered_map<std::wstring_view, size_t> remaining;
        remaining.reserve(names.size());
        for (size_t i = 0; i < names.size(); ++i) remaining.emplace(names[i], i);

        indices.reserve(names.size());
        for (const auto& name : view) {
            auto it = remaining.find(name);
            if (it == remaining.end()) continue; // Other files, folders or duplicate entries.
            indices.push_back(it->second);
            remaining.erase(it);
        }
        if (indices.empty()) return;
        // Keep hidden or newly created images reachable, in natural order.
        for (size_t i = 0; i < names.size(); ++i)
            if (remaining.count(names[i])) indices.push_back(i);
        positions.resize(names.size());
        for (size_t i = 0; i < indices.size(); ++i) positions[indices[i]] = i;
    }

    // current == count means the open file was absent from the scan.
    size_t adjacent(size_t current, int steps, size_t count) const {
        if (!count) return 0;
        const auto n = static_cast<std::ptrdiff_t>(count);
        std::ptrdiff_t pos = steps > 0 ? -1 : 0;
        if (current < count) pos = static_cast<std::ptrdiff_t>(indices.empty() ? current : positions[current]);
        const auto next = static_cast<size_t>(((pos + steps) % n + n) % n);
        return indices.empty() ? next : indices[next];
    }
};

} // namespace iv
