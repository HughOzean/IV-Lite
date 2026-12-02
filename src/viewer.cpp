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
constexpr UINT frameMessage = WM_APP + 1, folderMessage = WM_APP + 2;
constexpr UINT_PTR frameTimer = 1, slideTimer = 2, detailTimer = 3;
constexpr int actualButton = 201, prevButton = 202, slideButton = 203, nextButton = 204, settingsButton = 205;
constexpr wchar_t settingsKey[] = L"Software\\IV-Lite";
constexpr wchar_t filter[] =
    L"图片文件\0*.jpg;*.jpeg;*.jfif;*.png;*.gif;*.bmp;*.dib;*.tif;*.tiff;*.ico;*.wdp;*.jxr;*.webp;*.avif;*.avifs\0所有文件\0*.*\0";
constexpr std::array<int, 6> intervals{1, 2, 3, 5, 10, 30};
constexpr std::array<const wchar_t*, 5> buttonNames{L"实际大小 (↑)", L"上一张 (←)", L"播放幻灯片", L"下一张 (→)", L"设置"};
constexpr wchar_t pauseName[] = L"暂停幻灯片";
enum class Theme : DWORD { system, light, dark };
enum class Scale { fit, actual, custom };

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
};
struct Decoded {
    iv::Frame image;
    bool animated{};
    std::wstring error;
    std::optional<iv::Region> area;
};
std::wstring errorText(const char* text) {
    const int n = MultiByteToWideChar(CP_UTF8, 0, text, -1, nullptr, 0);
    if (n <= 1) return L"文件可能已损坏，或所需内存超出限制。";
    std::wstring result(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text, -1, result.data(), n);
    result.pop_back();
    return result;
}

