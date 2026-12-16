#include "settings.h"

#include <dwmapi.h>
#include <shellapi.h>
#include <shlobj.h>
#include <uxtheme.h>

#include <algorithm>
#include <array>
#include <cwchar>
#include <string>

namespace iv {
namespace {

constexpr wchar_t className[] = L"IVLiteSettings";
constexpr wchar_t appKey[] = L"Software\\IV-Lite";
constexpr wchar_t capabilities[] = L"Software\\IV-Lite\\Capabilities";
constexpr wchar_t associations[] = L"Software\\IV-Lite\\Capabilities\\FileAssociations";
constexpr wchar_t progId[] = L"IV-Lite.Image";
constexpr wchar_t appClass[] = L"Software\\Classes\\Applications\\IV-Lite.exe";
constexpr unsigned intervalId = 401, themeId = 402, fullscreenId = 403, defaultsId = 404, formatId = 420;
constexpr unsigned intervalLabel = 451, themeLabel = 452, formatLabel = 453, formatHint = 454;
constexpr unsigned updateId = 405, followFolderSortId = 406, updateStatusId = 455;
constexpr int dialogWidth = 436, dialogHeight = 398;
constexpr std::array<unsigned, 6> intervals{1, 2, 3, 5, 10, 30};
constexpr std::array<const wchar_t*, 3> themes{L"跟随系统", L"浅色", L"深色"};
constexpr std::array<const wchar_t*, 15> extensions{
    L".jpg", L".jpeg", L".jfif", L".png", L".gif", L".bmp", L".dib", L".tif",
    L".tiff", L".ico", L".wdp", L".jxr", L".webp", L".avif", L".avifs"};

std::wstring readString(const wchar_t* key, const wchar_t* name) {
    DWORD size{};
    if (RegGetValueW(HKEY_CURRENT_USER, key, name, RRF_RT_REG_SZ, nullptr, nullptr, &size) != ERROR_SUCCESS)
        return {};
    std::wstring value(size / sizeof(wchar_t) + 1, L'\0');
    if (RegGetValueW(HKEY_CURRENT_USER, key, name, RRF_RT_REG_SZ, nullptr, value.data(), &size) != ERROR_SUCCESS)
        return {};
    value.resize(std::wcslen(value.c_str()));
    return value;
}

DWORD registeredFormats() {
    DWORD mask = 0;
    for (size_t i = 0; i < extensions.size(); ++i)
        if (_wcsicmp(readString(associations, extensions[i]).c_str(), progId) == 0)
            mask |= 1u << i;
    return mask;
}

std::wstring viewerPath() {
    auto installed = readString(appKey, L"InstallPath");
    if (!installed.empty()) {
        installed += L"\\IV-Lite.exe";
        const DWORD attr = GetFileAttributesW(installed.c_str());
        if (attr != INVALID_FILE_ATTRIBUTES && !(attr & FILE_ATTRIBUTE_DIRECTORY)) return installed;
    }
    std::wstring exe(32768, L'\0');
    DWORD length = GetModuleFileNameW(nullptr, exe.data(), static_cast<DWORD>(exe.size()));
    if (!length || length >= exe.size()) return {};
    exe.resize(length);
    return exe;
}

LSTATUS putString(const std::wstring& key, const wchar_t* name, const std::wstring& value) {
    return RegSetKeyValueW(HKEY_CURRENT_USER, key.c_str(), name, REG_SZ, value.c_str(),
                           static_cast<DWORD>((value.size() + 1) * sizeof(wchar_t)));
}

LSTATUS removeValue(const std::wstring& key, const wchar_t* name) {
    LSTATUS result = RegDeleteKeyValueW(HKEY_CURRENT_USER, key.c_str(), name);
    return (result == ERROR_FILE_NOT_FOUND || result == ERROR_PATH_NOT_FOUND) ? ERROR_SUCCESS : result;
}

// Register IV-Lite as a candidate. Windows owns the user's current default.
LSTATUS registerFormats(DWORD mask) {
    const auto exe = viewerPath();
    if (exe.empty()) return ERROR_FILE_NOT_FOUND;
    const std::wstring command = L"\"" + exe + L"\" \"%1\"";
    const std::wstring icon = L"\"" + exe + L"\",0";
    const std::wstring app = appClass;
    const std::wstring type = std::wstring(L"Software\\Classes\\") + progId;
    struct Entry { std::wstring key; const wchar_t* name; std::wstring value; };
    const Entry identity[] = {
        {type, nullptr, L"IV-Lite Image"}, {type + L"\\DefaultIcon", nullptr, icon},
        {type + L"\\shell\\open\\command", nullptr, command},
        {app, L"FriendlyAppName", L"IV-Lite"}, {app + L"\\DefaultIcon", nullptr, icon},
        {app + L"\\shell\\open\\command", nullptr, command},
        {capabilities, L"ApplicationName", L"IV-Lite"}, {capabilities, L"ApplicationIcon", icon},
        {capabilities, L"ApplicationDescription", L"IV-Lite 图片查看器"},
        {L"Software\\RegisteredApplications", L"IV-Lite", capabilities}
    };
    for (const auto& entry : identity) {
        const auto status = putString(entry.key, entry.name, entry.value);
        if (status != ERROR_SUCCESS) return status;
    }
    const auto supported = app + L"\\SupportedTypes";
    for (size_t i = 0; i < extensions.size(); ++i) {
        const auto* ext = extensions[i];
        const auto openWith = std::wstring(L"Software\\Classes\\") + ext + L"\\OpenWithProgids";
        LSTATUS status;
        if (mask & (1u << i)) {
            status = putString(associations, ext, progId);
            if (status == ERROR_SUCCESS) status = putString(supported, ext, L"");
            if (status == ERROR_SUCCESS)
                status = RegSetKeyValueW(HKEY_CURRENT_USER, openWith.c_str(), progId, REG_NONE, nullptr, 0);
        } else {
            status = removeValue(associations, ext);
            if (status == ERROR_SUCCESS) status = removeValue(supported, ext);
            if (status == ERROR_SUCCESS) status = removeValue(openWith, progId);
        }
        if (status != ERROR_SUCCESS) return status;
    }
    return RegSetKeyValueW(HKEY_CURRENT_USER, appKey, L"AssociationMask", REG_DWORD, &mask, sizeof(mask));
}

void openSystemDefaults(HWND owner) {
    OSVERSIONINFOEXW minimum{sizeof(minimum)};
    minimum.dwBuildNumber = 22000;
    DWORDLONG condition = VerSetConditionMask(0, VER_BUILDNUMBER, VER_GREATER_EQUAL);
    auto launch = [&](const wchar_t* uri) {
        return reinterpret_cast<INT_PTR>(ShellExecuteW(owner, L"open", uri, nullptr, nullptr, SW_SHOWNORMAL)) > 32;
    };
    if (VerifyVersionInfoW(&minimum, VER_BUILDNUMBER, condition) &&
        launch(L"ms-settings:defaultapps?registeredAppUser=IV-Lite")) return;
    if (launch(L"ms-settings:defaultapps")) return;
    MessageBoxW(owner, L"请打开 Windows“设置 → 应用 → 默认应用”，搜索 IV-Lite 或目标扩展名。",
                L"Windows 默认应用", MB_OK | MB_ICONINFORMATION);
}

class SettingsWindow {
    HWND owner, window{};
    Settings& settings;
    const UpdateCheck& onCheck;
    UINT dpi = 96;
    HFONT font{}, heading{};
    HBRUSH panelBrush{}, fieldBrush{};
    COLORREF panel{}, field{}, text{}, secondary{};
    bool dark{}, highContrast{}, committed{}, launchDefaults{};
    DWORD initialMask{};
    int scroll{};

