#pragma once
#include <windows.h>
#include <commctrl.h>
#include <utility>

namespace iv {
inline LRESULT CALLBACK toolbarHover(HWND child, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR, DWORD_PTR data) {
    auto& hovered = *reinterpret_cast<HWND*>(data);
    if (msg == WM_ERASEBKGND) return 1;
    if (msg == WM_MOUSEMOVE && hovered != child) {
        auto previous = std::exchange(hovered, child);
        if (previous) InvalidateRect(previous, nullptr, FALSE);
        TRACKMOUSEEVENT track{sizeof(track), TME_LEAVE, child, 0};
        TrackMouseEvent(&track);
        InvalidateRect(child, nullptr, FALSE);
    } else if (msg == WM_MOUSELEAVE && hovered == child) {
        hovered = nullptr;
        InvalidateRect(child, nullptr, FALSE);
    }
    return DefSubclassProc(child, msg, wp, lp);
}
}
