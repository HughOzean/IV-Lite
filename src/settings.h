#pragma once

#include <windows.h>
#include <functional>

namespace iv {

struct Settings {
    unsigned intervalSeconds = 3;
    unsigned theme = 0; // 0 follows Windows, 1 light, 2 dark.
    bool fullscreenSlideshow = false;
    bool followFolderSort = true;
};

using UpdateCheck = std::function<void(HWND)>;

bool showSettings(HWND owner, Settings& values, const UpdateCheck& onCheck = {});
// Call on the UI thread with the settings HWND supplied to onCheck.
void setUpdateStatus(HWND dialog, const wchar_t* message, bool checking);

} // namespace iv
