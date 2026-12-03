#pragma once

#include <windows.h>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>

namespace iv {
enum class UpdateStatus { idle, checking, current, available, downloading, ready, failed };

struct UpdateSnapshot {
    UpdateStatus status{UpdateStatus::idle};
    std::wstring version;
    std::wstring error;
    uint64_t size{};
};

// UI-thread controller. The notification message carries no pointer or other payload.
class Updater {
public:
    Updater();
    ~Updater();
    Updater(const Updater&) = delete;
    Updater& operator=(const Updater&) = delete;
    void attach(HWND window, UINT message);
    bool check();
    bool download(); // Call only after the user chooses to update.
    UpdateSnapshot snapshot() const;
    bool launch();   // A true result tells the viewer to close normally.
    void stop();
private:
    struct State;
    std::shared_ptr<State> state_;
};

namespace update_detail {
struct Release {
    std::wstring version;
    std::wstring url;
    std::wstring digest;
    uint64_t size{};
};
bool isNewer(const std::wstring& candidate, const std::wstring& installed);
std::optional<Release> parseManifest(const std::wstring& json, const std::wstring& installed);
bool verifyFile(HANDLE file, const Release& release);
}
}
