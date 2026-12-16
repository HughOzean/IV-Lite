#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <windowsx.h>
#include <commctrl.h>
#include <commdlg.h>
#include <dwmapi.h>
#include <uxtheme.h>
#include <objbase.h>
#include <objidl.h>
#include <gdiplus.h>
#include <shellapi.h>
#include <shlwapi.h>

#include "decoder.h"
#include "explorer-view.h"
#include "folder-order.h"
#include "prefetch-budget.h"
#include "settings.h"
#include "updater.h"
#include <ctime>
#include "toolbar-hover.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {
using namespace Gdiplus;
namespace fs = std::filesystem;
constexpr UINT frameMessage = WM_APP + 1, folderMessage = WM_APP + 2, updateMessage = WM_APP + 3, prefetchMessage = WM_APP + 4;
constexpr UINT_PTR frameTimer = 1, slideTimer = 2, detailTimer = 3, updateTimer = 4, prefetchTimer = 5, cacheTrimTimer = 6;
constexpr int actualButton = 201, prevButton = 202, slideButton = 203, nextButton = 204, settingsButton = 205;
constexpr wchar_t settingsKey[] = L"Software\\IV-Lite";
constexpr wchar_t filter[] =
    L"图片文件\0*.jpg;*.jpeg;*.jfif;*.png;*.gif;*.bmp;*.dib;*.tif;*.tiff;*.ico;*.wdp;*.jxr;*.webp;*.avif;*.avifs\0所有文件\0*.*\0";
constexpr std::array<int, 6> intervals{1, 2, 3, 5, 10, 30};
constexpr std::array<const wchar_t*, 5> buttonNames{L"实际大小 (↑)", L"上一张 (←)", L"播放幻灯片", L"下一张 (→)", L"设置"};
constexpr wchar_t pauseName[] = L"暂停幻灯片";
constexpr wchar_t fitName[] = L"适应窗口 (↓)";
enum class Theme : DWORD { system, light, dark };
enum class Scale { automatic, fit, actual, custom };

DWORD readSetting(const wchar_t* name, DWORD fallback) {
    DWORD value{}, bytes = sizeof(value);
    return RegGetValueW(HKEY_CURRENT_USER, settingsKey, name, RRF_RT_REG_DWORD, nullptr, &value, &bytes)
        == ERROR_SUCCESS ? value : fallback;
}

void writeSetting(const wchar_t* name, DWORD value) {
    RegSetKeyValueW(HKEY_CURRENT_USER, settingsKey, name, REG_DWORD, &value, sizeof(value));
}

bool accepts(const fs::path& file) {
    static constexpr std::array<const wchar_t*, 15> types{
        L".jpg", L".jpeg", L".jfif", L".png", L".gif", L".bmp", L".dib", L".tif",
        L".tiff", L".ico", L".wdp", L".jxr", L".webp", L".avif", L".avifs"};
    const auto ext = file.extension().wstring();
    return std::any_of(types.begin(), types.end(), [&](auto type) { return _wcsicmp(ext.c_str(), type) == 0; });
}

// One active operation and one replaceable pending operation. Completed, obsolete
// frames never accumulate in the Win32 message queue, even during fast navigation.
template<class Request, class Result>
class Mailbox {
    std::mutex mutex;
    std::condition_variable wake;
    std::optional<Request> pending;
    std::optional<Result> ready;
    bool stopping{};
    std::atomic<uint64_t> revision{0};
public:
    void submit(Request job) {
        std::lock_guard lock(mutex);
        ++revision;
        pending = std::move(job);
        ready.reset();
        wake.notify_one();
    }
    bool take(Request& job, uint64_t& ticket) {
        std::unique_lock lock(mutex);
        wake.wait(lock, [this] { return stopping || pending.has_value(); });
        if (stopping) return false;
        job = std::move(*pending);
        pending.reset();
        ticket = revision.load();
        return true;
    }
    bool current(uint64_t ticket) const { return revision.load() == ticket; }
    bool hasResult() {
        std::lock_guard lock(mutex);
        return ready.has_value();
    }
    void deliver(uint64_t ticket, Result result, HWND window, UINT message) {
        std::lock_guard lock(mutex);
        if (!stopping && current(ticket)) {
            ready = std::move(result);
            PostMessageW(window, message, 0, 0);
        }
    }
    std::optional<Result> collect() {
        std::lock_guard lock(mutex);
        return std::exchange(ready, std::nullopt);
    }
    void stop() {
        std::lock_guard lock(mutex);
        ++revision;
        stopping = true;
        pending.reset();
        ready.reset();
        wake.notify_one();
    }
};

struct DecodeJob {
    std::wstring path;
    unsigned width{}, height{};
    bool advance{};
    std::optional<iv::Region> area;
    unsigned prefetchSlots{};
    bool checkStamp{};
};
struct FileStamp {
    uint64_t bytes{}, written{}, created{};
    bool operator==(const FileStamp& other) const {
        return bytes == other.bytes && written == other.written && created == other.created;
    }
};
std::optional<FileStamp> fileStamp(const std::wstring& path) {
    WIN32_FILE_ATTRIBUTE_DATA data{};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &data) ||
        (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) return std::nullopt;
    const auto as64 = [](DWORD high, DWORD low) { return (uint64_t(high) << 32) | low; };
    return FileStamp{as64(data.nFileSizeHigh, data.nFileSizeLow),
        as64(data.ftLastWriteTime.dwHighDateTime, data.ftLastWriteTime.dwLowDateTime),
        as64(data.ftCreationTime.dwHighDateTime, data.ftCreationTime.dwLowDateTime)};
}
struct Decoded {
    // Destroy the raster before releasing its charge, including when a queued result is revoked.
    std::shared_ptr<iv::PrefetchReservation> reservation;
    iv::Frame image;
    bool animated{};
    std::wstring error;
    std::optional<iv::Region> area;
    std::optional<FileStamp> stamp;
};
struct DecodeLane {
    Mailbox<DecodeJob, Decoded> queue;
    std::thread thread;
    // Only the window thread owns these keys and moved, previously displayed stills.
    std::optional<DecodeJob> target;
    std::optional<Decoded> retained;
    bool checkingStamp{};
    void discard() {
        target.reset();
        retained.reset();
        checkingStamp = false;
        queue.submit({});
        if (thread.joinable()) CancelSynchronousIo(thread.native_handle());
    }
    void stop() {
        queue.stop();
        if (thread.joinable()) CancelSynchronousIo(thread.native_handle());
    }
};
std::wstring errorText(const char* text) {
    const int n = MultiByteToWideChar(CP_UTF8, 0, text, -1, nullptr, 0);
    if (n <= 1) return L"文件可能已损坏，或所需内存超出限制。";
    std::wstring result(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text, -1, result.data(), n);
    result.pop_back();
    return result;
}

// One reusable viewport surface, independent of the dimensions of the source photo.
struct CanvasSurface {
    HDC dc{};
    HBITMAP bitmap{};
    HGDIOBJ original{};
    SIZE size{};
    bool valid{};
    RECT frameDamage{};
    COLORREF background{};
    double zoom{}, panX{}, panY{};

    void release() {
        if (original) SelectObject(dc, original);
        if (bitmap) DeleteObject(bitmap);
        if (dc) DeleteDC(dc);
        original = nullptr;
        bitmap = nullptr;
        dc = nullptr;
        valid = false;
    }
    ~CanvasSurface() { release(); }
    bool resize(HDC target, LONG width, LONG height) {
        if (dc && size.cx == width && size.cy == height) return true;
        release();
        if (width <= 0 || height <= 0 || uint64_t(width)*height > 32ULL*1024*1024) return false;
        size = {width, height};
        BITMAPINFO info{};
        info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        info.bmiHeader.biWidth = width;
        info.bmiHeader.biHeight = -height;
        info.bmiHeader.biPlanes = 1;
        info.bmiHeader.biBitCount = 32;
        info.bmiHeader.biCompression = BI_RGB;
        void* bits{};
        dc = CreateCompatibleDC(target);
        bitmap = CreateDIBSection(target, &info, DIB_RGB_COLORS, &bits, nullptr, 0);
        if (dc && bitmap) original = SelectObject(dc, bitmap);
        if (original && original != HGDI_ERROR) return true;
        original = nullptr;
        release();
        return false;
    }
};

