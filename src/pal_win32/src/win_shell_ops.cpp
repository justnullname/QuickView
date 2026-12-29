#include "qv_pal/platform.h"
#include "pal_internal.h"
#include "qv_core/format_registry.h"
#include <windows.h>
#include <commdlg.h>
#include <shellapi.h>
#include <mutex>
#include <string>
#include <vector>

namespace qv::pal {

namespace {

struct ComDlgApi {
    using PFN_GetOpenFileNameW = BOOL(WINAPI*)(LPOPENFILENAMEW);
    using PFN_GetSaveFileNameW = BOOL(WINAPI*)(LPOPENFILENAMEW);
    PFN_GetOpenFileNameW GetOpenFileNameFn = nullptr;
    PFN_GetSaveFileNameW GetSaveFileNameFn = nullptr;
};

const ComDlgApi& GetComDlgApi() noexcept {
    static ComDlgApi s_api{};
    static std::once_flag s_once;
    std::call_once(s_once, []() {
        HMODULE mod = detail::LoadSysDll(L"comdlg32.dll");
        if (!mod) return;
        s_api.GetOpenFileNameFn = reinterpret_cast<ComDlgApi::PFN_GetOpenFileNameW>(
            reinterpret_cast<void*>(::GetProcAddress(mod, "GetOpenFileNameW")));
        s_api.GetSaveFileNameFn = reinterpret_cast<ComDlgApi::PFN_GetSaveFileNameW>(
            reinterpret_cast<void*>(::GetProcAddress(mod, "GetSaveFileNameW")));
    });
    return s_api;
}

struct ShellOpsApi {
    using PFN_ShellExecuteW = HINSTANCE(WINAPI*)(HWND, LPCWSTR, LPCWSTR, LPCWSTR, LPCWSTR, INT);
    using PFN_SHFileOperationW = int(WINAPI*)(LPSHFILEOPSTRUCTW);

