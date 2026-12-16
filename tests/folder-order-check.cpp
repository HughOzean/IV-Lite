#include "explorer-view.h"
#include "folder-order.h"
#include <algorithm>
#include <iostream>

int main() {
    const std::vector<std::wstring> names{L"1.png", L"2.jpg", L"10.webp", L"图像.avif"};
    const auto count = names.size();
    std::vector<size_t> permutation{0, 1, 2, 3};
    do {
        std::vector<std::wstring> view{L"subfolder"};
        for (auto index : permutation) view.push_back(names[index]);
        view.insert(view.begin() + 2, L"notes.txt");
        view.push_back(view[1]);
        std::wstring paths;
        for (const auto& name : view) {
            paths += L"C:\\sample album\\" + name;
            paths.push_back(L'\0');
        }
        const auto current = [] { return true; };
        if (!iv::viewFileNames(paths, current).empty()) return 5; // Missing final NUL.
        paths.push_back(L'\0');
        if (!iv::viewFileNames(paths, [] { return false; }).empty()) return 6;
        const auto parsed = iv::viewFileNames(paths, current);
        if (parsed != view) return 7;
        iv::FolderOrder order(names, parsed);
        for (int i = 0; i < 4; ++i) {
            for (int steps = -10; steps <= 10; ++steps) {
                const auto expected = permutation[(i + steps + 12) % 4];
                if (order.adjacent(permutation[i], steps, count) != expected) return 1;
            }
        }
        if (order.adjacent(count, 1, count) != permutation.front() ||
            order.adjacent(count, -1, count) != permutation.back()) return 2;
    } while (std::next_permutation(permutation.begin(), permutation.end()));

    iv::FolderOrder partial(names, {names[2], names[0]});
    if (partial.adjacent(2, 1, count) != 0 || partial.adjacent(0, 1, count) != 1 ||
        partial.adjacent(1, 1, count) != 3 || partial.adjacent(3, 1, count) != 2) return 3;
    for (const auto& order : {iv::FolderOrder{}, iv::FolderOrder(names, {}),
                              iv::FolderOrder(names, {L"unrelated.jpg"})}) {
        if (order.adjacent(0, -1, count) != 3 || order.adjacent(3, 1, count) != 0 ||
            order.adjacent(1, 1, count) != 2) return 4;
    }
    std::cout << "All 24 folder orders, wrapping, repeated steps and fallback passed.\n";
}
