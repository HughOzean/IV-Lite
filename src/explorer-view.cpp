#include "explorer-view.h"

#include <windows.h>
#include <exdisp.h>
#include <shlguid.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <wrl/client.h>
#include <memory>

namespace iv {
namespace {
using Microsoft::WRL::ComPtr;

bool showsDirectory(IFolderView* view, const std::wstring& directory) {
    ComPtr<IPersistFolder2> folder;
    PIDLIST_ABSOLUTE id{};
    if (FAILED(view->GetFolder(IID_PPV_ARGS(&folder))) ||
        FAILED(folder->GetCurFolder(&id)) || !id) return false;
    std::unique_ptr<ITEMIDLIST, decltype(&CoTaskMemFree)> owner(id, CoTaskMemFree);
    PWSTR path{};
    if (FAILED(SHGetNameFromIDList(id, SIGDN_FILESYSPATH, &path))) return false;
    std::unique_ptr<wchar_t, decltype(&CoTaskMemFree)> name(path, CoTaskMemFree);
    return CompareStringOrdinal(directory.c_str(), -1, path, -1, TRUE) == CSTR_EQUAL;
}

std::vector<std::wstring> readView(IFolderView* view, const std::function<bool()>& current) {
    // Request the entire view in one transfer. Without VIEWORDER the focused
    // file can appear first, changing which images surround the opened file.
    ComPtr<IDataObject> data;
    if (FAILED(view->Items(SVGIO_ALLVIEW | SVGIO_FLAG_VIEWORDER, IID_PPV_ARGS(&data)))) return {};
    FORMATETC format{CF_HDROP, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
    STGMEDIUM medium{};
    if (FAILED(data->GetData(&format, &medium))) return {};
    std::unique_ptr<STGMEDIUM, decltype(&ReleaseStgMedium)> release(&medium, ReleaseStgMedium);
    // CF_HDROP is a packed list of paths. Walk it once instead of asking
    // DragQueryFile for every index, which repeatedly scans the same prefix.
    const auto bytes = GlobalSize(medium.hGlobal);
    if (bytes < sizeof(DROPFILES)) return {};
    const auto unlock = [&](const DROPFILES*) { GlobalUnlock(medium.hGlobal); };
    std::unique_ptr<const DROPFILES, decltype(unlock)> drop(
        static_cast<const DROPFILES*>(GlobalLock(medium.hGlobal)), unlock);
    if (!drop || !drop->fWide || drop->pFiles < sizeof(DROPFILES) ||
        drop->pFiles >= bytes || drop->pFiles % alignof(wchar_t)) return {};
    const auto start = reinterpret_cast<const BYTE*>(drop.get()) + drop->pFiles;
    return viewFileNames({reinterpret_cast<const wchar_t*>(start), (bytes - drop->pFiles) / sizeof(wchar_t)}, current);
}
} // namespace

std::vector<std::wstring> explorerView(const std::wstring& directory, const std::function<bool()>& current) {
    ComPtr<IShellWindows> windows;
    long count{};
    if (FAILED(CoCreateInstance(CLSID_ShellWindows, nullptr, CLSCTX_LOCAL_SERVER, IID_PPV_ARGS(&windows))) ||
        FAILED(windows->get_Count(&count))) return {};
    VARIANT index{};
    index.vt = VT_I4;
    for (index.lVal = 0; index.lVal < count && current(); ++index.lVal) {
        ComPtr<IDispatch> item;
        ComPtr<IShellBrowser> browser;
        ComPtr<IShellView> shellView;
        ComPtr<IFolderView> view;
        if (windows->Item(index, &item) != S_OK || !item ||
            FAILED(IUnknown_QueryService(item.Get(), SID_STopLevelBrowser, IID_PPV_ARGS(&browser))) ||
            FAILED(browser->QueryActiveShellView(&shellView)) || !shellView ||
            FAILED(shellView.As(&view)) || !showsDirectory(view.Get(), directory)) continue;
        auto names = readView(view.Get(), current);
        if (!names.empty()) return names;
    }
    return {};
}

} // namespace iv
