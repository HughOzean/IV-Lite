#include "updater.h"
#include <winhttp.h>
#include <bcrypt.h>
#include <shlobj.h>
#include <roapi.h>
#include <winrt/Windows.Data.Json.h>
#include <winrt/Windows.Foundation.Collections.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cwchar>
#include <filesystem>
#include <limits>
#include <mutex>
#include <stdexcept>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#ifndef IV_LITE_VERSION
#error Define IV_LITE_VERSION from the CMake project version.
#endif
#define IV_WIDE_(s) L##s
#define IV_WIDE(s) IV_WIDE_(s)

namespace iv {
namespace {
using update_detail::Release;
namespace fs = std::filesystem;
constexpr wchar_t installedVersion[] = IV_WIDE(IV_LITE_VERSION);
constexpr wchar_t api[] = L"https://api.github.com/repos/HughOzean/IV-Lite/releases/latest";
constexpr wchar_t releasePage[] = L"https://github.com/HughOzean/IV-Lite/releases/";
constexpr uint64_t maxInstaller = 64ull * 1024 * 1024;
constexpr DWORD maxMetadata = 1024 * 1024;

struct Failure { std::wstring message; };
void need(bool ok, const wchar_t* message) { if (!ok) throw Failure{message}; }
void online(bool ok) { need(ok, L"无法连接更新服务器，请检查网络后重试。"); }

struct Handle {
    HANDLE h{};
    explicit Handle(HANDLE value = nullptr) : h(value) {}
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
    ~Handle() { close(); }
    void close() {
        if (h && h != INVALID_HANDLE_VALUE) CloseHandle(h);
        h = nullptr;
    }
};

std::array<unsigned, 3> numbers(const std::wstring& version) {
    constexpr auto invalid = L"发布版本号格式无效。";
    std::array<unsigned, 3> parts{};
    size_t pos{};
    for (size_t i = 0; i < parts.size(); ++i) {
        const size_t start = pos;
        while (pos < version.size() && version[pos] >= L'0' && version[pos] <= L'9') {
            const unsigned digit = version[pos++] - L'0';
            need(parts[i] <= (std::numeric_limits<unsigned>::max() - digit) / 10, invalid);
            parts[i] = parts[i] * 10 + digit;
        }
        need(pos > start && (pos - start == 1 || version[start] != L'0'), invalid);
        if (i + 1 < parts.size()) need(pos < version.size() && version[pos++] == L'.', invalid);
    }
    need(pos == version.size(), invalid);
    return parts;
}

std::wstring utf8(const std::string& text) {
    int length = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(), static_cast<int>(text.size()), nullptr, 0);
    need(length > 0, L"版本清单不是有效的 UTF-8 文本。");
    std::wstring wide(length, L'\0');
    need(MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(), static_cast<int>(text.size()), wide.data(), length) == length,
         L"读取版本清单失败。");
    return wide;
}

struct Internet {
    HINTERNET h{};
    explicit Internet(HINTERNET value) : h(value) { online(h != nullptr); }
    ~Internet() { if (h) WinHttpCloseHandle(h); }
    Internet(const Internet&) = delete;
    Internet& operator=(const Internet&) = delete;
};