class Viewer {
    HWND window{}, tooltip{};
    std::array<HWND, 5> buttons{};
    HINSTANCE instance{};
    UINT dpi{96};
    HFONT font{}, heading{};
    Theme theme{Theme::system};
    int seconds{3};
    bool dark{}, playing{}, animated{}, dragging{};
    Scale scale{Scale::fit};
    double customZoom{1}, offsetX{}, offsetY{};
    POINT dragStart{};
    iv::Frame shown;
    std::optional<Decoded> upcoming, tile;
    std::optional<DecodeJob> tileRequest;
    bool regionSupported{};
    ULONGLONG deadline{};
    std::wstring path, directory, error;
    std::vector<std::wstring> files;
    bool scanning{};
    int deferredSteps{};
    DecodeJob request;
    Mailbox<DecodeJob, Decoded> decode;
    Mailbox<std::wstring, std::vector<std::wstring>> scan;
    std::thread decoderThread, scannerThread;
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
        r.bottom = std::max(1L, r.bottom - px(58));
        return r;
    }
    bool hasImage() const { return !shown.pixels.empty(); }
    double fitZoom() const {
        if (!hasImage()) return 1;
        RECT r = viewport();
        return std::min({3.0, double(r.right) / shown.sourceWidth, double(r.bottom) / shown.sourceHeight});
    }
    double zoom() const {
        if (scale == Scale::actual) return 1;
        if (scale == Scale::fit) return fitZoom();
        return std::clamp(customZoom, fitZoom(), 3.0);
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

    void decodeLoop() {
        HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        {
            std::unique_ptr<iv::Decoder> reader;
            DecodeJob job;
            uint64_t ticket{};
            while (decode.take(job, ticket)) {
                Decoded result;
                try {
                    if (FAILED(hr)) throw std::runtime_error("Cannot initialize the Windows imaging services.");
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
                        reader = iv::Decoder::open(job.path, job.width, job.height);
                    }
                    if (!reader->next(result.image)) {
                        if (!job.advance) throw std::runtime_error("The image has no readable frames.");
                        reader.reset();
                        reader = iv::Decoder::open(job.path, job.width, job.height);
                        if (!reader->next(result.image)) throw std::runtime_error("Empty animation.");
                    }
                    result.animated = reader->animated();
                    if (!result.animated || !decode.current(ticket)) reader.reset();
                } catch (const std::exception& ex) {
                    reader.reset();
                    result.error = errorText(ex.what());
                }
                decode.deliver(ticket, std::move(result), window, frameMessage);
            }
        }
        if (SUCCEEDED(hr)) CoUninitialize();
    }
    void scanLoop() {
        std::wstring dir;
        uint64_t ticket{};
        while (scan.take(dir, ticket)) {
            std::vector<std::wstring> list;
            try {
                std::error_code ec;
                fs::directory_iterator it(dir, fs::directory_options::skip_permission_denied, ec), end;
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
            scan.deliver(ticket, std::move(list), window, folderMessage);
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
    static LRESULT CALLBACK buttonProc(HWND child, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR, DWORD_PTR) {
        if (msg == WM_MOUSEMOVE) {
            TRACKMOUSEEVENT track{sizeof(track), TME_LEAVE, child, 0};
            TrackMouseEvent(&track);
            InvalidateRect(child, nullptr, FALSE);
        }
        if (msg == WM_MOUSELEAVE) InvalidateRect(child, nullptr, FALSE);
        return DefSubclassProc(child, msg, wp, lp);
    }
    void createControls() {
        tooltip = CreateWindowExW(WS_EX_TOPMOST, TOOLTIPS_CLASSW, nullptr, WS_POPUP | TTS_ALWAYSTIP | TTS_NOPREFIX,
            CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT, window, nullptr, instance, nullptr);
        SendMessageW(tooltip, TTM_SETDELAYTIME, TTDT_INITIAL, 420);
        for (size_t i = 0; i < buttons.size(); ++i) {
            buttons[i] = CreateWindowW(L"BUTTON", buttonNames[i], WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_OWNERDRAW,
                0, 0, 1, 1, window, reinterpret_cast<HMENU>(static_cast<UINT_PTR>(actualButton + i)), instance, nullptr);
            SetWindowSubclass(buttons[i], buttonProc, 1, 0);
            setTip(i, buttonNames[i], true);
        }
    }

    void drawButton(const DRAWITEMSTRUCT& item) const {
        Graphics g(item.hDC);
        g.Clear(Color(GetRValue(barColor()), GetGValue(barColor()), GetBValue(barColor())));
        g.SetSmoothingMode(SmoothingModeAntiAlias);
        const float side = float(item.rcItem.right - item.rcItem.left);
        g.ScaleTransform(side / 38.f, side / 38.f);
        POINT cursor{};
        GetCursorPos(&cursor);
        ScreenToClient(item.hwndItem, &cursor);
        bool hover = PtInRect(&item.rcItem, cursor) != FALSE;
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
    void drawRaster(Graphics& graphics, iv::Frame& frame, const iv::Region& area, const RECT& view) {
        const double z = zoom();
        const double centerX = (view.right - shown.sourceWidth * z) / 2 + offsetX;
        const double centerY = (view.bottom - shown.sourceHeight * z) / 2 + offsetY;
        const double left = centerX + area.x*z, top = centerY + area.y*z;
        const double w = area.width*z, h = area.height*z;
        const double x = std::max(0.0, left), y = std::max(0.0, top);
        const double visibleW = std::min(double(view.right), left+w) - x;
        const double visibleH = std::min(double(view.bottom), top+h) - y;
        if (visibleW <= 0 || visibleH <= 0) return;
        // Work in clipped viewport coordinates even for extreme panoramas.
        Bitmap bitmap(static_cast<INT>(frame.width), static_cast<INT>(frame.height),
            static_cast<INT>(frame.width * 4), PixelFormat32bppPARGB, frame.pixels.data());
        ImageAttributes attrs;
        attrs.SetWrapMode(WrapModeTileFlipXY);
        const double sx = frame.width / w, sy = frame.height / h;
        graphics.DrawImage(&bitmap, RectF(float(x), float(y), float(visibleW), float(visibleH)),
            float((x-left)*sx), float((y-top)*sy), float(visibleW*sx), float(visibleH*sy), UnitPixel, &attrs);
    }
    void paint(HDC dc) {
        RECT r{}, view = viewport();
        GetClientRect(window, &r);
        const int old = SaveDC(dc);
        IntersectClipRect(dc, 0, 0, view.right, view.bottom);
        // Combine background and transparent image in a single paint to prevent flashing.
        HDC buffered{};
        HPAINTBUFFER buffer = BeginBufferedPaint(dc, &view, BPBF_TOPDOWNDIB, nullptr, &buffered);
        HDC target = buffer && buffered ? buffered : dc;
        fillRect(target, view, canvasColor());
        if (hasImage()) {
            Graphics g(target);
            g.SetInterpolationMode(InterpolationModeBilinear);
            g.SetPixelOffsetMode(PixelOffsetModeHalf);
            drawRaster(g, shown, {0, 0, shown.sourceWidth, shown.sourceHeight}, view);
            if (tile) {
                // Replace the preview in this rectangle (including transparent pixels).
                const auto& area = *tile->area;
                const double z = zoom();
                const double x = (view.right - shown.sourceWidth * z) / 2 + offsetX + area.x*z;
                const double y = (view.bottom - shown.sourceHeight * z) / 2 + offsetY + area.y*z;
                GraphicsState state = g.Save();
                g.SetClip(RectF(float(x), float(y), float(area.width*z), float(area.height*z)));
                SolidBrush background(Color(GetRValue(canvasColor()), GetGValue(canvasColor()), GetBValue(canvasColor())));
                g.FillRectangle(&background, 0, 0, int(view.right), int(view.bottom));
                drawRaster(g, tile->image, area, view);
                g.Restore(state);
            }
        } else {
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
        }
        if (buffer) EndBufferedPaint(buffer, TRUE);
        RestoreDC(dc, old);
        RECT bar{0, view.bottom, r.right, r.bottom};
        fillRect(dc, bar, barColor());
        bar.bottom = bar.top + 1;
        fillRect(dc, bar, dark ? RGB(54, 58, 65) : RGB(218, 224, 232));
    }

    void scheduleSlide() {
        KillTimer(window, slideTimer);
        if (playing) SetTimer(window, slideTimer, seconds * 1000U, nullptr);
    }
    void setPlaying(bool play) {
        playing = play;
        setTip(2, playing ? pauseName : buttonNames[2], false);
        InvalidateRect(buttons[2], nullptr, FALSE);
        scheduleSlide();
    }
    void load(const std::wstring& selected) {
        if (selected.empty()) return;
        std::error_code ec;
        auto absolute = fs::absolute(selected, ec).lexically_normal();
        if (ec) absolute = selected;
        path = absolute.wstring();
        auto parent = absolute.parent_path().wstring();
        if (directory != parent) {
            directory = std::move(parent);
            files.clear();
            scanning = true;
            deferredSteps = 0;
            scan.submit(directory);
        }
        SetWindowTextW(window, (absolute.filename().wstring() + L" | IV-Lite").c_str());
        KillTimer(window, frameTimer);
        KillTimer(window, slideTimer);
        KillTimer(window, detailTimer);
        shown = {};
        tile.reset();
        tileRequest.reset();
        const std::wstring extension = absolute.extension().wstring();
        regionSupported = _wcsicmp(extension.c_str(), L".gif") && _wcsicmp(extension.c_str(), L".webp")
            && _wcsicmp(extension.c_str(), L".avif") && _wcsicmp(extension.c_str(), L".avifs");
        upcoming.reset();
        deadline = 0;
        animated = false;
        scale = Scale::fit;
        offsetX = offsetY = 0;
        error.clear();
        RECT view = viewport();
        request = {path, unsigned(std::max(1L, view.right)), unsigned(view.bottom), false};
        decode.submit(request);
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
        KillTimer(window, slideTimer);
        if (GetOpenFileNameW(&of)) {
            setPlaying(false);
            load(selected.c_str());
        } else scheduleSlide();
    }
    void navigate(int steps) {
        if (scanning) {
            deferredSteps = std::clamp(deferredSteps + steps, -10000, 10000);
            return;
        }
        if (files.size() < 2) {
            scheduleSlide();
            return;
        }
        auto name = fs::path(path).filename().wstring();
        auto it = std::find(files.begin(), files.end(), name);
        if (it == files.end())
            it = std::find_if(files.begin(), files.end(), [&](const auto& f) { return _wcsicmp(f.c_str(), name.c_str()) == 0; });
        auto count = static_cast<std::ptrdiff_t>(files.size());
        auto index = (it == files.end() ? (steps > 0 ? -1 : 0) : (it - files.begin()));
        index = ((index + steps) % count + count) % count;
        load((fs::path(directory) / files[static_cast<size_t>(index)]).wstring());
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
        if (tile && covers(*tile->area, tile->image.width, tile->image.height)) {
            if (tileRequest && !covers(*tileRequest->area, tileRequest->width, tileRequest->height))
                tileRequest.reset();
            return true;
        }
        if (tileRequest && covers(*tileRequest->area, tileRequest->width, tileRequest->height)) return true;
        // Decode a small margin so dragging can move immediately within the tile.
        const auto area = regionFor(1.25);
        if (uint64_t(area.width)*area.height > 64ULL*1024*1024) return false;
        tileRequest = DecodeJob{path, unsigned(std::max(1.0, std::ceil(area.width*sampling))),
            unsigned(std::max(1.0, std::ceil(area.height*sampling))), false, area};
        decode.submit(*tileRequest);
        return true;
    }
    void detail() {
        if (!hasImage() || IsIconic(window)) return;
        const double z = std::min(1.0, zoom());
        const bool lacksDetail = shown.width + 1 < z*shown.sourceWidth || shown.height + 1 < z*shown.sourceHeight;
        if (!animated && regionSupported && lacksDetail && zoom() > fitZoom() * 1.01 && requestTile()) return;
        if (tile || tileRequest) {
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
        decode.submit(request);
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
        SetTimer(window, detailTimer, 120, nullptr);
    }
    void present(Decoded result) {
        const bool first = !hasImage();
        shown = std::move(result.image);
        animated = result.animated;
        clampPan();
        RECT view = viewport();
        InvalidateRect(window, &view, FALSE);
        if (first) {
            scheduleSlide();
            SetTimer(window, detailTimer, 150, nullptr);
        }
        if (animated) {
            const UINT delay = std::clamp(shown.delayMs, 10U, 600000U);
            deadline = GetTickCount64() + delay;
            SetTimer(window, frameTimer, delay, nullptr);
            auto next = request;
            next.advance = true;
            decode.submit(std::move(next));
        }
    }
    void frameReady() {
        auto result = decode.collect();
        if (!result) return;
        if (result->area) {
            if (!tileRequest) return;
            tileRequest.reset();
            if (result->image.pixels.empty() || !result->error.empty()) {
                regionSupported = false;
                detail();
            } else if (result->image.sourceWidth != shown.sourceWidth || result->image.sourceHeight != shown.sourceHeight) {
                load(path); // The file changed on disk since its overview was read.
            } else {
                tile = std::move(*result);
                RECT view = viewport();
                InvalidateRect(window, &view, FALSE);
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
        } else if (deadline && GetTickCount64() < deadline) {
            upcoming = std::move(*result);
        } else {
            KillTimer(window, frameTimer);
            deadline = 0;
            present(std::move(*result));
        }
    }
    void settingsMenu() {
        // Standard Win32 menu retains keyboard navigation and accessibility.
        HMENU menu = CreatePopupMenu(), timing = CreatePopupMenu(), colors = CreatePopupMenu();
        for (size_t i = 0; i < intervals.size(); ++i) {
            std::wstring label = std::to_wstring(intervals[i]) + L" 秒";
            AppendMenuW(timing, MF_STRING | (seconds == intervals[i] ? MF_CHECKED : 0), 301 + i, label.c_str());
        }
        constexpr const wchar_t* names[] = {L"跟随系统", L"浅色", L"深色"};
        for (size_t i = 0; i < 3; ++i)
            AppendMenuW(colors, MF_STRING | (static_cast<size_t>(theme) == i ? MF_CHECKED : 0), 321 + i, names[i]);
        AppendMenuW(menu, MF_POPUP, reinterpret_cast<UINT_PTR>(timing), L"幻灯片停留时长");
        AppendMenuW(menu, MF_POPUP, reinterpret_cast<UINT_PTR>(colors), L"界面颜色");
        RECT anchor{};
        GetWindowRect(buttons[4], &anchor);
        KillTimer(window, slideTimer);
        const int id = TrackPopupMenuEx(menu, TPM_RETURNCMD | TPM_NONOTIFY | TPM_BOTTOMALIGN | TPM_CENTERALIGN,
            (anchor.left + anchor.right) / 2, anchor.top - px(4), window, nullptr);
        DestroyMenu(menu);
        if (id >= 301 && id < 301 + int(intervals.size())) {
            seconds = intervals[id - 301];
            writeSetting(L"Interval", seconds);
        } else if (id >= 321 && id <= 323) {
            theme = static_cast<Theme>(id - 321);
            writeSetting(L"Theme", static_cast<DWORD>(theme));
            applyTheme();
        }
        scheduleSlide();
    }
    void command(int id) {
        switch (id) {
        case actualButton: scaleTo(Scale::actual); break;
        case prevButton: navigate(-1); break;
        case slideButton:
            if (path.empty()) openPicker();
            else setPlaying(!playing);
            break;
        case nextButton: navigate(1); break;
        case settingsButton: settingsMenu(); break;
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
            createControls();
            updateFonts();
            applyTheme();
            DragAcceptFiles(window, TRUE);
            decoderThread = std::thread(&Viewer::decodeLoop, this);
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
            if (wp != SIZE_MINIMIZED) {
                layout();
                InvalidateRect(window, nullptr, FALSE);
                if (hasImage()) SetTimer(window, detailTimer, 180, nullptr);
            }
            return 0;
        case WM_LBUTTONDBLCLK:
            if (!hasImage()) openPicker();
            return 0;
        case WM_LBUTTONDOWN:
            SetFocus(window);
            if (hasImage() && GET_Y_LPARAM(lp) < viewport().bottom) {
                dragging = true;
                dragStart = {GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
                SetCapture(window);
            }
            return 0;
        case WM_MOUSEMOVE:
            if (dragging) {
                POINT p{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
                offsetX += p.x - dragStart.x;
                offsetY += p.y - dragStart.y;
                dragStart = p;
                clampPan();
                if (regionSupported && !animated) SetTimer(window, detailTimer, 90, nullptr);
                RECT r = viewport();
                InvalidateRect(window, &r, FALSE);
            }
            return 0;
        case WM_LBUTTONUP:
            if (dragging) ReleaseCapture();
            dragging = false;
            return 0;
        case WM_CAPTURECHANGED: dragging = false; return 0;
        case WM_MOUSEWHEEL: {
            if (hasImage()) {
                const double delta = double(GET_WHEEL_DELTA_WPARAM(wp)) / WHEEL_DELTA;
                const double next = std::clamp(zoom() * std::pow(1.2, delta), fitZoom(), 3.0);
                POINT p{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
                ScreenToClient(window, &p);
                scaleTo(next == fitZoom() ? Scale::fit : Scale::custom, next, &p);
            }
            return 0;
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
        case frameMessage: frameReady(); return 0;
        case folderMessage:
            if (auto items = scan.collect()) {
                files = std::move(*items);
                scanning = false;
                if (deferredSteps) navigate(std::exchange(deferredSteps, 0));
            }
            return 0;
        case WM_TIMER:
            if (wp == frameTimer) {
                KillTimer(window, frameTimer);
                if (upcoming) {
                    auto next = std::move(*upcoming);
                    upcoming.reset();
                    deadline = 0;
                    present(std::move(next));
                } else deadline = 0;
            } else if (wp == slideTimer) {
                KillTimer(window, slideTimer);
                if (playing) navigate(1);
            } else if (wp == detailTimer) {
                KillTimer(window, detailTimer);
                detail();
            }
            return 0;
        case WM_DESTROY:
            decode.stop();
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
        decode.stop(); scan.stop();
        if (decoderThread.joinable()) decoderThread.join();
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
        ShowWindow(window, show);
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