    int px(int value) const { return MulDiv(value, dpi, 96); }
    HWND item(unsigned id) const { return GetDlgItem(window, id); }
    bool checked(unsigned id) const { return IsDlgButtonChecked(window, id) == BST_CHECKED; }
    int selection(unsigned id) const { return static_cast<int>(SendMessageW(item(id), CB_GETCURSEL, 0, 0)); }

    HWND add(unsigned id, const wchar_t* kind, const wchar_t* label, DWORD style) {
        return CreateWindowExW(0, kind, label, WS_CHILD | WS_VISIBLE | style, 0, 0, 1, 1,
            window, reinterpret_cast<HMENU>(static_cast<UINT_PTR>(id)), GetModuleHandleW(nullptr), nullptr);
    }

    bool createControls() {
        const DWORD combo = WS_TABSTOP | CBS_DROPDOWNLIST | CBS_HASSTRINGS | CBS_OWNERDRAWFIXED | WS_VSCROLL;
        const DWORD check = WS_TABSTOP | BS_AUTOCHECKBOX;
        if (!add(intervalLabel, L"STATIC", L"幻灯片停留时间", SS_LEFT) ||
            !add(intervalId, L"COMBOBOX", L"", combo) ||
            !add(themeLabel, L"STATIC", L"界面颜色", SS_LEFT) ||
            !add(themeId, L"COMBOBOX", L"", combo) ||
            !add(fullscreenId, L"BUTTON", L"全屏播放幻灯片", check) ||
            !add(followFolderSortId, L"BUTTON", L"遵守文件夹排序规则", check) ||
            !add(formatLabel, L"STATIC", L"默认打开的格式", SS_LEFT) ||
            !add(formatHint, L"STATIC", L"勾选要关联的格式，再到 Windows 设置确认默认应用。", SS_LEFT))
            return false;
        initialMask = registeredFormats();
        for (size_t i = 0; i < extensions.size(); ++i) {
            unsigned id = formatId + static_cast<unsigned>(i);
            if (!add(id, L"BUTTON", extensions[i], check)) return false;
            CheckDlgButton(window, id, initialMask & (1u << i) ? BST_CHECKED : BST_UNCHECKED);
        }
        if (!add(updateId, L"BUTTON", L"检查更新", WS_TABSTOP | BS_OWNERDRAW) ||
            !add(updateStatusId, L"STATIC", L"", SS_LEFT | SS_NOPREFIX) ||
            !add(defaultsId, L"BUTTON", L"保存并打开默认应用", WS_TABSTOP | BS_OWNERDRAW) ||
            !add(IDOK, L"BUTTON", L"保存", WS_TABSTOP | BS_OWNERDRAW) ||
            !add(IDCANCEL, L"BUTTON", L"取消", WS_TABSTOP | BS_OWNERDRAW)) return false;
        if (!onCheck) EnableWindow(item(updateId), FALSE);
        size_t current = 2;
        for (size_t i = 0; i < intervals.size(); ++i) {
            auto label = std::to_wstring(intervals[i]) + L" 秒";
            SendMessageW(item(intervalId), CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(label.c_str()));
            if (intervals[i] == settings.intervalSeconds) current = i;
        }
        for (const auto* name : themes)
            SendMessageW(item(themeId), CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(name));
        SendMessageW(item(intervalId), CB_SETCURSEL, current, 0);
        SendMessageW(item(themeId), CB_SETCURSEL, std::min(settings.theme, 2u), 0);
        CheckDlgButton(window, fullscreenId, settings.fullscreenSlideshow ? BST_CHECKED : BST_UNCHECKED);
        CheckDlgButton(window, followFolderSortId, settings.followFolderSort ? BST_CHECKED : BST_UNCHECKED);
        return true;
    }