    PFN_ShellExecuteW    ShellExecuteFn = nullptr;
    PFN_SHFileOperationW SHFileOperationFn = nullptr;
};

const ShellOpsApi& GetShellOpsApi() noexcept {
    static ShellOpsApi s_api{};
    static std::once_flag s_once;
    std::call_once(s_once, []() {
        HMODULE mod = detail::LoadSysDll(L"shell32.dll");
        if (!mod) return;
        s_api.ShellExecuteFn = reinterpret_cast<ShellOpsApi::PFN_ShellExecuteW>(
            reinterpret_cast<void*>(::GetProcAddress(mod, "ShellExecuteW")));
        s_api.SHFileOperationFn = reinterpret_cast<ShellOpsApi::PFN_SHFileOperationW>(
            reinterpret_cast<void*>(::GetProcAddress(mod, "SHFileOperationW")));
    });
    return s_api;
}

} // namespace

namespace {

void AppendUtf16Z(std::vector<wchar_t>& dst, std::string_view utf8) {
    const std::u16string w = Utf8ToUtf16(utf8);
    for (char16_t ch : w) dst.push_back(static_cast<wchar_t>(ch));
}

void BuildComDlgFilter(std::span<const qv::core::OpenFilterGroup> groups,
                       std::string_view all_files_label_utf8,
                       std::vector<wchar_t>& out_filter) {
    out_filter.clear();
    out_filter.reserve(1024u);
    for (const auto& g : groups) {
        if (g.label_utf8.empty() || g.extensions.empty()) continue;
        AppendUtf16Z(out_filter, g.label_utf8);
        AppendUtf16Z(out_filter, " (");
        const size_t preview = std::min<size_t>(g.extensions.size(), 6u);
        for (size_t i = 0; i < preview; ++i) {
            if (i > 0) AppendUtf16Z(out_filter, "; ");
            out_filter.push_back(L'*');
            AppendUtf16Z(out_filter, g.extensions[i]);
        }
        if (g.extensions.size() > preview) AppendUtf16Z(out_filter, "; ...");
        out_filter.push_back(L')');
        out_filter.push_back(L'\0');
        for (size_t i = 0; i < g.extensions.size(); ++i) {
            if (i > 0) out_filter.push_back(L';');
            out_filter.push_back(L'*');
            AppendUtf16Z(out_filter, g.extensions[i]);
        }
        out_filter.push_back(L'\0');
    }
    AppendUtf16Z(out_filter, all_files_label_utf8.empty() ? std::string_view("All Files") : all_files_label_utf8);
    out_filter.push_back(L'\0');
    AppendUtf16Z(out_filter, "*.*");
    out_filter.push_back(L'\0');
    out_filter.push_back(L'\0');
}

} // namespace

bool ShowOpenImageFileDialogUtf8(void* owner_hwnd, std::string& out_path_utf8,
                                 std::span<const qv::core::OpenFilterGroup> filter_groups,
                                 std::string_view all_files_label_utf8) noexcept {
    out_path_utf8.clear();
    const auto& api = GetComDlgApi();
    if (!api.GetOpenFileNameFn) return false;

    std::vector<qv::core::OpenFilterGroup> fallback_groups;
    if (filter_groups.empty()) {
        qv::core::FormatRegistry reg;
        reg.BuildOpenDialogFilterGroups({}, {}, fallback_groups);
        filter_groups = fallback_groups;
    }
    std::vector<wchar_t> filter_buf;
    BuildComDlgFilter(filter_groups, all_files_label_utf8, filter_buf);

    std::vector<wchar_t> file_buf(4096u, L'\0');
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = static_cast<HWND>(owner_hwnd);
    ofn.lpstrFilter = filter_buf.data();
    ofn.nFilterIndex = 1;
    ofn.lpstrFile = file_buf.data();
    ofn.nMaxFile = static_cast<DWORD>(file_buf.size());
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_HIDEREADONLY | OFN_NOCHANGEDIR;

    if (!api.GetOpenFileNameFn(&ofn)) return false;
    out_path_utf8 = Utf16ToUtf8(std::u16string_view(reinterpret_cast<const char16_t*>(file_buf.data())));
    return !out_path_utf8.empty();
}

bool ShowSaveJsonFileDialogUtf8(void* owner_hwnd, std::string_view default_name_utf8,
                                std::string& out_path_utf8) noexcept {
    out_path_utf8.clear();
    const auto& api = GetComDlgApi();
    if (!api.GetSaveFileNameFn) return false;

    static constexpr wchar_t kFilter[] = L"JSON Files (*.json)\0*.json\0All Files (*.*)\0*.*\0";
    std::vector<wchar_t> file_buf(4096u, L'\0');
    if (!default_name_utf8.empty()) {
        const std::u16string def_w = Utf8ToUtf16(default_name_utf8);
        const size_t n = std::min(def_w.size(), file_buf.size() - 1u);
        for (size_t i = 0; i < n; ++i) file_buf[i] = static_cast<wchar_t>(def_w[i]);
    }
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = static_cast<HWND>(owner_hwnd);
    ofn.lpstrFilter = kFilter;
    ofn.nFilterIndex = 1;
    ofn.lpstrFile = file_buf.data();
    ofn.nMaxFile = static_cast<DWORD>(file_buf.size());
    ofn.lpstrDefExt = L"json";
    ofn.Flags = OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
    if (!api.GetSaveFileNameFn(&ofn)) return false;
    out_path_utf8 = Utf16ToUtf8(std::u16string_view(reinterpret_cast<const char16_t*>(file_buf.data())));
    return !out_path_utf8.empty();
}

bool ShowOpenJsonFileDialogUtf8(void* owner_hwnd, std::string& out_path_utf8) noexcept {
    out_path_utf8.clear();
    const auto& api = GetComDlgApi();
    if (!api.GetOpenFileNameFn) return false;

    static constexpr wchar_t kFilter[] = L"JSON Files (*.json)\0*.json\0All Files (*.*)\0*.*\0";
    std::vector<wchar_t> file_buf(4096u, L'\0');
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = static_cast<HWND>(owner_hwnd);
    ofn.lpstrFilter = kFilter;
    ofn.nFilterIndex = 1;
    ofn.lpstrFile = file_buf.data();
    ofn.nMaxFile = static_cast<DWORD>(file_buf.size());
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_HIDEREADONLY | OFN_NOCHANGEDIR;
    if (!api.GetOpenFileNameFn(&ofn)) return false;
    out_path_utf8 = Utf16ToUtf8(std::u16string_view(reinterpret_cast<const char16_t*>(file_buf.data())));
    return !out_path_utf8.empty();
}

bool ShowFileInExplorerUtf8(std::string_view file_path_utf8) noexcept {
    if (file_path_utf8.empty()) return false;
    const auto& api = GetShellOpsApi();
    if (!api.ShellExecuteFn) return false;

    const std::u16string wide_path = Utf8ToUtf16(file_path_utf8);
    if (wide_path.empty()) return false;

    std::wstring params;
    params.reserve(wide_path.size() + 12u);
    params.append(L"/select,\"");
    params.append(reinterpret_cast<const wchar_t*>(wide_path.data()), wide_path.size());
    params.push_back(L'"');

    const HINSTANCE res = api.ShellExecuteFn(
        nullptr, L"open", L"explorer.exe", params.c_str(), nullptr, SW_SHOWNORMAL);
    return reinterpret_cast<INT_PTR>(res) > 32;
}

bool MoveFileToRecycleBinUtf8(void* owner_hwnd, std::string_view file_path_utf8) noexcept {
    if (file_path_utf8.empty()) return false;
    const auto& api = GetShellOpsApi();
    if (!api.SHFileOperationFn) return false;

    const std::u16string wide_path = Utf8ToUtf16(file_path_utf8);
    if (wide_path.empty()) return false;

    // SHFileOperationW requires a double-null-terminated pFrom list.
    std::vector<wchar_t> from_buf;
    from_buf.reserve(wide_path.size() + 2u);
    from_buf.insert(from_buf.end(),
                    reinterpret_cast<const wchar_t*>(wide_path.data()),
                    reinterpret_cast<const wchar_t*>(wide_path.data() + wide_path.size()));
    from_buf.push_back(L'\0');
    from_buf.push_back(L'\0');

    SHFILEOPSTRUCTW op{};
    op.hwnd = static_cast<HWND>(owner_hwnd);
    op.wFunc = FO_DELETE;
    op.pFrom = from_buf.data();
    op.fFlags = FOF_ALLOWUNDO | FOF_NOCONFIRMATION | FOF_NOERRORUI | FOF_SILENT;
    const int rc = api.SHFileOperationFn(&op);
    return rc == 0 && !op.fAnyOperationsAborted;
}

bool EditFileInDefaultAppUtf8(std::string_view file_path_utf8) noexcept {
    if (file_path_utf8.empty()) return false;
    const auto& api = GetShellOpsApi();
    if (!api.ShellExecuteFn) return false;

    const std::u16string wide_path = Utf8ToUtf16(file_path_utf8);
    if (wide_path.empty()) return false;
    const auto* wpath = reinterpret_cast<const wchar_t*>(wide_path.c_str());

    HINSTANCE res = api.ShellExecuteFn(nullptr, L"edit", wpath, nullptr, nullptr, SW_SHOWNORMAL);
    if (reinterpret_cast<INT_PTR>(res) <= 32) {
        res = api.ShellExecuteFn(nullptr, L"open", wpath, nullptr, nullptr, SW_SHOWNORMAL);
    }
    return reinterpret_cast<INT_PTR>(res) > 32;
}

bool ShowOpenWithDialogUtf8(void* owner_hwnd, std::string_view file_path_utf8) noexcept {
    if (file_path_utf8.empty()) return false;
    const auto& api = GetShellOpsApi();
    if (!api.ShellExecuteFn) return false;

    const std::u16string wide_path = Utf8ToUtf16(file_path_utf8);
    if (wide_path.empty()) return false;

    std::wstring params;
    params.reserve(wide_path.size() + 32u);
    params.append(L"shell32.dll,OpenAs_RunDLL \"");
    params.append(reinterpret_cast<const wchar_t*>(wide_path.data()), wide_path.size());
    params.push_back(L'"');

    const HINSTANCE res = api.ShellExecuteFn(
        static_cast<HWND>(owner_hwnd), L"open", L"rundll32.exe", params.c_str(), nullptr, SW_SHOWNORMAL);
    return reinterpret_cast<INT_PTR>(res) > 32;
}

bool OpenParentFolderUtf8(std::string_view file_path_utf8) noexcept {
    if (file_path_utf8.empty()) return false;
    const auto& api = GetShellOpsApi();
    if (!api.ShellExecuteFn) return false;

    const size_t sep = file_path_utf8.find_last_of("\\/");
    const std::string_view dir_utf8 = (sep == std::string_view::npos) ? file_path_utf8
                                                                      : file_path_utf8.substr(0u, sep + 1u);
    if (dir_utf8.empty()) return false;

    const std::u16string wide_dir = Utf8ToUtf16(dir_utf8);
    if (wide_dir.empty()) return false;

    const HINSTANCE res = api.ShellExecuteFn(
        nullptr, L"open", reinterpret_cast<const wchar_t*>(wide_dir.c_str()), nullptr, nullptr, SW_SHOWNORMAL);
    return reinterpret_cast<INT_PTR>(res) > 32;
}

bool OpenFolderUtf8(std::string_view dir_path_utf8) noexcept {
    if (dir_path_utf8.empty()) return false;
    const auto& api = GetShellOpsApi();
    if (!api.ShellExecuteFn) return false;
    const std::u16string wide_dir = Utf8ToUtf16(dir_path_utf8);
    if (wide_dir.empty()) return false;
    const HINSTANCE res = api.ShellExecuteFn(
        nullptr, L"open", reinterpret_cast<const wchar_t*>(wide_dir.c_str()), nullptr, nullptr, SW_SHOWNORMAL);
    return reinterpret_cast<INT_PTR>(res) > 32;
}

} // namespace qv::pal
