#pragma once

#include <windows.h>

namespace iv {

struct Settings {
    unsigned intervalSeconds = 3;
    unsigned theme = 0; // 0 follows Windows, 1 light, 2 dark.
    bool fullscreenSlideshow = false;
};

bool showSettings(HWND owner, Settings& values);

} // namespace iv