class Viewer {
    HWND window{}, tooltip{};
    std::array<HWND, 5> buttons{};
    iv::Updater updater;
    HWND updateDialog{};
    bool promptedUpdate{}, installingUpdate{}, requestedInstall{}, pendingUpdatePrompt{};
    HINSTANCE instance{};
    UINT dpi{96};
    HFONT font{}, heading{};
    Theme theme{Theme::system};
    int seconds{3};
    bool dark{}, playing{}, animated{}, dragging{};
    bool fullscreenSlideshow{}, followFolderSort{}, fullscreen{}, settingsOpen{}, choosingFile{};
    bool trackWindowState{}, windowedMaximized{}, buttonSelectsFit{};
    WINDOWPLACEMENT beforeFullscreen{sizeof(WINDOWPLACEMENT)};
    LONG_PTR windowedStyle{};
    Scale scale{Scale::automatic};
    double customZoom{1}, offsetX{}, offsetY{};
    POINT dragStart{};
    HWND hoveredButton{};
    ULONGLONG nextPanDetail{};
    CanvasSurface canvas;
    iv::Frame shown;
    std::optional<Decoded> upcoming, tile;
    std::optional<Bitmap> overviewRaster, tileRaster;
    std::optional<DecodeJob> tileRequest;
    unsigned tileTargetWidth{}, tileTargetHeight{};
    bool regionSupported{};
    ULONGLONG deadline{};
    UINT pausedFrameDelay{};
    bool minimized{}, advancePending{};
    std::wstring path, directory, error;
    std::vector<std::wstring> files;
    iv::FolderOrder folderOrder;
    bool scanning{};
    int deferredSteps{};
    DecodeJob request;
    iv::PrefetchBudget neighborBudget;
    DecodeLane lanes[3]; // At most one foreground reader and two neighbors.
    DecodeLane* active = &lanes[0];
    std::optional<FileStamp> shownStamp;
    std::wstring pendingPath;
    bool pendingSlide{}, pendingNavigation{}, holdSlideSurface{}, trimTimerArmed{};
    int lastDirection{1};
    struct ScanJob {
        std::wstring directory;
        bool followFolderSort{};
    };
    struct ScanResult {
        std::vector<std::wstring> files;
        iv::FolderOrder order;
    };
    Mailbox<ScanJob, ScanResult> scan;
    std::thread scannerThread;
    static constexpr const wchar_t* className = L"IVLiteViewer";

    int px(int value) const { return MulDiv(value, dpi, 96); }
    COLORREF canvasColor() const { return dark ? RGB(25, 27, 31) : RGB(241, 243, 246); }
    COLORREF barColor() const { return dark ? RGB(37, 40, 46) : RGB(255, 255, 255); }
    COLORREF ink() const { return dark ? RGB(225, 230, 238) : RGB(43, 53, 68); }
    COLORREF muted() const { return dark ? RGB(163, 172, 187) : RGB(96, 108, 124); }
    COLORREF accent() const { return dark ? RGB(114, 182, 255) : RGB(31, 102, 194); }
    RECT viewport() const {
        RECT r{};
        GetClientRect(window, &r);
        r.bottom = std::max(1L, r.bottom - (fullscreen ? 0 : px(58)));
        return r;
    }
    bool hasImage() const { return !shown.pixels.empty(); }
    double fitZoom() const {
        if (!hasImage()) return 1;
        RECT r = viewport();
        return std::min({3.0, double(r.right) / shown.sourceWidth, double(r.bottom) / shown.sourceHeight});
    }
    double minimumZoom() const {
        return std::min(1.0, fitZoom());
    }
    double zoom() const {
        if (scale == Scale::automatic) return minimumZoom();
        if (scale == Scale::actual) return 1;
        if (scale == Scale::fit) return fitZoom();
        return std::clamp(customZoom, minimumZoom(), 3.0);
    }
    void clampPan() {
        if (!hasImage()) return;
        RECT r = viewport();
        const double z = zoom();
        const double maxX = std::max(0.0, (shown.sourceWidth * z - r.right) / 2);
        const double maxY = std::max(0.0, (shown.sourceHeight * z - r.bottom) / 2);
        offsetX = std::clamp(offsetX, -maxX, maxX);
        offsetY = std::clamp(offsetY, -maxY, maxY);
    }