    void updateColors() {
        HIGHCONTRASTW contrast{sizeof(contrast)};
        highContrast = SystemParametersInfoW(SPI_GETHIGHCONTRAST, sizeof(contrast), &contrast, 0) &&
                       (contrast.dwFlags & HCF_HIGHCONTRASTON);
        DWORD light = 1, bytes = sizeof(light);
        RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                     L"AppsUseLightTheme", RRF_RT_REG_DWORD, nullptr, &light, &bytes);
        int theme = selection(themeId);
        dark = !highContrast && (theme == 2 || (theme == 0 && !light));
        panel = highContrast ? GetSysColor(COLOR_WINDOW) : dark ? RGB(34, 37, 43) : RGB(248, 249, 251);
        field = highContrast ? panel : dark ? RGB(49, 54, 62) : RGB(255, 255, 255);
        text = highContrast ? GetSysColor(COLOR_WINDOWTEXT) : dark ? RGB(236, 240, 245) : RGB(31, 39, 50);
        secondary = highContrast ? text : dark ? RGB(187, 196, 208) : RGB(79, 91, 106);
        if (panelBrush) DeleteObject(panelBrush);
        if (fieldBrush) DeleteObject(fieldBrush);
        panelBrush = CreateSolidBrush(panel);
        fieldBrush = CreateSolidBrush(field);
        // Classic checkboxes honor WM_CTLCOLORSTATIC text colors on dark backgrounds.
        for (auto child = GetWindow(window, GW_CHILD); child; child = GetWindow(child, GW_HWNDNEXT)) {
            int id = GetDlgCtrlID(child);
            if (id == fullscreenId || id == followFolderSortId ||
                (id >= int(formatId) && id < int(formatId + extensions.size())))
                SetWindowTheme(child, dark ? L"" : nullptr, dark ? L"" : nullptr);
        }
        BOOL darkTitle = dark;
        if (FAILED(DwmSetWindowAttribute(window, 20, &darkTitle, sizeof(darkTitle))))
            DwmSetWindowAttribute(window, 19, &darkTitle, sizeof(darkTitle));
        RedrawWindow(window, nullptr, nullptr, RDW_INVALIDATE | RDW_ERASE | RDW_ALLCHILDREN);
    }