struct AsyncIO {
    Handle done{CreateEventW(nullptr, FALSE, FALSE, nullptr)};
    Handle closed{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    DWORD error{}, count{};
};

void CALLBACK completed(HINTERNET, DWORD_PTR opaque, DWORD status, LPVOID info, DWORD length) {
    auto* io = reinterpret_cast<AsyncIO*>(opaque);
    if (!io) return;
    switch (status) {
    case WINHTTP_CALLBACK_STATUS_HANDLE_CLOSING:
        SetEvent(io->closed.h);
        return;
    case WINHTTP_CALLBACK_STATUS_REQUEST_ERROR:
        io->error = static_cast<WINHTTP_ASYNC_RESULT*>(info)->dwError;
        break;
    case WINHTTP_CALLBACK_STATUS_READ_COMPLETE:
        io->count = length;
        break;
    case WINHTTP_CALLBACK_STATUS_SENDREQUEST_COMPLETE:
    case WINHTTP_CALLBACK_STATUS_HEADERS_AVAILABLE:
        break;
    default:
        return;
    }
    SetEvent(io->done.h);
}

// Only this worker closes the request. It first waits for outstanding callbacks
// to release their pointer to AsyncIO, even on cancellation or a timeout.
class Request {
    AsyncIO io;
    Internet request;
    bool callbacks{};
    HANDLE cancel;
    ULONGLONG deadline;
public:
    Request(HINTERNET connection, const std::wstring& resource, HANDLE stop, ULONGLONG until)
        : request(WinHttpOpenRequest(connection, L"GET", resource.c_str(), nullptr, WINHTTP_NO_REFERER,
                                     WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE | WINHTTP_FLAG_ESCAPE_DISABLE)),
          cancel(stop), deadline(until) {
        online(io.done.h && io.closed.h);
        DWORD disabled = WINHTTP_DISABLE_REDIRECTS | WINHTTP_DISABLE_COOKIES;
        online(WinHttpSetOption(request.h, WINHTTP_OPTION_DISABLE_FEATURE, &disabled, sizeof(disabled)));
        DWORD_PTR context = reinterpret_cast<DWORD_PTR>(&io);
        online(WinHttpSetOption(request.h, WINHTTP_OPTION_CONTEXT_VALUE, &context, sizeof(context)));
        online(WinHttpSetStatusCallback(request.h, completed,
               WINHTTP_CALLBACK_FLAG_ALL_COMPLETIONS | WINHTTP_CALLBACK_FLAG_HANDLES, 0) != WINHTTP_INVALID_STATUS_CALLBACK);
        callbacks = true;
    }
    ~Request() {
        if (callbacks) {
            WinHttpCloseHandle(std::exchange(request.h, nullptr));
            WaitForSingleObject(io.closed.h, INFINITE);
        }
    }
    HINTERNET handle() const { return request.h; }
    void finish(BOOL started) {
        online(started || GetLastError() == ERROR_IO_PENDING);
        HANDLE events[]{cancel, io.done.h};
        auto now = GetTickCount64();
        need(now < deadline, L"更新请求超时，请重试。");
        auto wait = WaitForMultipleObjects(2, events, FALSE, static_cast<DWORD>(deadline - now));
        need(wait != WAIT_OBJECT_0, L"更新请求已取消。");
        need(wait != WAIT_TIMEOUT, L"更新请求超时，请重试。");
        online(wait == WAIT_OBJECT_0 + 1 && io.error == ERROR_SUCCESS);
    }
    void send() {
        finish(WinHttpSendRequest(request.h, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0,
                                  reinterpret_cast<DWORD_PTR>(&io)));
        finish(WinHttpReceiveResponse(request.h, nullptr));
    }
    DWORD read(void* bytes, DWORD capacity) {
        finish(WinHttpReadData(request.h, bytes, capacity, nullptr));
        return io.count;
    }
};

bool cdn(const std::wstring& url) {
    for (auto prefix : {L"https://release-assets.githubusercontent.com/github-production-release-asset",
                        L"https://objects.githubusercontent.com/github-production-release-asset"}) {
        if (url.compare(0, wcslen(prefix), prefix) == 0) return true;
    }
    return false;
}

template<class Sink>
void get(std::wstring url, bool metadata, HANDLE cancel, uint64_t limit, Sink sink) {
    Internet session(WinHttpOpen(L"IV-Lite/" IV_WIDE(IV_LITE_VERSION), WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                                  WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, WINHTTP_FLAG_ASYNC));
    online(WinHttpSetTimeouts(session.h, 5000, 8000, 8000, 15000));
    const ULONGLONG deadline = GetTickCount64() + (metadata ? 30000 : 180000);
    // The buffer must outlive the request's cancellation and final callback.
    std::array<unsigned char, 64 * 1024> bytes;
    for (unsigned hop = 0; hop <= 3; ++hop) {
        need(WaitForSingleObject(cancel, 0) == WAIT_TIMEOUT, L"更新请求已取消。");
        need(url.size() < 16384 && std::none_of(url.begin(), url.end(), [](wchar_t c) {
            return c <= 32 || c == L'\\' || c == L'#';
        }), L"更新链接无效。");
        const size_t slash = url.find(L'/', 8);
        need(url.compare(0, 8, L"https://") == 0 && slash != url.npos, L"更新链接无效。");
        auto host = url.substr(8, slash - 8);
        Internet connection(WinHttpConnect(session.h, host.c_str(), INTERNET_DEFAULT_HTTPS_PORT, 0));
        Request request(connection.h, url.substr(slash), cancel, deadline);
        if (metadata)
            online(WinHttpAddRequestHeaders(request.handle(), L"Accept: application/vnd.github+json\r\nX-GitHub-Api-Version: 2022-11-28",
                                             static_cast<DWORD>(-1), WINHTTP_ADDREQ_FLAG_ADD));
        request.send();
        DWORD status{}, size = sizeof(status);
        online(WinHttpQueryHeaders(request.handle(), WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                                   WINHTTP_HEADER_NAME_BY_INDEX, &status, &size, WINHTTP_NO_HEADER_INDEX));
        if (!metadata && (status == 301 || status == 302 || status == 303 || status == 307 || status == 308)) {
            wchar_t location[16384]{};
            DWORD length = sizeof(location);
            online(WinHttpQueryHeaders(request.handle(), WINHTTP_QUERY_LOCATION, WINHTTP_HEADER_NAME_BY_INDEX,
                                       location, &length, WINHTTP_NO_HEADER_INDEX));
            url = location;
            need(cdn(url), L"更新服务器重定向到了非官方地址。");
            continue;
        }
        if (status == 403 || status == 429) throw Failure{L"GitHub 暂时限制了更新请求，请稍后重试。"};
        need(status == 200, L"更新服务器未返回完整文件，请稍后重试。");
        uint64_t total{};
        while (DWORD count = request.read(bytes.data(), static_cast<DWORD>(bytes.size()))) {
            total += count;
            need(total <= limit, L"更新文件大小超出限制。");
            sink(bytes.data(), count);
        }
        return;
    }
    throw Failure{L"更新下载重定向次数过多。"};
}

fs::path cacheFolder() {
    PWSTR name{};
    need(SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, KF_FLAG_DEFAULT, nullptr, &name)), L"找不到当前用户的临时目录。");
    fs::path local(name);
    CoTaskMemFree(name);
    return local / L"Temp" / L"IV-Lite-Updates";
}

