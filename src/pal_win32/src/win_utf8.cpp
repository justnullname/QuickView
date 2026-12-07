#include "qv_pal/platform.h"
#include <windows.h>

namespace qv::pal {

std::u16string Utf8ToUtf16(std::string_view utf8) {
    if (utf8.empty()) {
        return {};
    }
    const int needed = ::MultiByteToWideChar(
        CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
    if (needed <= 0) {
        return {};
    }
    std::u16string out(static_cast<size_t>(needed), u'\0');
    ::MultiByteToWideChar(
        CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()),
        reinterpret_cast<wchar_t*>(out.data()), needed);
    return out;
}

std::string Utf16ToUtf8(std::u16string_view utf16) {
    if (utf16.empty()) {
        return {};
    }
    const int needed = ::WideCharToMultiByte(
        CP_UTF8, 0, reinterpret_cast<const wchar_t*>(utf16.data()),
        static_cast<int>(utf16.size()), nullptr, 0, nullptr, nullptr);
    if (needed <= 0) {
        return {};
    }
    std::string out(static_cast<size_t>(needed), '\0');
    ::WideCharToMultiByte(
        CP_UTF8, 0, reinterpret_cast<const wchar_t*>(utf16.data()),
        static_cast<int>(utf16.size()), out.data(), needed, nullptr, nullptr);
    return out;
}

} // namespace qv::pal