    void updateFonts() {
        HFONT oldFont = font, oldHeading = heading;
        font = CreateFontW(-px(15), 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                           CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");
        heading = CreateFontW(-px(16), 0, 0, 0, FW_SEMIBOLD, 0, 0, 0, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                              CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");
        for (auto child = GetWindow(window, GW_CHILD); child; child = GetWindow(child, GW_HWNDNEXT))
            SendMessageW(child, WM_SETFONT, reinterpret_cast<WPARAM>(GetDlgCtrlID(child) == formatLabel ? heading : font), TRUE);
        for (unsigned id : {intervalId, themeId}) {
            SendMessageW(item(id), CB_SETITEMHEIGHT, static_cast<WPARAM>(-1), px(25));
            SendMessageW(item(id), CB_SETITEMHEIGHT, 0, px(25));
        }
        if (oldFont) DeleteObject(oldFont);
        if (oldHeading) DeleteObject(oldHeading);
    }

    void layout() {
        RECT client{};
        GetClientRect(window, &client);
        int maxScroll = std::max(0, px(dialogHeight) - int(client.bottom));
        scroll = std::clamp(scroll, 0, maxScroll);
        SCROLLINFO si{sizeof(si), SIF_RANGE | SIF_PAGE | SIF_POS};
        si.nMax = px(dialogHeight) - 1;
        si.nPage = static_cast<UINT>(std::max(1L, client.bottom));
        si.nPos = scroll;
        SetScrollInfo(window, SB_VERT, &si, TRUE);
        GetClientRect(window, &client);
        const int width = MulDiv(client.right, 96, dpi);
        const int column = (width - 44) / 2, cell = (width - 36) / 5;
        auto place = [&](unsigned id, int x, int y, int w, int h) {
            MoveWindow(item(id), px(x), px(y) - scroll, px(w), px(h), TRUE);
        };
        place(intervalLabel, 18, 16, column, 23); place(intervalId, 18, 39, column, 185);
        place(themeLabel, 26 + column, 16, column, 23); place(themeId, 26 + column, 39, column, 150);
        place(fullscreenId, 18, 78, column, 24);
        place(followFolderSortId, 26 + column, 78, column, 24);
        place(formatLabel, 18, 122, width - 36, 24);
        place(formatHint, 18, 150, width - 36, 38);
        for (unsigned i = 0; i < extensions.size(); ++i)
            place(formatId + i, 18 + int(i % 5) * cell, 187 + int(i / 5) * 26, cell, 24);
        place(updateId, 18, 281, 92, 32);
        place(updateStatusId, 122, 285, width - 140, 56);
        place(defaultsId, 18, 348, 157, 32);
        place(IDOK, width - 163, 348, 68, 32);
        place(IDCANCEL, width - 86, 348, 68, 32);
    }

    void save(bool openDefaults) {
        DWORD mask = 0;
        for (unsigned i = 0; i < extensions.size(); ++i)
            if (checked(formatId + i)) mask |= 1u << i;
        if (mask != initialMask || openDefaults) {
            auto status = registerFormats(mask);
            if (status != ERROR_SUCCESS) {
                // Keep a failed partial update recoverable by restoring the old selection.
                registerFormats(initialMask);
                SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, nullptr, nullptr);
                const auto message = L"无法保存文件关联。Windows 错误码 " + std::to_wstring(status) + L"。";
                MessageBoxW(window, message.c_str(), L"IV-Lite", MB_ICONERROR);
                return;
            }
            SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, nullptr, nullptr);
        }
        const int interval = selection(intervalId), theme = selection(themeId);
        if (interval < 0 || interval >= int(intervals.size()) || theme < 0 || theme >= int(themes.size())) return;
        settings = {intervals[interval], static_cast<unsigned>(theme), checked(fullscreenId), checked(followFolderSortId)};
        committed = true;
        launchDefaults = openDefaults;
        DestroyWindow(window);
    }

