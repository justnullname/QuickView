#include "qv_pal/explorer_cursor.h"
#include "qv_pal/platform.h"
#include "pal_internal.h"
#include "qv_core/str_util.h"
#include <windows.h>
#include <objbase.h>
#include <exdisp.h>
#include <propkey.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <wrl/client.h>
#include <algorithm>
#include <cstring>
#include <mutex>

namespace qv::pal {

namespace {

using Microsoft::WRL::ComPtr;

struct ExplorerComApi {
    HRESULT(WINAPI* CoGetApartmentType)(APTTYPE*, APTTYPEQUALIFIER*) = nullptr;
    HRESULT(WINAPI* CoCreateInstance)(REFCLSID, LPUNKNOWN, DWORD, REFIID, LPVOID*) = nullptr;
    void(WINAPI* CoTaskMemFree)(LPVOID) = nullptr;
    HRESULT(WINAPI* SHGetPathFromIDListEx)(PCIDLIST_ABSOLUTE, PWSTR, DWORD, GPFIDL_FLAGS) = nullptr;
    PIDLIST_ABSOLUTE(WINAPI* ILCombine)(PCIDLIST_ABSOLUTE, PCUIDLIST_RELATIVE) = nullptr;
    HRESULT(WINAPI* VariantClear)(VARIANTARG*) = nullptr;
};

const ExplorerComApi& GetExplorerComApi() noexcept {
    static ExplorerComApi s_api;
    static std::once_flag s_once;
    std::call_once(s_once, []() {
        if (HMODULE ole = detail::LoadSysDll(L"ole32.dll")) {
            s_api.CoGetApartmentType = reinterpret_cast<HRESULT(WINAPI*)(APTTYPE*, APTTYPEQUALIFIER*)>(
                reinterpret_cast<void*>(::GetProcAddress(ole, "CoGetApartmentType")));
            s_api.CoCreateInstance = reinterpret_cast<HRESULT(WINAPI*)(REFCLSID, LPUNKNOWN, DWORD, REFIID, LPVOID*)>(
                reinterpret_cast<void*>(::GetProcAddress(ole, "CoCreateInstance")));
            s_api.CoTaskMemFree = reinterpret_cast<void(WINAPI*)(LPVOID)>(
                reinterpret_cast<void*>(::GetProcAddress(ole, "CoTaskMemFree")));
        }
        if (HMODULE sh = detail::LoadSysDll(L"shell32.dll")) {
            s_api.SHGetPathFromIDListEx = reinterpret_cast<HRESULT(WINAPI*)(PCIDLIST_ABSOLUTE, PWSTR, DWORD, GPFIDL_FLAGS)>(
                reinterpret_cast<void*>(::GetProcAddress(sh, "SHGetPathFromIDListEx")));
            s_api.ILCombine = reinterpret_cast<PIDLIST_ABSOLUTE(WINAPI*)(PCIDLIST_ABSOLUTE, PCUIDLIST_RELATIVE)>(
                reinterpret_cast<void*>(::GetProcAddress(sh, "ILCombine")));
        }
        if (HMODULE oa = detail::LoadSysDll(L"oleaut32.dll")) {
            s_api.VariantClear = reinterpret_cast<HRESULT(WINAPI*)(VARIANTARG*)>(
                reinterpret_cast<void*>(::GetProcAddress(oa, "VariantClear")));
        }
    });
    return s_api;
}

std::string NormalizeDirForCompare(std::string_view dir) {
    std::string out(dir);
    for (char& c : out) {
        if (c == '/') c = '\\';
    }
    while (out.size() > 3u && out.back() == '\\') {
        out.pop_back();
    }
    return out;
}

std::string PidlToUtf8(const ExplorerComApi& api, PCIDLIST_ABSOLUTE pidl) {
    if (!pidl || !api.SHGetPathFromIDListEx) return {};
    wchar_t buf[32768];
    if (SUCCEEDED(api.SHGetPathFromIDListEx(pidl, buf, 32768u, GPFIDL_DEFAULT))) {
        return Utf16ToUtf8(std::u16string_view(
            reinterpret_cast<const char16_t*>(buf), ::wcslen(buf)));
    }
    return {};
}

ExplorerSortKey MapSortKey(const PROPERTYKEY& pk) noexcept {
    if (IsEqualPropertyKey(pk, PKEY_ItemNameDisplay) || IsEqualPropertyKey(pk, PKEY_FileName)) {
        return ExplorerSortKey::Name;
    }
    if (IsEqualPropertyKey(pk, PKEY_DateModified)) return ExplorerSortKey::DateModified;
    if (IsEqualPropertyKey(pk, PKEY_DateCreated)) return ExplorerSortKey::DateCreated;
    if (IsEqualPropertyKey(pk, PKEY_Size)) return ExplorerSortKey::Size;
    if (IsEqualPropertyKey(pk, PKEY_ItemTypeText)) return ExplorerSortKey::Type;
    return ExplorerSortKey::Unknown;
}

} // namespace

ExplorerCursorState QueryExplorerCursorForDir(std::string_view dir_utf8, uint32_t max_ordered_items) {
    ExplorerCursorState result{};
    if (dir_utf8.empty()) return result;

    const auto& api = GetExplorerComApi();
    if (!api.CoGetApartmentType || !api.CoCreateInstance || !api.CoTaskMemFree ||
        !api.SHGetPathFromIDListEx || !api.ILCombine || !api.VariantClear) {
        return result;
    }

    // Strict STA-safety guard: IShellWindows / IFolderView2 must run on STA.
    APTTYPE apt = APTTYPE_CURRENT;
    APTTYPEQUALIFIER qual = APTTYPEQUALIFIER_NONE;
    if (FAILED(api.CoGetApartmentType(&apt, &qual)) ||
        (apt != APTTYPE_STA && apt != APTTYPE_MAINSTA)) {
        return result;
    }

    ComPtr<IShellWindows> shell_windows;
    if (FAILED(api.CoCreateInstance(CLSID_ShellWindows, nullptr, CLSCTX_ALL,
                                    IID_IShellWindows,
                                    reinterpret_cast<void**>(shell_windows.GetAddressOf()))) ||
        !shell_windows) {
        return result;
    }

    const std::string target_dir = NormalizeDirForCompare(dir_utf8);
    long count = 0;
    if (FAILED(shell_windows->get_Count(&count)) || count <= 0) return result;

    for (long i = 0; i < count; ++i) {
        VARIANT idx{};
        idx.vt = VT_I4;
        idx.lVal = i;
        ComPtr<IDispatch> disp;
        if (FAILED(shell_windows->Item(idx, &disp)) || !disp) continue;

        ComPtr<IServiceProvider> sp;
        if (FAILED(disp.As(&sp)) || !sp) continue;

        ComPtr<IShellBrowser> browser;
        if (FAILED(sp->QueryService(SID_STopLevelBrowser, IID_PPV_ARGS(&browser))) || !browser) continue;

        ComPtr<IShellView> shell_view;
        if (FAILED(browser->QueryActiveShellView(&shell_view)) || !shell_view) continue;

        ComPtr<IFolderView> folder_view;
        if (FAILED(shell_view.As(&folder_view)) || !folder_view) continue;

        ComPtr<IPersistFolder2> persist_folder;
        if (FAILED(folder_view->GetFolder(IID_PPV_ARGS(&persist_folder))) || !persist_folder) continue;

        PIDLIST_ABSOLUTE folder_pidl = nullptr;
        if (FAILED(persist_folder->GetCurFolder(&folder_pidl)) || !folder_pidl) continue;

        const std::string win_dir = NormalizeDirForCompare(PidlToUtf8(api, folder_pidl));
        if (!qv::core::EqualsIgnoreCaseAscii(win_dir, target_dir)) {
            api.CoTaskMemFree(folder_pidl);
            continue;
        }

        result.found_window = true;

        ComPtr<IFolderView2> view2;
        if (SUCCEEDED(folder_view.As(&view2)) && view2) {
            SORTCOLUMN sc{};
            if (SUCCEEDED(view2->GetSortColumns(&sc, 1))) {
                result.sort_key = MapSortKey(sc.propkey);
                result.sort_ascending = (sc.direction >= 0);
            }
        }

        auto item_path_at = [&](int item_idx) -> std::string {
            PITEMID_CHILD child = nullptr;
            if (FAILED(folder_view->Item(item_idx, &child)) || !child) return {};
            PIDLIST_ABSOLUTE full = api.ILCombine(folder_pidl, child);
            api.CoTaskMemFree(child);
            if (!full) return {};
            std::string p = PidlToUtf8(api, full);
            api.CoTaskMemFree(full);
            return p;
        };

        int focus_idx = -1;
        if (SUCCEEDED(folder_view->GetFocusedItem(&focus_idx)) && focus_idx >= 0) {
            result.focused_path_utf8 = item_path_at(focus_idx);
        }

        int item_count = 0;
        if (SUCCEEDED(folder_view->ItemCount(SVGIO_ALLVIEW, &item_count)) && item_count > 0) {
            const uint32_t limit = std::min<uint32_t>(static_cast<uint32_t>(item_count), max_ordered_items);
            result.ordered_paths_utf8.reserve(limit);
            for (uint32_t k = 0; k < limit; ++k) {
                std::string p = item_path_at(static_cast<int>(k));
                if (!p.empty()) result.ordered_paths_utf8.push_back(std::move(p));
            }
        }

        ComPtr<IEnumIDList> sel_enum;
        if (SUCCEEDED(folder_view->Items(SVGIO_SELECTION, IID_PPV_ARGS(&sel_enum))) && sel_enum) {
            PITEMID_CHILD child = nullptr;
            ULONG fetched = 0;
            while (sel_enum->Next(1, &child, &fetched) == S_OK && fetched == 1 && child) {
                PIDLIST_ABSOLUTE full = api.ILCombine(folder_pidl, child);
                api.CoTaskMemFree(child);
                if (full) {
                    std::string p = PidlToUtf8(api, full);
                    api.CoTaskMemFree(full);
                    if (!p.empty()) result.selected_paths_utf8.push_back(std::move(p));
                }
                if (result.selected_paths_utf8.size() >= 256u) break;
            }
        }

        api.CoTaskMemFree(folder_pidl);
        break;
    }

    return result;
}

} // namespace qv::pal
