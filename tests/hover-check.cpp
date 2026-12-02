#include "toolbar-hover.h"
#include <iostream>

// Deliver input on the actual HWND thread, so mouse-leave posted by the runner's
// desktop cannot interleave between our simulated mouse moves and observations.
int main() {
    INITCOMMONCONTROLSEX controls{sizeof(controls), ICC_STANDARD_CLASSES};
    InitCommonControlsEx(&controls);
    HWND parent = CreateWindowExW(0, L"STATIC", L"", WS_POPUP, 0, 0, 100, 50,
                                  nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    HWND child = CreateWindowExW(0, L"BUTTON", L"Next", WS_CHILD | WS_VISIBLE | BS_OWNERDRAW,
                                 0, 0, 40, 40, parent, nullptr, GetModuleHandleW(nullptr), nullptr);
    HWND hovered{};
    if (!parent || !child || !SetWindowSubclass(child, iv::toolbarHover, 1, reinterpret_cast<DWORD_PTR>(&hovered))) return 1;
    ShowWindow(parent, SW_SHOWNOACTIVATE);
    ValidateRect(child, nullptr);
    SendMessageW(child, WM_MOUSEMOVE, 0, MAKELPARAM(10, 10));
    if (hovered != child || !GetUpdateRect(child, nullptr, FALSE)) return 2;
    ValidateRect(child, nullptr);
    for (int i = 0; i < 40; ++i) {
        SendMessageW(child, WM_MOUSEMOVE, 0, MAKELPARAM(10 + i % 20, 10));
        if (hovered != child || GetUpdateRect(child, nullptr, FALSE)) return 3;
    }
    SendMessageW(child, WM_MOUSELEAVE, 0, 0);
    if (hovered || !GetUpdateRect(child, nullptr, FALSE)) return 4;
    DestroyWindow(parent);
    std::cout << "Toolbar repainted on entry and exit, with zero invalidations over 40 in-button moves.\n";
}
