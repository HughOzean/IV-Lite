#include "updater.h"

#include <array>
#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <string>

namespace {
using iv::update_detail::Release;
using iv::update_detail::isNewer;
using iv::update_detail::parseManifest;

void expect(bool condition, const char* why) {
    if (!condition) throw std::runtime_error(why);
}

template<class Function>
void rejects(Function test, const char* why) {
    try { test(); } catch (...) { return; }
    throw std::runtime_error(why);
}

std::string replaced(std::string json, const std::string& from, const std::string& to) {
    const auto pos = json.find(from);
    expect(pos != json.npos, "invalid test case");
    json.replace(pos, from.size(), to);
    return json;
}

constexpr char manifest[] = R"json({
  "assets": [{"size":3, "digest":"sha256:ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad",
              "name":"IV-Lite.exe", "state":"uploaded",
              "browser_download_url":"https://github.com/HughOzean/IV-Lite/releases/download/v1.10.0/IV-Lite.exe"}],
  "tag_name":"v1.10.0", "draft":false, "prerelease":false,
  "html_url":"https://github.com/HughOzean/IV-Lite/releases/tag/v1.10.0",
  "body":"Embedded JSON-like text is not a field: \"prerelease\":true"
})json";

void unitTests() {
    std::cout << "Comparing stable version numbers" << std::endl;
    expect(isNewer(L"2.0.0", L"1.99.99") && isNewer(L"1.10.0", L"1.9.99"), "version ordering");
    expect(!isNewer(L"1.0.0", L"1.0.1") && !isNewer(L"1.0.0", L"1.0.0"), "downgrade or equal");
    for (const auto* version : {L"1.0", L"01.0.0", L"1.2.3-beta", L"1.2.3.4", L"1.2.+1", L"1.2.4294967296"})
        rejects([&] { isNewer(version, L"0.0.0"); }, "invalid version accepted");

    std::cout << "Validating UTF-8 release metadata" << std::endl;
    auto asset = parseManifest(manifest, L"1.9.0");
    expect(asset && asset->version == L"1.10.0" && asset->size == 3, "valid stable manifest");
    expect(!parseManifest(manifest, L"1.10.0") && !parseManifest(manifest, L"9.0.0"), "non-upgrade offered");
    for (const auto& edit : std::initializer_list<std::pair<std::string, std::string>>{
            {"\"draft\":false", "\"draft\":true"}, {"\"prerelease\":false", "\"prerelease\":true"},
            {"\"size\":3", "\"size\":68000000"}, {"\"size\":3", "\"size\":1.2"},
            {"sha256:ba78", "sha256:ga78"}, {"\"state\":\"uploaded\"", "\"state\":\"new\""},
            {"https://github.com/HughOzean/IV-Lite/releases/download/", "https://example.org/download/"},
            {"https://github.com/HughOzean/IV-Lite/releases/tag/", "https://github.com/other/IV-Lite/releases/tag/"},
            {"\"name\":\"IV-Lite.exe\"", "\"name\":\"other.exe\""}}) {
        const auto invalid = replaced(manifest, edit.first, edit.second);
        rejects([&] { parseManifest(invalid, L"0.0.0"); }, "invalid release accepted");
    }
    rejects([] { parseManifest("{}", L"0.0.0"); }, "empty manifest accepted");
    rejects([] { parseManifest("{", L"0.0.0"); }, "broken JSON accepted");

    std::cout << "Verifying a known SHA-256 digest on disk" << std::endl;
    // The kernel removes this scratch file when its last handle closes.
    wchar_t folder[MAX_PATH]{}, path[MAX_PATH]{};
    expect(GetTempPathW(MAX_PATH, folder) > 0 && GetTempFileNameW(folder, L"ivu", 0, path), "temp path");
    HANDLE file = CreateFileW(path, GENERIC_READ | GENERIC_WRITE | DELETE, 0, nullptr,
                              OPEN_EXISTING, FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
    expect(file != INVALID_HANDLE_VALUE, "temp file");
    struct Close { HANDLE handle; ~Close() { CloseHandle(handle); } } close{file};
    DWORD wrote{};
    expect(WriteFile(file, "abc", 3, &wrote, nullptr) && wrote == 3, "write digest fixture");
    expect(iv::update_detail::verifyFile(file, *asset), "known SHA-256 vector");
    Release bad = *asset;
    bad.digest[0] = L'0';
    expect(!iv::update_detail::verifyFile(file, bad), "bad hash accepted");
    bad = *asset; ++bad.size;
    expect(!iv::update_detail::verifyFile(file, bad), "truncation accepted");
    std::cout << "Stable versions, manifest validation, size and SHA-256 verified.\n";
}

iv::UpdateSnapshot waitFor(iv::Updater& updater, iv::UpdateStatus target, DWORD timeout) {
    const auto deadline = GetTickCount64() + timeout;
    for (;;) {
        const auto snapshot = updater.snapshot();
        if (snapshot.status == iv::UpdateStatus::failed) {
            std::wcerr << L"Update error: " << snapshot.error << L"\n";
            throw std::runtime_error("public update check failed");
        }
        if (snapshot.status == target) return snapshot;
        auto now = GetTickCount64();
        expect(now < deadline, "updater timed out");
        MsgWaitForMultipleObjectsEx(0, nullptr, static_cast<DWORD>(deadline - now), QS_ALLINPUT, MWMO_INPUTAVAILABLE);
        MSG msg{};
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) DispatchMessageW(&msg);
    }
}

void liveTest() {
    HWND sink = CreateWindowExW(0, L"STATIC", L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, nullptr, nullptr);
    expect(sink != nullptr, "test notification window");
    iv::Updater updater;
    updater.attach(sink, WM_APP + 1);
    expect(!updater.download() && !updater.launch(), "installer available before check");
    std::cout << "Checking the public GitHub Releases API" << std::endl;
    expect(updater.check(), "check failed to start");
    const auto release = waitFor(updater, iv::UpdateStatus::available, 45000);
    expect(!updater.launch(), "installer available before download consent");
    std::wcout << L"Downloading v" << release.version << L" (" << release.size << L" bytes)" << std::endl;
    expect(updater.download(), "download failed to start");
    const auto ready = waitFor(updater, iv::UpdateStatus::ready, 200000);
    expect(ready.version == release.version && ready.size == release.size && ready.size > 0, "release changed");
    std::cout << "Discarding the verified installer" << std::endl;
    updater.stop(); // Discards the verified package without launching it.
    expect(!updater.check() && !updater.launch(), "updater accepted work after close");
    DestroyWindow(sink);
    std::wcout << L"Public stable release v" << ready.version << L" verified (" << ready.size
               << L" bytes); installer discarded without execution.\n";
}
} // namespace

int wmain(int argc, wchar_t** argv) {
    try {
        if (argc == 2 && std::wstring(argv[1]) == L"--live") liveTest();
        else unitTests();
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
    } catch (...) { std::cerr << "Unexpected updater error.\n"; }
    return 1;
}