void cleanOldPackages() {
    // If Setup has already been launched, the viewer exits while the installer
    // still holds the executable. A later check can remove that completed file.
    std::error_code ec;
    const auto cutoff = fs::file_time_type::clock::now() - std::chrono::hours(24);
    for (fs::directory_iterator it(cacheFolder(), ec), end; !ec && it != end; it.increment(ec)) {
        auto name = it->path().filename().wstring();
        if (name.size() != 57 || name.compare(0, 16, L"IV-Lite-update-{") != 0 ||
            name.compare(name.size() - 5, 5, L"}.exe") != 0) continue;
        if (it->is_regular_file(ec) && !ec && it->last_write_time(ec) < cutoff && !ec)
            fs::remove(it->path(), ec);
        ec.clear();
    }
}

struct Package {
    fs::path path;
    Handle lock;
    bool launched{};
    ~Package() {
        lock.close();
        if (!launched && !path.empty()) DeleteFileW(path.c_str());
    }
};

std::optional<Release> latest(HANDLE cancel, const std::wstring& installed) {
    std::string json;
    get(api, true, cancel, maxMetadata, [&](const unsigned char* bytes, DWORD count) {
        json.append(reinterpret_cast<const char*>(bytes), count);
    });
    return update_detail::parseManifest(utf8(json), installed);
}

std::unique_ptr<Package> stage(const Release& release, HANDLE cancel, const std::wstring& installed) {
    need(update_detail::isNewer(release.version, installed), L"当前版本无需安装此更新。");
    const auto directory = cacheFolder();
    std::error_code ec;
    fs::create_directories(directory, ec);
    need(!ec, L"无法创建更新临时目录。");
    GUID guid{};
    wchar_t identifier[40]{};
    need(SUCCEEDED(CoCreateGuid(&guid)) && StringFromGUID2(guid, identifier, 40), L"无法创建临时安装包。");
    auto package = std::make_unique<Package>();
    const auto path = directory / (std::wstring(L"IV-Lite-update-") + identifier + L".exe");
    {
        Handle output(CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr));
        need(output.h != INVALID_HANDLE_VALUE, L"无法创建临时安装包，请检查磁盘空间。");
        package->path = path;
        get(release.url, false, cancel, release.size, [&](const unsigned char* bytes, DWORD count) {
            DWORD written{};
            need(WriteFile(output.h, bytes, count, &written, nullptr) && written == count, L"保存更新失败，请检查磁盘空间。");
        });
    }
    // Hold a read-only, non-share-write/non-share-delete handle from verification
    // until CreateProcess returns so the launched bytes are the verified bytes.
    package->lock.h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                                  FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    need(package->lock.h != INVALID_HANDLE_VALUE && update_detail::verifyFile(package->lock.h, release),
         L"安装包的文件大小或 SHA-256 校验不符，请重试。");
    return package;
}