    LRESULT drawButton(const DRAWITEMSTRUCT& di) {
        const bool primary = di.CtlID == IDOK;
        const bool pressed = (di.itemState & ODS_SELECTED) != 0;
        COLORREF face = primary ? (dark ? RGB(120, 181, 255) : RGB(36, 94, 179)) : field;
        COLORREF ink = primary ? (dark ? RGB(14, 30, 51) : RGB(255, 255, 255)) : text;
        if (highContrast || pressed) {
            face = GetSysColor(primary || pressed ? COLOR_HIGHLIGHT : COLOR_BTNFACE);
            ink = GetSysColor(primary || pressed ? COLOR_HIGHLIGHTTEXT : COLOR_BTNTEXT);
        }
        if (di.itemState & ODS_DISABLED) ink = highContrast ? GetSysColor(COLOR_GRAYTEXT) : secondary;
        const int old = SaveDC(di.hDC);
        auto brush = static_cast<HBRUSH>(GetStockObject(DC_BRUSH));
        SetDCBrushColor(di.hDC, face);
        FillRect(di.hDC, &di.rcItem, brush);
        SetDCBrushColor(di.hDC, highContrast ? text : dark ? RGB(100, 109, 123) : RGB(171, 180, 192));
        FrameRect(di.hDC, &di.rcItem, brush);
        SetBkMode(di.hDC, TRANSPARENT);
        SetTextColor(di.hDC, ink);
        SelectObject(di.hDC, font);
        wchar_t label[48]{};
        GetWindowTextW(di.hwndItem, label, 48);
        RECT bounds = di.rcItem;
        DrawTextW(di.hDC, label, -1, &bounds, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
        if ((di.itemState & ODS_FOCUS) && !(di.itemState & ODS_NOFOCUSRECT)) {
            InflateRect(&bounds, -px(3), -px(3));
            DrawFocusRect(di.hDC, &bounds);
        }
        RestoreDC(di.hDC, old);
        return TRUE;
    }

    LRESULT drawCombo(const DRAWITEMSTRUCT& di) {
        if (di.itemID == static_cast<UINT>(-1)) return TRUE;
        const bool selected = (di.itemState & ODS_SELECTED) != 0;
        FillRect(di.hDC, &di.rcItem, selected ? GetSysColorBrush(COLOR_HIGHLIGHT) : fieldBrush);
        SetTextColor(di.hDC, selected ? GetSysColor(COLOR_HIGHLIGHTTEXT) : text);
        SetBkMode(di.hDC, TRANSPARENT);
        wchar_t label[32]{};
        const auto length = SendMessageW(di.hwndItem, CB_GETLBTEXTLEN, di.itemID, 0);
        if (length >= 0 && length < 32) {
            SendMessageW(di.hwndItem, CB_GETLBTEXT, di.itemID, reinterpret_cast<LPARAM>(label));
            RECT r = di.rcItem; r.left += px(6);
            DrawTextW(di.hDC, label, -1, &r, DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX);
        }
        if (di.itemState & ODS_FOCUS) DrawFocusRect(di.hDC, &di.rcItem);
        return TRUE;
    }

    LRESULT handle(UINT msg, WPARAM wp, LPARAM lp) {
        switch (msg) {
        case WM_CREATE:
            dpi = GetDpiForWindow(window);
            if (!createControls()) return -1;
            updateFonts(); updateColors(); return 0;
        case WM_SIZE: layout(); return 0;
        case WM_DPICHANGED: {
            dpi = HIWORD(wp);
            const auto& r = *reinterpret_cast<RECT*>(lp);
            SetWindowPos(window, nullptr, r.left, r.top, r.right - r.left, r.bottom - r.top,
                         SWP_NOACTIVATE | SWP_NOZORDER);
            updateFonts(); layout(); return 0;
        }
        case WM_SETTINGCHANGE: case WM_SYSCOLORCHANGE:
            updateColors(); return 0;
        case WM_VSCROLL: {
            const int action = LOWORD(wp);
            if (action == SB_LINEUP || action == SB_LINEDOWN) scroll += px(action == SB_LINEUP ? -24 : 24);
            else if (action == SB_PAGEUP || action == SB_PAGEDOWN) scroll += px(action == SB_PAGEUP ? -120 : 120);
            else if (action == SB_THUMBTRACK || action == SB_THUMBPOSITION) scroll = HIWORD(wp);
            layout(); return 0;
        }
        case WM_MOUSEWHEEL:
            scroll -= MulDiv(GET_WHEEL_DELTA_WPARAM(wp), px(48), WHEEL_DELTA);
            layout(); return 0;
        case WM_ERASEBKGND: {
            RECT r{}; GetClientRect(window, &r);
            FillRect(reinterpret_cast<HDC>(wp), &r, panelBrush); return 1;
        }
        case WM_CTLCOLORSTATIC: case WM_CTLCOLORBTN: case WM_CTLCOLORLISTBOX: {
            auto dc = reinterpret_cast<HDC>(wp);
            const bool list = msg == WM_CTLCOLORLISTBOX;
            SetTextColor(dc, GetDlgCtrlID(reinterpret_cast<HWND>(lp)) == formatHint ? secondary : text);
            SetBkColor(dc, list ? field : panel);
            return reinterpret_cast<LRESULT>(list ? fieldBrush : panelBrush);
        }
        case WM_MEASUREITEM:
            reinterpret_cast<MEASUREITEMSTRUCT*>(lp)->itemHeight = px(25); return TRUE;
        case WM_DRAWITEM: {
            const auto& item = *reinterpret_cast<DRAWITEMSTRUCT*>(lp);
            if (item.CtlType == ODT_BUTTON) return drawButton(item);
            if (item.CtlType == ODT_COMBOBOX) return drawCombo(item);
            break;
        }
        case DM_GETDEFID: return MAKELRESULT(IDOK, DC_HASDEFID);
        case WM_COMMAND:
            if (LOWORD(wp) == themeId && HIWORD(wp) == CBN_SELCHANGE) updateColors();
            else if (HIWORD(wp) == BN_CLICKED) {
                if (LOWORD(wp) == updateId && onCheck && IsWindowEnabled(item(updateId))) {
                    setUpdateStatus(window, L"正在检查更新…", true);
                    try { onCheck(window); }
                    catch (...) { setUpdateStatus(window, L"未能开始检查更新，请重试。", false); }
                } else if (LOWORD(wp) == IDCANCEL) DestroyWindow(window);
                else if (LOWORD(wp) == IDOK || LOWORD(wp) == defaultsId) save(LOWORD(wp) == defaultsId);
            }
            return 0;
        case WM_CLOSE: DestroyWindow(window); return 0;
        }
        return DefWindowProcW(window, msg, wp, lp);
    }

    static LRESULT CALLBACK procedure(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
        auto self = reinterpret_cast<SettingsWindow*>(GetWindowLongPtrW(h, GWLP_USERDATA));
        if (msg == WM_NCCREATE) {
            self = static_cast<SettingsWindow*>(reinterpret_cast<CREATESTRUCTW*>(lp)->lpCreateParams);
            self->window = h;
            SetWindowLongPtrW(h, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        }
        if (!self) return DefWindowProcW(h, msg, wp, lp);
        try { return self->handle(msg, wp, lp); }
        catch (...) {
            if (msg == WM_CREATE) return -1;
            return 0;
        }
    }

public:
    SettingsWindow(HWND parent, Settings& values, const UpdateCheck& callback)
        : owner(parent), settings(values), onCheck(callback) {}
    ~SettingsWindow() {
        if (font) DeleteObject(font);
        if (heading) DeleteObject(heading);
        if (panelBrush) DeleteObject(panelBrush);
        if (fieldBrush) DeleteObject(fieldBrush);
    }

    bool run() {
        auto app = GetModuleHandleW(nullptr);
        WNDCLASSEXW cls{sizeof(cls)};
        cls.lpfnWndProc = procedure;
        cls.hInstance = app;
        cls.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        cls.hIcon = LoadIconW(app, MAKEINTRESOURCEW(101));
        cls.lpszClassName = className;
        if (!RegisterClassExW(&cls) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) return false;

        dpi = GetDpiForWindow(owner);
        const DWORD style = WS_CAPTION | WS_SYSMENU | WS_VSCROLL | WS_CLIPCHILDREN;
        const DWORD ex = WS_EX_CONTROLPARENT | WS_EX_DLGMODALFRAME;
        RECT r{0, 0, px(dialogWidth), px(dialogHeight)};
        AdjustWindowRectExForDpi(&r, style, FALSE, ex, dpi);
        RECT parent{}; GetWindowRect(owner, &parent);
        MONITORINFO monitor{sizeof(monitor)};
        GetMonitorInfoW(MonitorFromWindow(owner, MONITOR_DEFAULTTONEAREST), &monitor);
        const RECT work = monitor.rcWork;
        int width = std::min(r.right - r.left, work.right - work.left);
        int height = std::min(r.bottom - r.top, work.bottom - work.top);
        int x = std::clamp((parent.left + parent.right - width) / 2, work.left, work.right - width);
        int y = std::clamp((parent.top + parent.bottom - height) / 2, work.top, work.bottom - height);
        if (!CreateWindowExW(ex, className, L"设置 | IV-Lite", style, x, y, width, height,
                             owner, nullptr, app, this)) return false;
        EnableWindow(owner, FALSE);
        ShowWindow(window, SW_SHOW);
        SetFocus(item(intervalId));
        MSG msg{};
        BOOL read = TRUE;
        while (IsWindow(window) && (read = GetMessageW(&msg, nullptr, 0, 0)) > 0)
            if (!IsDialogMessageW(window, &msg)) { TranslateMessage(&msg); DispatchMessageW(&msg); }

        if (IsWindow(window)) DestroyWindow(window);
        if (IsWindow(owner)) {
            EnableWindow(owner, TRUE);
            SetActiveWindow(owner);
        }
        if (read == 0) PostQuitMessage(static_cast<int>(msg.wParam));
        if (launchDefaults) openSystemDefaults(owner);
        return committed;
    }
};
} // namespace

bool showSettings(HWND owner, Settings& values, const UpdateCheck& onCheck) {
    SettingsWindow dialog(owner, values, onCheck);
    return dialog.run();
}

void setUpdateStatus(HWND dialog, const wchar_t* message, bool checking) {
    // A background request can finish after the user closes settings.
    wchar_t name[32]{};
    if (GetWindowThreadProcessId(dialog, nullptr) != GetCurrentThreadId() ||
        !GetClassNameW(dialog, name, 32) || std::wcscmp(name, className) != 0) return;
    auto status = GetDlgItem(dialog, updateStatusId);
    SetWindowTextW(status, message);
    EnableWindow(GetDlgItem(dialog, updateId), !checking);
    NotifyWinEvent(EVENT_OBJECT_LIVEREGIONCHANGED, status, OBJID_CLIENT, 0);
}

} // namespace iv