    void decodeLoop(DecodeLane* lane) {
        auto& decode = lane->queue;
        HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        {
            std::shared_ptr<iv::PrefetchReservation> readerReservation;
            std::unique_ptr<iv::Decoder> reader;
            DecodeJob job;
            uint64_t ticket{};
            while (decode.take(job, ticket)) {
                if (job.checkStamp) {
                    if (!decode.current(ticket)) continue;
                    if (!job.advance) {
                        reader.reset();
                        readerReservation.reset();
                    }
                    Decoded validation;
                    validation.stamp = fileStamp(job.path);
                    decode.deliver(ticket, std::move(validation), window, prefetchMessage);
                    continue;
                }
                if (!job.advance || !decode.current(ticket)) {
                    reader.reset();
                    readerReservation.reset();
                }
                if (job.path.empty() || !decode.current(ticket)) {
                    continue;
                }
                Decoded result;
                const bool background = job.prefetchSlots && SetThreadPriority(GetCurrentThread(), THREAD_MODE_BACKGROUND_BEGIN);
                try {
                    if (FAILED(hr)) throw std::runtime_error("Cannot initialize the Windows imaging services.");
                    uint64_t allowance = 0;
                    if (!job.advance && !job.area) result.stamp = fileStamp(job.path);
                    if (job.prefetchSlots) {
                        if (result.stamp) result.reservation = neighborBudget.acquire(
                            result.stamp->bytes, iv::availableCacheMemory(), job.prefetchSlots);
                        if (!result.reservation) throw std::runtime_error("Neighbor exceeds cache budget.");
                        allowance = result.reservation->limit();
                    }
                    if (job.area) {
                        result.area = job.area;
                        reader.reset();
                        if (!iv::Decoder::region(job.path, *job.area, job.width, job.height, result.image))
                            result.image = {};
                        decode.deliver(ticket, std::move(result), window, frameMessage);
                        continue;
                    }
                    if (!job.advance || !reader) {
                        reader.reset();
                        reader = iv::Decoder::open(job.path, job.width, job.height, true, allowance);
                    }
                    if (job.prefetchSlots && !decode.current(ticket))
                        throw std::runtime_error("Prefetch superseded.");
                    if (!reader->next(result.image)) {
                        if (!job.advance) throw std::runtime_error("The image has no readable frames.");
                        reader->rewind();
                        if (!reader->next(result.image)) throw std::runtime_error("Empty animation.");
                    }
                    result.animated = reader->animated();
                    if (!result.animated) reader.reset();
                    if (!job.advance && (job.prefetchSlots || !result.animated) && result.stamp
                        && !(result.stamp == fileStamp(job.path))) result.stamp.reset();
                    if (job.prefetchSlots && (!result.stamp || !result.reservation->retain(result.image.pixels.capacity(),
                        result.animated ? result.stamp->bytes : 0, iv::availableCacheMemory())))
                        throw std::runtime_error("Neighbor changed or exceeded cache budget.");
                    if (!decode.current(ticket)) reader.reset();
                    else if (job.prefetchSlots && result.animated) readerReservation = result.reservation;
                } catch (const std::exception& ex) {
                    reader.reset();
                    readerReservation.reset();
                    if (!job.prefetchSlots) result.error = errorText(ex.what());
                    else {
                        result.image = {};
                        result = {};
                    }
                }
                if (background) SetThreadPriority(GetCurrentThread(), THREAD_MODE_BACKGROUND_END);
                // A warmed animation keeps its first frame and decoder on the same lane.
                decode.deliver(ticket, std::move(result), window, job.prefetchSlots ? prefetchMessage : frameMessage);
            }
        }
        if (SUCCEEDED(hr)) CoUninitialize();
    }
    void refreshFolder() {
        if (directory.empty()) return;
        scan.submit({directory, followFolderSort});
        scanning = true;
    }
    void scanLoop() {
        ScanJob job;
        uint64_t ticket{};
        while (scan.take(job, ticket)) {
            ScanResult result;
            auto& list = result.files;
            try {
                std::error_code ec;
                fs::directory_iterator it(job.directory, fs::directory_options::skip_permission_denied, ec), end;
                for (; !ec && it != end && scan.current(ticket); it.increment(ec)) {
                    std::error_code attrError;
                    if (accepts(it->path()) && it->is_regular_file(attrError)) list.push_back(it->path().filename().wstring());
                }
                if (!scan.current(ticket)) continue;
                std::sort(list.begin(), list.end(), [](const auto& a, const auto& b) {
                    const int cmp = StrCmpLogicalW(a.c_str(), b.c_str());
                    return cmp == 0 ? a < b : cmp < 0;
                });
            } catch (const std::exception&) {
                // The selected image remains usable if its directory becomes inaccessible.
            }
            if (job.followFolderSort && list.size() > 1 && scan.current(ticket) &&
                SUCCEEDED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED))) {
                try {
                    auto view = iv::explorerView(job.directory, [&] { return scan.current(ticket); });
                    if (scan.current(ticket)) result.order = iv::FolderOrder(list, view);
                } catch (const std::exception&) {
                    // An unavailable Explorer view must not prevent ordinary navigation.
                }
                CoUninitialize();
            }
            scan.deliver(ticket, std::move(result), window, folderMessage);
        }
    }

    void applyTheme() {
        DWORD light = 1, bytes = sizeof(light);
        RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                     L"AppsUseLightTheme", RRF_RT_REG_DWORD, nullptr, &light, &bytes);
        dark = theme == Theme::dark || (theme == Theme::system && !light);
        BOOL titleDark = dark;
        if (FAILED(DwmSetWindowAttribute(window, 20, &titleDark, sizeof(titleDark))))
            DwmSetWindowAttribute(window, 19, &titleDark, sizeof(titleDark));
        RedrawWindow(window, nullptr, nullptr, RDW_INVALIDATE | RDW_ALLCHILDREN);
    }
    void layout() {
        RECT r{};
        GetClientRect(window, &r);
        const int step = px(45), size = px(38);
        const int left = (r.right - step * 4 - size) / 2;
        const int top = r.bottom - (px(58) + size) / 2;
        for (size_t i = 0; i < buttons.size(); ++i)
            MoveWindow(buttons[i], left + static_cast<int>(i) * step, top, size, size, TRUE);
        clampPan();
    }
    void updateFonts() {
        if (font) DeleteObject(font);
        if (heading) DeleteObject(heading);
        auto make = [&](int height, int weight) {
            return CreateFontW(-px(height), 0, 0, 0, weight, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");
        };
        font = make(14, FW_NORMAL);
        heading = make(23, FW_SEMIBOLD);
    }
    void setTip(size_t index, const wchar_t* label, bool add) {
        SetWindowTextW(buttons[index], label);
        TOOLINFOW ti{sizeof(ti)};
        ti.uFlags = TTF_IDISHWND | TTF_SUBCLASS;
        ti.hwnd = window;
        ti.uId = reinterpret_cast<UINT_PTR>(buttons[index]);
        ti.lpszText = const_cast<wchar_t*>(label);
        SendMessageW(tooltip, add ? TTM_ADDTOOLW : TTM_UPDATETIPTEXTW, 0, reinterpret_cast<LPARAM>(&ti));
    }
    void updateScaleTip() {
        const bool toFit = scale == Scale::actual ||
            (scale == Scale::automatic && hasImage() && fitZoom() > 1.0) ||
            (scale == Scale::custom && std::abs(zoom() - 1.0) < 1e-6);
        if (buttonSelectsFit == toFit) return;
        buttonSelectsFit = toFit;
        setTip(0, toFit ? fitName : buttonNames[0], false);
    }
    void createControls() {
        tooltip = CreateWindowExW(WS_EX_TOPMOST, TOOLTIPS_CLASSW, nullptr, WS_POPUP | TTS_ALWAYSTIP | TTS_NOPREFIX,
            CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT, window, nullptr, instance, nullptr);
        SendMessageW(tooltip, TTM_SETDELAYTIME, TTDT_INITIAL, 420);
        for (size_t i = 0; i < buttons.size(); ++i) {
            buttons[i] = CreateWindowW(L"BUTTON", buttonNames[i], WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_OWNERDRAW,
                0, 0, 1, 1, window, reinterpret_cast<HMENU>(static_cast<UINT_PTR>(actualButton + i)), instance, nullptr);
            SetWindowSubclass(buttons[i], iv::toolbarHover, 1, reinterpret_cast<DWORD_PTR>(&hoveredButton));
            setTip(i, buttonNames[i], true);
        }
    }

    void drawButton(const DRAWITEMSTRUCT& item) const {
        HDC buffered{};
        HPAINTBUFFER buffer = BeginBufferedPaint(item.hDC, &item.rcItem, BPBF_TOPDOWNDIB, nullptr, &buffered);
        drawButtonContent(buffer && buffered ? buffered : item.hDC, item);
        if (buffer) EndBufferedPaint(buffer, TRUE);
    }
    void drawButtonContent(HDC target, const DRAWITEMSTRUCT& item) const {
        Graphics g(target);
        g.Clear(Color(GetRValue(barColor()), GetGValue(barColor()), GetBValue(barColor())));
        g.SetSmoothingMode(SmoothingModeAntiAlias);
        const float side = float(item.rcItem.right - item.rcItem.left);
        g.ScaleTransform(side / 38.f, side / 38.f);
        const bool hover = hoveredButton == item.hwndItem;
        if (hover || (item.itemState & (ODS_SELECTED | ODS_FOCUS))) {
            COLORREF c = dark ? RGB(58, 63, 72) : RGB(228, 235, 244);
            SolidBrush brush(Color(GetRValue(c), GetGValue(c), GetBValue(c)));
            g.FillEllipse(&brush, 1, 1, 36, 36);
        }
        COLORREF c = (item.CtlID == slideButton && playing) ? accent() : ink();
        Color color(GetRValue(c), GetGValue(c), GetBValue(c));
        SolidBrush fill(color);
        Pen pen(color, 1.8f);
        pen.SetStartCap(LineCapRound);
        pen.SetEndCap(LineCapRound);
        pen.SetLineJoin(LineJoinRound);
        switch (item.CtlID) {
        case actualButton: {
            const Point corners[][3] = {{{10,16},{10,11},{15,11}},{{23,11},{28,11},{28,16}},
                                        {{28,22},{28,27},{23,27}},{{15,27},{10,27},{10,22}}};
            for (const auto& corner : corners) g.DrawLines(&pen, corner, 3);
            g.DrawRectangle(&pen, 16, 16, 6, 6);
            break;
        }
        case prevButton:
        case nextButton: {
            const bool next = item.CtlID == nextButton;
            const Point points[] = {{next ? 16 : 22,11}, {next ? 24 : 14,19}, {next ? 16 : 22,27}};
            g.DrawLines(&pen, points, 3);
            break;
        }
        case slideButton:
            if (playing) {
                g.FillRectangle(&fill, 13, 11, 4, 16);
                g.FillRectangle(&fill, 21, 11, 4, 16);
            } else {
                const Point points[] = {{14,10},{28,19},{14,28}};
                g.FillPolygon(&fill, points, 3);
            }
            break;
        case settingsButton: {
            constexpr double pi = 3.14159265359;
            PointF points[32];
            for (int n = 0; n < 32; ++n) {
                const double a = (n + 0.5) * pi / 16;
                const double radius = (n % 4 < 2) ? 9.3 : 7.5;
                points[n] = PointF(float(19 + radius * std::cos(a)), float(19 + radius * std::sin(a)));
            }
            g.DrawPolygon(&pen, points, 32);
            g.DrawEllipse(&pen, 16, 16, 6, 6);
            break;
        }
        }
        if ((item.itemState & ODS_FOCUS) && !(item.itemState & ODS_NOFOCUSRECT)) {
            Pen focus(Color(GetRValue(accent()), GetGValue(accent()), GetBValue(accent())), 1.f);
            g.DrawEllipse(&focus, 1, 1, 36, 36);
        }
    }
    static void fillRect(HDC dc, RECT r, COLORREF color) {
        SetDCBrushColor(dc, color);
        FillRect(dc, &r, static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
    }
    void drawRaster(Graphics& graphics, std::optional<Bitmap>& cached, iv::Frame& frame, const iv::Region& area,
                    const RECT& view, const RECT& dirty) {
        const double z = zoom();
        const double left = (view.right - shown.sourceWidth*z) / 2 + offsetX + area.x*z;
        const double top = (view.bottom - shown.sourceHeight*z) / 2 + offsetY + area.y*z;
        const double w = area.width*z, h = area.height*z;
        const double x = std::max(double(dirty.left), left), y = std::max(double(dirty.top), top);
        const double visibleW = std::min(double(dirty.right), left+w) - x;
        const double visibleH = std::min(double(dirty.bottom), top+h) - y;
        if (visibleW <= 0 || visibleH <= 0) return;
        if (!cached) cached.emplace(static_cast<INT>(frame.width), static_cast<INT>(frame.height),
            static_cast<INT>(frame.width * 4), PixelFormat32bppPARGB, frame.pixels.data());
        ImageAttributes attrs;
        attrs.SetWrapMode(WrapModeTileFlipXY);
        const double sx = frame.width / w, sy = frame.height / h;
        graphics.DrawImage(&*cached, RectF(float(x), float(y), float(visibleW), float(visibleH)),
            float((x-left)*sx), float((y-top)*sy), float(visibleW*sx), float(visibleH*sy), UnitPixel, &attrs);
    }
    void paintImagePart(HDC dc, const RECT& view, const RECT& dirty) {
        if (IsRectEmpty(&dirty)) return;
        fillRect(dc, dirty, canvasColor());
        Graphics g(dc);
        g.SetInterpolationMode(InterpolationModeBilinear);
        g.SetPixelOffsetMode(PixelOffsetModeHalf);
        const iv::Region all{0, 0, shown.sourceWidth, shown.sourceHeight};
        if (!tile) {
            drawRaster(g, overviewRaster, shown, all, view, dirty);
            return;
        }
        const auto& area = *tile->area;
        const double z = zoom();
        const double x = (view.right - shown.sourceWidth*z) / 2 + offsetX + area.x*z;
        const double y = (view.bottom - shown.sourceHeight*z) / 2 + offsetY + area.y*z;
        const double w = area.width*z, h = area.height*z;
        if (x > dirty.left || y > dirty.top || x+w < dirty.right || y+h < dirty.bottom) {
            // Composite transparent detail directly against the canvas background.
            const auto state = g.Save();
            g.SetClip(RectF(float(x), float(y), float(w), float(h)), CombineModeExclude);
            drawRaster(g, overviewRaster, shown, all, view, dirty);
            g.Restore(state);
        }
        drawRaster(g, tileRaster, tile->image, area, view, dirty);
    }
    void paintImage(HDC target, const RECT& view, const RECT& dirty) {
        if (!canvas.resize(target, view.right, view.bottom)) {
            paintImagePart(target, view, dirty);
            return;
        }
        const double z = zoom();
        const double dx = offsetX-canvas.panX, dy = offsetY-canvas.panY;
        const bool sameImage = canvas.valid && canvas.background == canvasColor() && canvas.zoom == z;
        const bool canScroll = sameImage && IsRectEmpty(&canvas.frameDamage)
            && dx == std::trunc(dx) && dy == std::trunc(dy)
            && std::abs(dx) < view.right && std::abs(dy) < view.bottom;
        if (!sameImage || dx || dy) {
            if (canScroll && ScrollDC(canvas.dc, int(dx), int(dy), &view, &view, nullptr, nullptr)) {
                // Reuse the overlap, then redraw just the two newly visible strips.
                RECT horizontal = view, vertical = view;
                if (dy > 0) horizontal.bottom = LONG(dy);
                else horizontal.top = view.bottom + LONG(dy);
                paintImagePart(canvas.dc, view, horizontal);
                if (dx > 0) vertical.right = LONG(dx);
                else vertical.left = view.right + LONG(dx);
                if (dy > 0) vertical.top = LONG(dy);
                else vertical.bottom = view.bottom + LONG(dy);
                paintImagePart(canvas.dc, view, vertical);
            } else {
                paintImagePart(canvas.dc, view, view);
            }
            canvas.valid = true;
            canvas.zoom = z;
            canvas.panX = offsetX;
            canvas.panY = offsetY;
            canvas.background = canvasColor();
        } else if (!IsRectEmpty(&canvas.frameDamage)) {
            // Refresh the backing surface even when the target's paint clip is smaller.
            paintImagePart(canvas.dc, view, canvas.frameDamage);
        }
        SetRectEmpty(&canvas.frameDamage);
        BitBlt(target, dirty.left, dirty.top, dirty.right-dirty.left, dirty.bottom-dirty.top,
            canvas.dc, dirty.left, dirty.top, SRCCOPY);
    }
    void paintEmpty(HDC dc, const RECT& view, const RECT& dirty) {
        HDC buffered{};
        HPAINTBUFFER buffer = BeginBufferedPaint(dc, &dirty, BPBF_TOPDOWNDIB, nullptr, &buffered);
        HDC target = buffer && buffered ? buffered : dc;
        fillRect(target, dirty, canvasColor());
        SetBkMode(target, TRANSPARENT);
        const bool empty = path.empty();
        const int mid = view.bottom / 2;
        const int iconSize = px(48);
        if (empty) DrawIconEx(target, (view.right - iconSize) / 2, mid - px(68),
            reinterpret_cast<HICON>(GetClassLongPtrW(window, GCLP_HICON)), iconSize, iconSize, 0, nullptr, DI_NORMAL);
        RECT title{px(12), mid - px(11), view.right - px(12), mid + px(22)};
        SelectObject(target, heading);
        SetTextColor(target, ink());
        DrawTextW(target, empty ? L"IV-Lite" : error.empty() ? L"正在打开图片…" : L"无法打开这张图片",
                  -1, &title, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
        RECT hint{px(24), mid + px(30), view.right - px(24), view.bottom};
        SelectObject(target, font);
        SetTextColor(target, muted());
        const wchar_t* description = empty ? L"拖入图片，或双击选择文件" : error.c_str();
        DrawTextW(target, description, -1, &hint, DT_CENTER | DT_WORDBREAK | DT_NOPREFIX);
        if (buffer) EndBufferedPaint(buffer, TRUE);
    }
    void paint(HDC dc) {
        RECT r{}, dirty{}, clip{}, view = viewport();
        GetClientRect(window, &r);
        if (GetClipBox(dc, &clip) == ERROR) clip = r;
        if (IntersectRect(&dirty, &view, &clip)) {
            if (hasImage()) paintImage(dc, view, dirty);
            else if (holdSlideSurface && canvas.dc && canvas.size.cx == view.right && canvas.size.cy == view.bottom)
                BitBlt(dc, dirty.left, dirty.top, dirty.right-dirty.left, dirty.bottom-dirty.top,
                    canvas.dc, dirty.left, dirty.top, SRCCOPY);
            else paintEmpty(dc, view, dirty);
        }
        RECT bar{0, view.bottom, r.right, r.bottom};
        if (IntersectRect(&dirty, &bar, &clip)) {
            fillRect(dc, dirty, barColor());
            bar.bottom = bar.top + 1;
            if (IntersectRect(&dirty, &bar, &clip))
                fillRect(dc, dirty, dark ? RGB(54, 58, 65) : RGB(218, 224, 232));
        }
    }

    using Neighbors = std::array<std::wstring, 2>;
    Neighbors neighborPaths(const std::wstring& center) const {
        if (scanning || files.size() < 2 || fs::path(center).parent_path() != fs::path(directory)) return {};
        const int direction = playing ? 1 : lastDirection;
        Neighbors paths{adjacentPath(direction, center), {}};
        if (!playing && files.size() > 2) paths[1] = adjacentPath(-direction, center);
        return paths;
    }
    DecodeLane* matchingLane(const DecodeJob& target) {
        for (auto& lane : lanes)
            if (&lane != active && lane.target && lane.target->path == target.path &&
                lane.target->width == target.width && lane.target->height == target.height) return &lane;
        return nullptr;
    }
    DecodeLane* freeLane() {
        for (auto& lane : lanes) if (&lane != active && !lane.target) return &lane;
        return nullptr;
    }
    void pruneNeighbors(const Neighbors& wanted, unsigned width, unsigned height) {
        for (auto& lane : lanes) {
            if (&lane == active || !lane.target) continue;
            const auto& key = *lane.target;
            if (width != key.width || height != key.height || (key.path != wanted[0] && key.path != wanted[1]))
                lane.discard();
        }
    }
    void dropNeighbors() {
        pruneNeighbors({}, 0, 0);
        if (trimTimerArmed) {
            KillTimer(window, cacheTrimTimer);
            trimTimerArmed = false;
        }
    }
    void prepareNeighbors() {
        if (!pendingPath.empty()) return; // Preserve a requested handoff ahead of speculation.
        if (settingsOpen || choosingFile || scanning || files.size() < 2 || IsIconic(window) ||
            (!hasImage() && error.empty())) {
            dropNeighbors();
            return;
        }
        try {
            const auto wanted = neighborPaths(path);
            const RECT view = viewport();
            const unsigned w = unsigned(std::max(1L, view.right)), h = unsigned(view.bottom);
            pruneNeighbors(wanted, w, h);
            const auto spare = iv::PrefetchBudget::spareAfterViewport(w, h, iv::availableCacheMemory());
            const bool sequential = uint64_t(w) * h > spare / 4;
            for (const auto& neighbor : wanted) {
                if (neighbor.empty()) continue;
                DecodeJob target{neighbor, w, h};
                if (matchingLane(target)) continue;
                if (sequential && neighbor == wanted[1]) {
                    auto* preferred = matchingLane({wanted[0], w, h});
                    if (preferred && !preferred->retained && !preferred->queue.hasResult()) break;
                }
                auto* lane = freeLane();
                if (!lane) continue;
                if (!lane->thread.joinable()) lane->thread = std::thread(&Viewer::decodeLoop, this, lane);
                target.prefetchSlots = sequential || wanted[1].empty() ? 1 : 2;
                lane->target = target;
                lane->queue.submit(std::move(target));
            }
            if (!trimTimerArmed) trimTimerArmed = SetTimer(window, cacheTrimTimer, 4000, nullptr) != 0;
        } catch (const std::exception&) {
            // Allocation or optional worker creation must not interrupt ordinary viewing.
            dropNeighbors();
        }
    }
    void retainShown(const std::wstring& previous, const Neighbors& wanted, const DecodeJob& target) {
        if (animated || !shownStamp || !hasImage() || (previous != wanted[0] && previous != wanted[1])) return;
        // A downsampled old view must still have enough pixels for the new automatic fit.
        const double needed = std::min({1.0, double(target.width)/shown.sourceWidth, double(target.height)/shown.sourceHeight});
        if (shown.width + 1 < needed*shown.sourceWidth || shown.height + 1 < needed*shown.sourceHeight) return;
        DecodeJob key{previous, target.width, target.height};
        if (matchingLane(key)) return;
        auto* lane = freeLane();
        if (!lane) return;
        const auto available = iv::availableCacheMemory();
        if (previous == wanted[1] && shown.pixels.capacity() >
                iv::PrefetchBudget::spareAfterViewport(target.width, target.height, available)) return;
        auto ticket = neighborBudget.acquireExact(shown.pixels.capacity(), 0, available);
        if (!ticket) return;
        lane->target = std::move(key);
        lane->retained.emplace();
        lane->retained->reservation = std::move(ticket);
        lane->retained->stamp = shownStamp;
        lane->retained->image = std::move(shown);
    }
    std::optional<Decoded> takePrepared(const DecodeJob& target, bool continuing, bool& inFlight) {
        auto* lane = matchingLane(target);
        if (!lane) return std::nullopt;
        if (!lane->retained) lane->retained = lane->queue.collect();
        if (!lane->retained) {
            inFlight = true;
            return std::nullopt;
        }
        auto& frame = *lane->retained;
        if (!frame.reservation || !frame.stamp || frame.image.pixels.empty()) {
            lane->discard();
            return std::nullopt;
        }
        if (!lane->checkingStamp || !continuing) {
            DecodeJob check = target;
            check.checkStamp = true;
            check.advance = frame.animated; // Keep its reader positioned after the prefetched first frame.
            try {
                if (!lane->thread.joinable()) lane->thread = std::thread(&Viewer::decodeLoop, this, lane);
            } catch (const std::system_error&) {
                lane->discard();
                return std::nullopt;
            }
            lane->queue.submit(std::move(check));
            lane->checkingStamp = true;
            inFlight = true;
            return std::nullopt;
        }
        auto validation = lane->queue.collect();
        if (!validation) {
            inFlight = true;
            return std::nullopt;
        }
        if (!(validation->stamp == frame.stamp) || !neighborBudget.withinBudget(iv::availableCacheMemory())) {
            lane->discard();
            return std::nullopt;
        }
        lane->checkingStamp = false;
        frame.reservation->promote();
        frame.reservation.reset();
        lane->target.reset();
        if (frame.animated) {
            // Animated readers remain on their owning COM thread, already positioned at frame 2.
            active->discard();
            active = lane;
        }
        return std::exchange(lane->retained, std::nullopt);
    }
    void scheduleSlide() {
        KillTimer(window, slideTimer);
        if (!pendingPath.empty()) return;
        prepareNeighbors();
        if (playing && !settingsOpen && !choosingFile && (hasImage() || !error.empty()))
            SetTimer(window, slideTimer, seconds * 1000U, nullptr);
    }
    void updateFullscreen() {
        const bool enter = playing && fullscreenSlideshow;
        if (enter == fullscreen) return;
        if (enter) {
            MONITORINFO monitor{sizeof(monitor)};
            if (!GetMonitorInfoW(MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST), &monitor)
                || !GetWindowPlacement(window, &beforeFullscreen)) return;
            windowedStyle = GetWindowLongPtrW(window, GWL_STYLE);
            fullscreen = true;
            for (HWND button : buttons) ShowWindow(button, SW_HIDE);
            SetFocus(window);
            SetWindowLongPtrW(window, GWL_STYLE,
                (windowedStyle & ~(WS_OVERLAPPEDWINDOW | WS_MAXIMIZE)) | WS_POPUP);
            const RECT& r = monitor.rcMonitor;
            SetWindowPos(window, HWND_TOP, r.left, r.top, r.right - r.left, r.bottom - r.top, SWP_FRAMECHANGED);
            scaleTo(Scale::automatic);
        } else {
            SetWindowLongPtrW(window, GWL_STYLE, windowedStyle);
            SetWindowPlacement(window, &beforeFullscreen);
            SetWindowPos(window, nullptr, 0, 0, 0, 0,
                SWP_FRAMECHANGED | SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
            fullscreen = false;
            for (HWND button : buttons) ShowWindow(button, SW_SHOWNA);
            layout();
            updateScaleTip();
        }
        InvalidateRect(window, nullptr, FALSE);
    }
    void setPlaying(bool play) {
        if (!play && pendingSlide) pendingPath.clear();
        playing = play;
        if (!play && pendingUpdatePrompt) PostMessageW(window, updateMessage, 0, 0);
        updateFullscreen();
        setTip(2, playing ? pauseName : buttonNames[2], false);
        InvalidateRect(buttons[2], nullptr, FALSE);
        scheduleSlide();
    }
    void load(const std::wstring& selected, bool slideTransition = false, bool navigating = false,
              bool continuing = false) {
        if (selected.empty()) return;
        std::error_code ec;
        auto absolute = fs::absolute(selected, ec).lexically_normal();
        if (ec) absolute = selected;
        RECT view = viewport();
        DecodeJob target{absolute.wstring(), unsigned(std::max(1L, view.right)), unsigned(view.bottom)};
        const bool wasWaiting = !pendingPath.empty();
        pendingPath.clear();
        if (navigating && wasWaiting && target.path == path && hasImage()) {
            scheduleSlide(); // A→B→A before B was ready; A is still on screen.
            return;
        }
        bool inFlight = false;
        auto warmed = takePrepared(target, continuing, inFlight);
        if (inFlight) {
            pendingPath = target.path; // Subsequent arrows move from the requested entry.
            pendingSlide = slideTransition;
            pendingNavigation = navigating;
            KillTimer(window, slideTimer);
            return;
        }
        const auto wanted = neighborPaths(target.path);
        pruneNeighbors(wanted, target.width, target.height);
        holdSlideSurface = !warmed && canvas.dc && (hasImage() || holdSlideSurface);
        overviewRaster.reset();
        if (navigating) retainShown(path, wanted, target);
        if (!warmed || !warmed->animated) active->discard();
        request = std::move(target);
        path = request.path;
        auto parent = absolute.parent_path().wstring();
        if (directory != parent || (!navigating && followFolderSort)) {
            directory = std::move(parent);
            files.clear();
            folderOrder = {};
            deferredSteps = 0;
            refreshFolder();
        }
        if (!holdSlideSurface) SetWindowTextW(window, (absolute.filename().wstring() + L" | IV-Lite").c_str());
        KillTimer(window, frameTimer);
        KillTimer(window, slideTimer);
        KillTimer(window, detailTimer);
        tileRaster.reset();
        canvas.valid = false;
        shown = {};
        shownStamp.reset();
        tile.reset();
        tileRequest.reset();
        const std::wstring extension = absolute.extension().wstring();
        regionSupported = _wcsicmp(extension.c_str(), L".gif") && _wcsicmp(extension.c_str(), L".webp")
            && _wcsicmp(extension.c_str(), L".avif") && _wcsicmp(extension.c_str(), L".avifs");
        upcoming.reset();
        deadline = 0;
        animated = false;
        scale = Scale::automatic;
        updateScaleTip();
        offsetX = offsetY = 0;
        error.clear();
        if (warmed) present(std::move(*warmed));
        else active->queue.submit(request);
        InvalidateRect(window, nullptr, FALSE);
    }
    void openPicker() {
        std::wstring selected(32768, L'\0');
        OPENFILENAMEW of{sizeof(of)};
        of.hwndOwner = window;
        of.lpstrFile = selected.data();
        of.nMaxFile = static_cast<DWORD>(selected.size());
        of.lpstrFilter = filter;
        of.lpstrInitialDir = directory.empty() ? nullptr : directory.c_str();
        of.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_EXPLORER | OFN_NOCHANGEDIR;
        if (pendingSlide) pendingPath.clear();
        KillTimer(window, slideTimer);
        choosingFile = true;
        const bool chosen = GetOpenFileNameW(&of) != FALSE;
        choosingFile = false;
        if (chosen) {
            setPlaying(false);
            load(selected.c_str());
        } else scheduleSlide();
    }
    std::wstring adjacentPath(int steps, const std::wstring& from) const {
        const auto name = fs::path(from).filename().wstring();
        const auto begin = std::lower_bound(files.begin(), files.end(), name, [](const auto& a, const auto& b) {
            return StrCmpLogicalW(a.c_str(), b.c_str()) < 0;
        });
        auto it = files.end();
        for (auto candidate = begin; candidate != files.end() && StrCmpLogicalW(candidate->c_str(), name.c_str()) == 0; ++candidate) {
            if (*candidate == name) { it = candidate; break; }
            if (it == files.end() && _wcsicmp(candidate->c_str(), name.c_str()) == 0) it = candidate;
        }
        const auto current = static_cast<size_t>(it - files.begin());
        return (fs::path(directory) / files[folderOrder.adjacent(current, steps, files.size())]).wstring();
    }
    void navigate(int steps, bool slideTransition = false) {
        if (scanning) {
            deferredSteps = std::clamp(deferredSteps + steps, -10000, 10000);
            return;
        }
        if (files.size() < 2) {
            scheduleSlide();
            return;
        }
        lastDirection = steps < 0 ? -1 : 1;
        load(adjacentPath(steps, pendingPath.empty() ? path : pendingPath), slideTransition, true);
    }
    bool requestTile() {
        const RECT view = viewport();
        const double z = zoom(), sampling = std::min(z, 1.0);
        const double cx = shown.sourceWidth * 0.5 - offsetX / z;
        const double cy = shown.sourceHeight * 0.5 - offsetY / z;
        auto regionFor = [&](double margin) {
            const double halfW = view.right * margin / (2*z), halfH = view.bottom * margin / (2*z);
            const auto x = unsigned(std::max(0.0, std::floor(cx-halfW)));
            const auto y = unsigned(std::max(0.0, std::floor(cy-halfH)));
            const auto right = unsigned(std::min(double(shown.sourceWidth), std::ceil(cx+halfW)));
            const auto bottom = unsigned(std::min(double(shown.sourceHeight), std::ceil(cy+halfH)));
            return iv::Region{x, y, right-x, bottom-y};
        };
        const auto visible = regionFor(1.0);
        auto covers = [&](iv::Region area, unsigned rasterW, unsigned rasterH) {
            return area.x <= visible.x && area.y <= visible.y &&
                area.x + area.width >= visible.x + visible.width && area.y + area.height >= visible.y + visible.height &&
                rasterW + 1 >= sampling*area.width && rasterH + 1 >= sampling*area.height;
        };
        // Remember the requested density: low-memory devices can return a smaller
        // tile, and retrying the same rectangle cannot produce additional detail.
        if (tile && covers(*tile->area, tileTargetWidth, tileTargetHeight)) {
            if (tileRequest && !covers(*tileRequest->area, tileRequest->width, tileRequest->height))
                tileRequest.reset();
            return true;
        }
        // Let an in-flight pan request finish. Superseding it on every move can
        // starve visible detail when a decoder takes longer than one pointer event.
        if (tileRequest && (dragging || covers(*tileRequest->area, tileRequest->width, tileRequest->height))) return true;
        // Decode a small margin so dragging can move immediately within the tile.
        const auto area = regionFor(1.25);
        if (uint64_t(area.width)*area.height > 64ULL*1024*1024) return false;
        tileRequest = DecodeJob{path, unsigned(std::max(1.0, std::ceil(area.width*sampling))),
            unsigned(std::max(1.0, std::ceil(area.height*sampling))), false, area};
        active->queue.submit(*tileRequest);
        return true;
    }
    void detail() {
        if (!hasImage() || animated || IsIconic(window)) return;
        const double z = std::min(1.0, zoom());
        const bool lacksDetail = shown.width + 1 < z*shown.sourceWidth || shown.height + 1 < z*shown.sourceHeight;
        if (regionSupported && lacksDetail && zoom() > fitZoom() * 1.01 && requestTile()) return;
        if (tile || tileRequest) {
            tileRaster.reset();
            canvas.valid = false;
            tile.reset();
            tileRequest.reset();
            RECT view = viewport();
            InvalidateRect(window, &view, FALSE);
        }
        unsigned width = unsigned(std::clamp(std::ceil(z * shown.sourceWidth), 1.0, 8192.0));
        unsigned height = unsigned(std::clamp(std::ceil(z * shown.sourceHeight), 1.0, 8192.0));
        if (width == request.width && height == request.height) return;
        // Hysteresis avoids reopening on tiny resizes, or when already at source detail.
        const bool grow = width > shown.width * 1.12 || height > shown.height * 1.12;
        const bool shrink = width * 2 < shown.width && height * 2 < shown.height;
        if (!grow && !shrink) return;
        KillTimer(window, frameTimer);
        upcoming.reset();
        deadline = 0;
        request = {path, width, height, false};
        active->queue.submit(request);
    }
    void scaleTo(Scale mode, double value = 1, const POINT* pivot = nullptr) {
        if (!hasImage()) return;
        RECT view = viewport();
        const double old = zoom();
        scale = mode;
        customZoom = value;
        if (pivot) {
            const double ratio = zoom() / old;
            const double x = pivot->x - view.right * 0.5, y = pivot->y - view.bottom * 0.5;
            offsetX = x - (x - offsetX) * ratio;
            offsetY = y - (y - offsetY) * ratio;
        } else offsetX = offsetY = 0;
        clampPan();
        InvalidateRect(window, &view, FALSE);
        updateScaleTip();
        if (!animated) SetTimer(window, detailTimer, 120, nullptr);
    }
    void scheduleAnimation(UINT delay) {
        deadline = GetTickCount64() + delay;
        SetTimer(window, frameTimer, delay, nullptr);
        if (!upcoming && !advancePending) {
            auto next = request;
            next.advance = true;
            active->queue.submit(std::move(next));
            advancePending = true;
        }
    }
    void present(Decoded result) {
        const bool first = !hasImage();
        const bool sameAnimation = animated && result.animated &&
            shown.sourceWidth == result.image.sourceWidth && shown.sourceHeight == result.image.sourceHeight;
        overviewRaster.reset();
        shown = std::move(result.image);
        animated = result.animated;
        shownStamp = animated ? std::nullopt : result.stamp;
        if (first) updateScaleTip();
        clampPan();
        RECT view = viewport();
        const double z = zoom();
        if (sameAnimation && canvas.valid && canvas.size.cx == view.right && canvas.size.cy == view.bottom &&
            canvas.background == canvasColor() && canvas.zoom == z && canvas.panX == offsetX && canvas.panY == offsetY) {
            // The margins remain valid, including across coalesced frame notifications.
            const double w = shown.sourceWidth * z, h = shown.sourceHeight * z;
            const double x = (view.right - w) / 2 + offsetX, y = (view.bottom - h) / 2 + offsetY;
            canvas.frameDamage = {LONG(std::max(0.0, std::floor(x))), LONG(std::max(0.0, std::floor(y))),
                LONG(std::min(double(view.right), std::ceil(x+w))), LONG(std::min(double(view.bottom), std::ceil(y+h)))};
            InvalidateRect(window, &canvas.frameDamage, FALSE);
        } else {
            canvas.valid = false;
            InvalidateRect(window, &view, FALSE);
        }
        if (first) {
            scheduleSlide();
            if (!animated) SetTimer(window, detailTimer, 150, nullptr);
        }
        pausedFrameDelay = 0;
        advancePending = false;
        if (animated) {
            const UINT delay = std::clamp(shown.delayMs, 10U, 600000U);
            if (minimized) pausedFrameDelay = delay;
            else scheduleAnimation(delay);
        }
    }
    void frameReady() {
        auto result = active->queue.collect();
        if (!result) return;
        advancePending = false;
        if (holdSlideSurface) {
            holdSlideSurface = false;
            SetWindowTextW(window, (fs::path(path).filename().wstring() + L" | IV-Lite").c_str());
        }
        if (result->area) {
            if (!tileRequest) return;
            tileTargetWidth = tileRequest->width;
            tileTargetHeight = tileRequest->height;
            tileRequest.reset();
            if (result->image.pixels.empty() || !result->error.empty()) {
                regionSupported = false;
                detail();
            } else if (result->image.sourceWidth != shown.sourceWidth || result->image.sourceHeight != shown.sourceHeight) {
                load(path); // The file changed on disk since its overview was read.
            } else {
                tileRaster.reset();
                canvas.valid = false;
                tile = std::move(*result);
                RECT view = viewport();
                InvalidateRect(window, &view, FALSE);
                if (dragging) SetTimer(window, detailTimer, 60, nullptr);
            }
            return;
        }
        if (!result->error.empty()) {
            KillTimer(window, frameTimer);
            animated = false;
            deadline = 0;
            error = std::move(result->error);
            if (!hasImage()) scheduleSlide();
            InvalidateRect(window, nullptr, FALSE);
        } else if ((animated && minimized) || (deadline && GetTickCount64() < deadline)) {
            upcoming = std::move(*result);
        } else {
            KillTimer(window, frameTimer);
            deadline = 0;
            present(std::move(*result));
        }
    }
    void checkAutomatically() {
        // Multiple Explorer windows share a single daily check for this Windows user.
        HANDLE gate = CreateMutexW(nullptr, FALSE, L"Local\\IV-Lite-AutomaticUpdateCheck");
        if (!gate) return;
        const DWORD lock = WaitForSingleObject(gate, 0);
        if (lock == WAIT_OBJECT_0 || lock == WAIT_ABANDONED) {
            const auto now = static_cast<DWORD>(std::time(nullptr));
            const auto last = readSetting(L"LastUpdateCheck", 0);
            if ((now < last || now - last >= 86400) && updater.check()) {
                writeSetting(L"LastUpdateCheck", now);
                promptedUpdate = false;
            }
            ReleaseMutex(gate);
        }
        CloseHandle(gate);
    }
    void checkManually(HWND dialog) {
        updateDialog = dialog;
        if (installingUpdate) return;
        const auto current = updater.snapshot().status;
        if (current == iv::UpdateStatus::downloading || current == iv::UpdateStatus::ready) {
            iv::setUpdateStatus(dialog, L"正在准备安装更新…", true);
            return;
        }
        promptedUpdate = false;
        pendingUpdatePrompt = false;
        if (current != iv::UpdateStatus::checking && updater.check())
            writeSetting(L"LastUpdateCheck", static_cast<DWORD>(std::time(nullptr)));
    }
    void updateChanged() {
        const auto state = updater.snapshot();
        const HWND dialog = updateDialog && IsWindow(updateDialog) ? updateDialog : nullptr;
        switch (state.status) {
        case iv::UpdateStatus::current: {
            pendingUpdatePrompt = false;
            const auto message = L"当前已是最新版本（" + state.version + L"）。";
            if (dialog) iv::setUpdateStatus(dialog, message.c_str(), false);
            break;
        }
        case iv::UpdateStatus::available: {
            if (promptedUpdate) break;
            if (!dialog && (playing || settingsOpen || window != GetForegroundWindow())) {
                pendingUpdatePrompt = true;
                break;
            }
            pendingUpdatePrompt = false;
            promptedUpdate = true;
            const auto title = L"发现新版本 " + state.version;
            if (dialog) iv::setUpdateStatus(dialog, title.c_str(), false);
            const auto message = title + L"。现在下载并安装吗？安装完成后将重新打开 IV-Lite。";
            if (MessageBoxW(dialog ? dialog : window, message.c_str(), L"IV-Lite 更新",
                            MB_YESNO | MB_ICONQUESTION) == IDYES) {
                requestedInstall = updater.download();
                if (dialog && requestedInstall) iv::setUpdateStatus(dialog, L"正在下载安装包…", true);
            }
            break;
        }
        case iv::UpdateStatus::downloading:
            if (dialog) iv::setUpdateStatus(dialog, L"正在下载安装包…", true);
            break;
        case iv::UpdateStatus::ready:
            if (!installingUpdate && updater.launch()) {
                installingUpdate = true;
                if (dialog) SendMessageW(dialog, WM_CLOSE, 0, 0);
                PostMessageW(window, WM_CLOSE, 0, 0);
            }
            break;
        case iv::UpdateStatus::failed:
            pendingUpdatePrompt = false;
            if (dialog) iv::setUpdateStatus(dialog, state.error.c_str(), false);
            else if (requestedInstall)
                MessageBoxW(window, state.error.c_str(), L"IV-Lite 更新", MB_OK | MB_ICONWARNING);
            requestedInstall = false;
            break;
        default: break;
        }
    }
    void openSettings() {
        if (settingsOpen) return;
        settingsOpen = true;
        if (pendingSlide) pendingPath.clear();
        if (pendingPath.empty()) dropNeighbors();
        KillTimer(window, slideTimer);
        iv::Settings values{static_cast<unsigned>(seconds), static_cast<unsigned>(theme),
                            fullscreenSlideshow, followFolderSort};
        if (iv::showSettings(window, values, [this](HWND dialog) { checkManually(dialog); })) {
            seconds = static_cast<int>(values.intervalSeconds);
            theme = static_cast<Theme>(values.theme);
            fullscreenSlideshow = values.fullscreenSlideshow;
            writeSetting(L"Interval", seconds);
            writeSetting(L"Theme", static_cast<DWORD>(theme));
            writeSetting(L"FullscreenSlideshow", fullscreenSlideshow);
            writeSetting(L"FollowFolderSort", values.followFolderSort);
            if (followFolderSort != values.followFolderSort) {
                followFolderSort = values.followFolderSort;
                refreshFolder();
            }
            applyTheme();
            updateFullscreen();
        }
        updateDialog = nullptr;
        settingsOpen = false;
        if (pendingUpdatePrompt) PostMessageW(window, updateMessage, 0, 0);
        scheduleSlide();
    }
    void command(int id) {
        switch (id) {
        case actualButton: scaleTo(buttonSelectsFit ? Scale::fit : Scale::actual); break;
        case prevButton: navigate(-1); break;
        case slideButton:
            if (path.empty()) openPicker();
            else setPlaying(!playing);
            break;
        case nextButton: navigate(1); break;
        case settingsButton: openSettings(); break;
        }
    }
    LRESULT handle(UINT msg, WPARAM wp, LPARAM lp) {
        switch (msg) {
        case WM_CREATE: {
            dpi = GetDpiForWindow(window);
            DWORD savedTheme = readSetting(L"Theme", 0);
            theme = savedTheme <= 2 ? static_cast<Theme>(savedTheme) : Theme::system;
            auto savedInterval = static_cast<int>(readSetting(L"Interval", 3));
            seconds = std::find(intervals.begin(), intervals.end(), savedInterval) == intervals.end() ? 3 : savedInterval;
            fullscreenSlideshow = readSetting(L"FullscreenSlideshow", 0) != 0;
            followFolderSort = readSetting(L"FollowFolderSort", iv::Settings{}.followFolderSort) != 0;
            createControls();
            updateFonts();
            applyTheme();
            DragAcceptFiles(window, TRUE);
            updater.attach(window, updateMessage);
            SetTimer(window, updateTimer, 2000, nullptr);
            active->thread = std::thread(&Viewer::decodeLoop, this, active);
            scannerThread = std::thread(&Viewer::scanLoop, this);
            return 0;
        }
        case WM_PAINT: {
            PAINTSTRUCT ps{};
            HDC dc = BeginPaint(window, &ps);
            paint(dc);
            EndPaint(window, &ps);
            return 0;
        }
        case WM_PRINTCLIENT:
            paint(reinterpret_cast<HDC>(wp));
            return 0;
        case WM_ERASEBKGND: return 1;
        case WM_DRAWITEM: {
            auto item = reinterpret_cast<DRAWITEMSTRUCT*>(lp);
            if (item->CtlType == ODT_BUTTON) { drawButton(*item); return TRUE; }
            break;
        }
        case WM_SETTINGCHANGE: case WM_THEMECHANGED: applyTheme(); return 0;
        case WM_DPICHANGED: {
            dpi = HIWORD(wp);
            updateFonts();
            auto r = reinterpret_cast<RECT*>(lp);
            SetWindowPos(window, nullptr, r->left, r->top, r->right-r->left, r->bottom-r->top,
                SWP_NOZORDER | SWP_NOACTIVATE);
            layout();
            return 0;
        }
        case WM_GETMINMAXINFO: {
            auto mm = reinterpret_cast<MINMAXINFO*>(lp);
            mm->ptMinTrackSize = {px(310), px(220)};
            return 0;
        }
        case WM_SIZE:
            dropNeighbors();
            KillTimer(window, prefetchTimer);
            minimized = wp == SIZE_MINIMIZED;
            if (minimized) {
                if (animated && !pausedFrameDelay) {
                    const auto now = GetTickCount64();
                    pausedFrameDelay = deadline > now ? UINT(deadline - now) : 1;
                    deadline = 0;
                    KillTimer(window, frameTimer);
                }
            } else {
                if (animated && pausedFrameDelay) scheduleAnimation(std::exchange(pausedFrameDelay, 0u));
                SetTimer(window, prefetchTimer, 120, nullptr);
                layout();
                InvalidateRect(window, nullptr, FALSE);
                if (trackWindowState && !fullscreen && (wp == SIZE_RESTORED || wp == SIZE_MAXIMIZED))
                    windowedMaximized = wp == SIZE_MAXIMIZED;
                if (hasImage()) {
                    updateScaleTip();
                    if (!animated) SetTimer(window, detailTimer, 180, nullptr);
                }
            }
            return 0;
        case WM_LBUTTONDBLCLK:
            if (!hasImage()) openPicker();
            return 0;
        case WM_LBUTTONDOWN: {
            SetFocus(window);
            const auto view = viewport();
            if (hasImage() && GET_Y_LPARAM(lp) < view.bottom
                && (shown.sourceWidth*zoom() > view.right || shown.sourceHeight*zoom() > view.bottom)) {
                dragging = true;
                dragStart = {GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
                nextPanDetail = 0;
                SetCapture(window);
            }
            return 0;
        }
        case WM_MOUSEMOVE:
            if (dragging) {
                const POINT p{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
                const double previousX = offsetX, previousY = offsetY;
                offsetX += p.x - dragStart.x;
                offsetY += p.y - dragStart.y;
                dragStart = p;
                clampPan();
                if (previousX == offsetX && previousY == offsetY) return 0;
                RECT view = viewport();
                InvalidateRect(window, &view, FALSE);
                if (regionSupported && !animated && GetTickCount64() >= nextPanDetail) {
                    nextPanDetail = GetTickCount64() + 65;
                    detail();
                }
            }
            return 0;
        case WM_LBUTTONUP:
            if (dragging) ReleaseCapture();
            return 0;
        case WM_CAPTURECHANGED:
            if (dragging) {
                dragging = false;
                if (regionSupported && !animated) SetTimer(window, detailTimer, 15, nullptr);
            }
            return 0;
        case WM_MOUSEWHEEL: {
            if (hasImage()) {
                const double delta = double(GET_WHEEL_DELTA_WPARAM(wp)) / WHEEL_DELTA;
                const double current = zoom();
                const double next = std::clamp(current * std::pow(1.2, delta), minimumZoom(), 3.0);
                if (next == current) return 0;
                POINT p{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
                ScreenToClient(window, &p);
                Scale mode = Scale::custom;
                if (next == fitZoom()) mode = Scale::fit;
                else if (std::abs(next - 1.0) < 1e-6) mode = Scale::actual;
                scaleTo(mode, next, &p);
            }
            return 0;
        }
        case WM_APPCOMMAND: {
            // Windows translates a side-button release into one app command,
            // including clicks on child controls and mouse-driver Back/Forward commands.
            const auto cmd = GET_APPCOMMAND_LPARAM(lp);
            if (cmd == APPCOMMAND_BROWSER_BACKWARD || cmd == APPCOMMAND_BROWSER_FORWARD) {
                if (IsWindowEnabled(window)) navigate(cmd == APPCOMMAND_BROWSER_BACKWARD ? -1 : 1);
                return TRUE;
            }
            break;
        }
        case WM_COMMAND:
            if (HIWORD(wp) == BN_CLICKED) command(LOWORD(wp));
            return 0;
        case WM_DROPFILES: {
            auto drop = reinterpret_cast<HDROP>(wp);
            UINT length = DragQueryFileW(drop, 0, nullptr, 0);
            std::wstring file(length + 1, L'\0');
            if (length) DragQueryFileW(drop, 0, file.data(), length + 1);
            DragFinish(drop);
            if (length) { file.resize(length); setPlaying(false); load(file); }
            return 0;
        }
        case WM_ACTIVATEAPP:
            // Pick up sorting changes when returning from Explorer.
            if (wp && followFolderSort) refreshFolder();
            break;
        case WM_ACTIVATE:
            if (LOWORD(wp) != WA_INACTIVE && pendingUpdatePrompt) PostMessageW(window, updateMessage, 0, 0);
            break;
        case updateMessage: updateChanged(); return 0;
        case frameMessage: frameReady(); return 0;
        case prefetchMessage:
            if (!pendingPath.empty() && (!pendingSlide || (!settingsOpen && !choosingFile)) && !IsIconic(window))
                load(pendingPath, pendingSlide, pendingNavigation, true);
            else if (pendingPath.empty()) prepareNeighbors();
            return 0;
        case folderMessage:
            if (auto items = scan.collect()) {
                files = std::move(items->files);
                folderOrder = std::move(items->order);
                scanning = false;
                if (deferredSteps) navigate(std::exchange(deferredSteps, 0));
                else prepareNeighbors();
            }
            return 0;
        case WM_TIMER:
            if (wp == updateTimer) {
                SetTimer(window, updateTimer, 3600000, nullptr);
                checkAutomatically();
                return 0;
            }
            if (wp == frameTimer) {
                if (minimized) return 0;
                const auto now = GetTickCount64();
                if (deadline > now) {
                    SetTimer(window, frameTimer, UINT(deadline - now), nullptr);
                    return 0;
                }
                KillTimer(window, frameTimer);
                if (upcoming) {
                    auto next = std::move(*upcoming);
                    upcoming.reset();
                    deadline = 0;
                    present(std::move(next));
                } else deadline = 0;
            } else if (wp == slideTimer) {
                KillTimer(window, slideTimer);
                if (playing && !settingsOpen && !choosingFile && pendingPath.empty()) navigate(1, true);
            } else if (wp == prefetchTimer) {
                KillTimer(window, prefetchTimer);
                if (!pendingPath.empty()) load(pendingPath, pendingSlide, pendingNavigation, true);
                else prepareNeighbors();
            } else if (wp == cacheTrimTimer) {
                if (!neighborBudget.withinBudget(iv::availableCacheMemory())) {
                    dropNeighbors();
                    if (!pendingPath.empty()) load(pendingPath, pendingSlide, pendingNavigation, true);
                }
            } else if (wp == detailTimer) {
                KillTimer(window, detailTimer);
                detail();
            }
            return 0;
        case WM_DESTROY:
            if (trackWindowState) writeSetting(L"Maximized", windowedMaximized);
            updater.stop();
            for (auto& lane : lanes) lane.stop();
            scan.stop();
            PostQuitMessage(0);
            return 0;
        }
        return DefWindowProcW(window, msg, wp, lp);
    }
    static LRESULT CALLBACK procedure(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
        auto self = reinterpret_cast<Viewer*>(GetWindowLongPtrW(h, GWLP_USERDATA));
        if (msg == WM_NCCREATE) {
            auto data = reinterpret_cast<CREATESTRUCTW*>(lp);
            self = static_cast<Viewer*>(data->lpCreateParams);
            self->window = h;
            SetWindowLongPtrW(h, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        }
        if (!self) return DefWindowProcW(h, msg, wp, lp);
        try { return self->handle(msg, wp, lp); }
        catch (const std::exception&) {
            if (msg == WM_CREATE) return -1;
            MessageBeep(MB_ICONWARNING);
            return 0;
        }
    }
    bool shortcut(const MSG& msg) {
        if (msg.message != WM_KEYDOWN || (msg.hwnd != window && !IsChild(window, msg.hwnd))) return false;
        switch (msg.wParam) {
        case VK_ESCAPE: case VK_SPACE:
            if (fullscreen) { setPlaying(false); return true; }
            return false;
        case VK_LEFT: navigate(-1); return true;
        case VK_RIGHT: navigate(1); return true;
        case VK_UP: scaleTo(Scale::actual); return true;
        case VK_DOWN: scaleTo(Scale::fit); return true;
        case 'O':
            if (GetKeyState(VK_CONTROL) < 0) { openPicker(); return true; }
            return false;
        default: return false;
        }
    }
public:
    ~Viewer() {
        scan.stop();
        for (auto& lane : lanes) lane.stop();
        for (auto& lane : lanes) if (lane.thread.joinable()) lane.thread.join();
        if (scannerThread.joinable()) scannerThread.join();
        if (font) DeleteObject(font);
        if (heading) DeleteObject(heading);
    }
    int run(HINSTANCE app, int show, const std::wstring& first) {
        instance = app;
        WNDCLASSEXW wc{sizeof(wc)};
        wc.style = CS_DBLCLKS;
        wc.lpfnWndProc = procedure;
        wc.hInstance = app;
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.hIcon = LoadIconW(app, MAKEINTRESOURCEW(101));
        wc.hIconSm = static_cast<HICON>(LoadImageW(app, MAKEINTRESOURCEW(101), IMAGE_ICON,
            GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), LR_SHARED));
        wc.lpszClassName = className;
        if (!RegisterClassExW(&wc)) return 1;
        dpi = GetDpiForSystem();
        RECT work{};
        SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
        int w = std::min(px(1060), int(work.right - work.left));
        int h = std::min(px(730), int(work.bottom - work.top));
        if (!CreateWindowExW(WS_EX_CONTROLPARENT, className, L"IV-Lite", WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN,
                CW_USEDEFAULT, CW_USEDEFAULT, w, h, nullptr, nullptr, app, this)) return 1;
        windowedMaximized = readSetting(L"Maximized", 0) != 0;
        const bool ordinaryLaunch = show == SW_SHOWNORMAL || show == SW_SHOW || show == SW_SHOWDEFAULT;
        const int initialShow = ordinaryLaunch && windowedMaximized ? SW_SHOWMAXIMIZED : show;
        ShowWindow(window, initialShow);
        // Explorer can provide STARTUPINFO that overrides the first ShowWindow.
        if (initialShow == SW_SHOWMAXIMIZED && !IsZoomed(window)) ShowWindow(window, SW_SHOWMAXIMIZED);
        if (IsWindowVisible(window) && !IsIconic(window)) windowedMaximized = IsZoomed(window) != FALSE;
        trackWindowState = true;
        if (!first.empty()) load(first);
        UpdateWindow(window);
        MSG msg{};
        while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
            if (shortcut(msg)) continue;
            if ((msg.message == WM_KEYDOWN && msg.wParam == VK_TAB) && IsDialogMessageW(window, &msg)) continue;
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        return static_cast<int>(msg.wParam);
    }
};
}

int WINAPI wWinMain(HINSTANCE app, HINSTANCE, LPWSTR, int show) {
    INITCOMMONCONTROLSEX controls{sizeof(controls), ICC_STANDARD_CLASSES | ICC_WIN95_CLASSES};
    InitCommonControlsEx(&controls);
    const HRESULT com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    GdiplusStartupInput options;
    ULONG_PTR token{};
    if (GdiplusStartup(&token, &options, nullptr) != Ok) return 1;
    BufferedPaintInit();
    int argc{};
    auto argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    std::wstring file = argv && argc > 1 ? argv[1] : L"";
    if (argv) LocalFree(argv);
    int exitCode = 1;
    try {
        Viewer viewer;
        exitCode = viewer.run(app, show, file);
    } catch (const std::exception&) {
        MessageBoxW(nullptr, L"无法初始化查看器。请关闭部分程序后重试。", L"IV-Lite", MB_ICONERROR);
    }
    BufferedPaintUnInit();
    GdiplusShutdown(token);
    if (SUCCEEDED(com)) CoUninitialize();
    return exitCode;
}