struct Hash {
    BCRYPT_ALG_HANDLE algorithm{};
    BCRYPT_HASH_HANDLE hash{};
    ~Hash() {
        if (hash) BCryptDestroyHash(hash);
        if (algorithm) BCryptCloseAlgorithmProvider(algorithm, 0);
    }
};
} // namespace

namespace update_detail {
bool isNewer(const std::wstring& candidate, const std::wstring& installed) {
    return numbers(candidate) > numbers(installed);
}

std::optional<Release> parseManifest(const std::wstring& json, const std::wstring& installed) {
    using namespace winrt::Windows::Data::Json;
    const HRESULT hr = RoInitialize(RO_INIT_MULTITHREADED);
    struct Apartment {
        bool initialized;
        ~Apartment() { if (initialized) RoUninitialize(); }
    } apartment{SUCCEEDED(hr)};
    need(SUCCEEDED(hr) || hr == RPC_E_CHANGED_MODE, L"无法初始化更新服务。");
    try {
        auto data = JsonObject::Parse(json);
        const std::wstring tag(data.GetNamedString(L"tag_name"));
        need(!data.GetNamedBoolean(L"draft") && !data.GetNamedBoolean(L"prerelease") && tag.size() > 1 && tag.front() == L'v',
             L"更新源没有返回正式发布版本。");
        need(std::wstring(data.GetNamedString(L"html_url")) == std::wstring(releasePage) + L"tag/" + tag,
             L"发布版本未来自官方仓库。");
        const auto version = tag.substr(1);
        if (!isNewer(version, installed)) return std::nullopt;
        std::optional<Release> found;
        for (const auto& item : data.GetNamedArray(L"assets")) {
            const auto asset = item.GetObject();
            if (asset.GetNamedString(L"name") != L"IV-Lite.exe") continue;
            const double size = asset.GetNamedNumber(L"size");
            const std::wstring digest(asset.GetNamedString(L"digest"));
            const auto url = std::wstring(releasePage) + L"download/" + tag + L"/IV-Lite.exe";
            need(!found && asset.GetNamedString(L"state") == L"uploaded" && std::wstring(asset.GetNamedString(L"browser_download_url")) == url &&
                 size > 0 && size <= maxInstaller && size == std::floor(size), L"官方安装包信息不完整。");
            need(digest.size() == 71 && digest.compare(0, 7, L"sha256:") == 0 &&
                 std::all_of(digest.begin() + 7, digest.end(), [](wchar_t c) {
                     return (c >= L'a' && c <= L'f') || (c >= L'0' && c <= L'9');
                 }), L"官方发布缺少有效的 SHA-256 校验值。");
            found = Release{version, url, digest.substr(7), static_cast<uint64_t>(size)};
        }
        need(found.has_value(), L"此版本没有适用的 Windows 安装包。");
        return found;
    } catch (const winrt::hresult_error&) {
        throw Failure{L"GitHub 返回的版本清单格式无效。"};
    }
}

bool verifyFile(HANDLE file, const Release& release) {
    LARGE_INTEGER size{}, start{};
    if (!GetFileSizeEx(file, &size) || size.QuadPart <= 0 || uint64_t(size.QuadPart) != release.size ||
        release.size > maxInstaller || !SetFilePointerEx(file, start, nullptr, FILE_BEGIN)) return false;
    Hash hash;
    if (BCryptOpenAlgorithmProvider(&hash.algorithm, BCRYPT_SHA256_ALGORITHM, nullptr, 0) < 0 ||
        BCryptCreateHash(hash.algorithm, &hash.hash, nullptr, 0, nullptr, 0, 0) < 0) return false;
    std::array<unsigned char, 65536> buffer;
    DWORD read{};
    do {
        if (!ReadFile(file, buffer.data(), static_cast<DWORD>(buffer.size()), &read, nullptr) ||
            BCryptHashData(hash.hash, buffer.data(), read, 0) < 0) return false;
    } while (read);
    std::array<unsigned char, 32> digest{};
    if (BCryptFinishHash(hash.hash, digest.data(), static_cast<ULONG>(digest.size()), 0) < 0) return false;
    std::wstring hex;
    constexpr wchar_t digits[] = L"0123456789abcdef";
    for (const auto byte : digest) {
        hex += digits[byte >> 4];
        hex += digits[byte & 15];
    }
    return hex == release.digest;
}

} // namespace update_detail

struct Updater::State {
    std::mutex mutex;
    Handle cancel{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    HWND window{};
    UINT message{};
    bool stopped{};
    UpdateSnapshot snapshot;
    std::optional<Release> release;
    std::unique_ptr<Package> package;

    // Call only while holding mutex. No UI thread ever waits on the network.
    void publish(UpdateStatus status, std::wstring error = {}) {
        snapshot.status = status;
        snapshot.error = std::move(error);
        if (window) PostMessageW(window, message, 0, 0);
    }
};

Updater::Updater() : state_(std::make_shared<State>()) {}
Updater::~Updater() { stop(); }
void Updater::attach(HWND window, UINT message) {
    std::lock_guard lock(state_->mutex);
    state_->window = window;
    state_->message = message;
}
UpdateSnapshot Updater::snapshot() const {
    std::lock_guard lock(state_->mutex);
    return state_->snapshot;
}
void Updater::stop() {
    std::lock_guard lock(state_->mutex);
    state_->window = nullptr;
    state_->stopped = true;
    if (state_->cancel.h) SetEvent(state_->cancel.h);
    state_->package.reset();
}
bool Updater::check() {
    auto s = state_;
    std::lock_guard lock(s->mutex);
    if (!s->window || s->stopped || s->snapshot.status == UpdateStatus::checking ||
        s->snapshot.status == UpdateStatus::downloading) return false;
    s->release.reset();
    s->package.reset();
    s->snapshot.version.clear();
    s->snapshot.size = 0;
    s->publish(UpdateStatus::checking);
    try {
        std::thread([s] {
            std::wstring error;
            std::optional<Release> release;
            try {
                need(s->cancel.h != nullptr, L"无法启动更新检查。");
                // Cache housekeeping is optional, including on read-only profiles.
                try { cleanOldPackages(); } catch (...) {}
                release = latest(s->cancel.h, installedVersion);
            } catch (const Failure& e) { error = e.message; }
            catch (...) { error = L"检查更新失败，请稍后重试。"; }
            std::lock_guard done(s->mutex);
            if (s->stopped) return;
            if (!error.empty()) { s->publish(UpdateStatus::failed, std::move(error)); return; }
            s->release = std::move(release);
            s->snapshot.version = s->release ? s->release->version : installedVersion;
            s->snapshot.size = s->release ? s->release->size : 0;
            s->publish(s->release ? UpdateStatus::available : UpdateStatus::current);
        }).detach();
    } catch (...) { s->publish(UpdateStatus::failed, L"无法启动更新检查。"); }
    return true;
}
bool Updater::download() {
    auto s = state_;
    std::lock_guard lock(s->mutex);
    if (!s->window || s->stopped || !s->release ||
        (s->snapshot.status != UpdateStatus::available && s->snapshot.status != UpdateStatus::failed)) return false;
    s->publish(UpdateStatus::downloading);
    try {
        std::thread([s, release = *s->release] {
            std::wstring error;
            std::unique_ptr<Package> package;
            try { package = stage(release, s->cancel.h, installedVersion); }
            catch (const Failure& e) { error = e.message; }
            catch (...) { error = L"下载安装包失败，请稍后重试。"; }
            std::lock_guard done(s->mutex);
            if (s->stopped) return;
            if (!error.empty()) { s->publish(UpdateStatus::failed, std::move(error)); return; }
            s->package = std::move(package);
            s->publish(UpdateStatus::ready);
        }).detach();
    } catch (...) { s->publish(UpdateStatus::failed, L"无法启动更新下载。"); }
    return true;
}

bool Updater::launch() {
    std::lock_guard lock(state_->mutex);
    auto& package = state_->package;
    if (state_->stopped || state_->snapshot.status != UpdateStatus::ready || !package) return false;
    std::wstring command = L"\"" + package->path.wstring() + L"\" /SP- /SILENT /NORESTART /IVLITEUPDATE=1";
    STARTUPINFOW startup{sizeof(startup)};
    PROCESS_INFORMATION process{};
    if (!CreateProcessW(package->path.c_str(), command.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &startup, &process)) {
        package.reset();
        state_->publish(UpdateStatus::failed, L"无法启动安装程序，请重试。");
        return false;
    }
    CloseHandle(process.hProcess);
    CloseHandle(process.hThread);
    package->launched = true;
    package.reset();
    state_->snapshot.status = UpdateStatus::idle;
    return true;
}
} // namespace iv
