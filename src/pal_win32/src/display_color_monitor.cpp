#include "qv_pal/platform.h"
#include <windows.h>
#include <dxgi1_6.h>
#include <roapi.h>
#include <winstring.h>
#include <windows.graphics.display.h>
#include <windows.graphics.display.interop.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <mutex>
#include <vector>

namespace qv::pal {

namespace {

constexpr size_t kMaxCachedMonitors = 16u;
constexpr uint32_t kIccSigAcsp = 0x61637370u;
constexpr uint32_t kIccSigLumi = 0x6C756D69u;

inline uint32_t ReadBe32(const uint8_t* p) noexcept {
    return (static_cast<uint32_t>(p[0]) << 24u) |
           (static_cast<uint32_t>(p[1]) << 16u) |
           (static_cast<uint32_t>(p[2]) << 8u) |
           static_cast<uint32_t>(p[3]);
}

uint64_t HashBytes64(const uint8_t* data, size_t size) noexcept {
    if (!data || size == 0) return 0ull;
    uint64_t h = 14695981039346656037ull;
    for (size_t i = 0; i < size; ++i) {
        h ^= static_cast<uint64_t>(data[i]);
        h *= 1099511628211ull;
    }
    return h ? h : 1ull;
}

float ParseIccLumiNitsLocal(const std::vector<uint8_t>& icc) noexcept {
    if (icc.size() < 132u || ReadBe32(icc.data() + 36u) != kIccSigAcsp) return 0.0f;
    const uint32_t tag_count = ReadBe32(icc.data() + 128u);
    if (tag_count > 1024u || 132u + static_cast<size_t>(tag_count) * 12u > icc.size()) return 0.0f;
    for (uint32_t i = 0; i < tag_count; ++i) {
        const uint8_t* e = icc.data() + 132u + static_cast<size_t>(i) * 12u;
        if (ReadBe32(e) != kIccSigLumi) continue;
        const uint32_t off = ReadBe32(e + 4u);
        const uint32_t sz = ReadBe32(e + 8u);
        if (sz < 20u || static_cast<uint64_t>(off) + 20u > icc.size()) return 0.0f;
        const int32_t y_fixed = static_cast<int32_t>(ReadBe32(icc.data() + off + 12u));
        const float nits = static_cast<float>(y_fixed) / 65536.0f;
        return (nits > 0.0f && std::isfinite(nits)) ? nits : 0.0f;
    }
    return 0.0f;
}

bool IsHdrDxgiColorSpace(DXGI_COLOR_SPACE_TYPE cs) noexcept {
    return cs == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020 ||
           cs == DXGI_COLOR_SPACE_RGB_STUDIO_G2084_NONE_P2020 ||
           cs == DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709;
}

// All system APIs dynamically loaded on demand: ZERO static IAT additions!
struct DisplayDynamicApi {
    using PFN_CreateDXGIFactory1 = HRESULT(WINAPI*)(REFIID, void**);
    using PFN_GetDisplayConfigBufferSizes = LONG(WINAPI*)(UINT32, UINT32*, UINT32*);
    using PFN_QueryDisplayConfig = LONG(WINAPI*)(
        UINT32, UINT32*, DISPLAYCONFIG_PATH_INFO*, UINT32*, DISPLAYCONFIG_MODE_INFO*, DISPLAYCONFIG_TOPOLOGY_ID*);
    using PFN_DisplayConfigGetDeviceInfo = LONG(WINAPI*)(DISPLAYCONFIG_DEVICE_INFO_HEADER*);
    using PFN_RoInitialize = HRESULT(WINAPI*)(RO_INIT_TYPE);
    using PFN_RoUninitialize = void(WINAPI*)();
    using PFN_RoGetActivationFactory = HRESULT(WINAPI*)(HSTRING, REFIID, void**);
    using PFN_WindowsCreateStringReference = HRESULT(WINAPI*)(PCWSTR, UINT32, HSTRING_HEADER*, HSTRING*);

    PFN_CreateDXGIFactory1           CreateDxgiFactory1 = nullptr;
    PFN_GetDisplayConfigBufferSizes  GetDisplayConfigBufferSizesFn = nullptr;
    PFN_QueryDisplayConfig           QueryDisplayConfigFn = nullptr;
    PFN_DisplayConfigGetDeviceInfo   DisplayConfigGetDeviceInfoFn = nullptr;
    PFN_RoInitialize                 RoInitializeFn = nullptr;
    PFN_RoUninitialize               RoUninitializeFn = nullptr;
    PFN_RoGetActivationFactory       RoGetActivationFactoryFn = nullptr;
    PFN_WindowsCreateStringReference WindowsCreateStringReferenceFn = nullptr;
};

const DisplayDynamicApi& GetDisplayApi() noexcept {
    static DisplayDynamicApi s_api{};
    static std::once_flag s_once;
    std::call_once(s_once, []() {
        if (HMODULE dxgi = ::LoadLibraryExW(L"dxgi.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32)) {
            s_api.CreateDxgiFactory1 = reinterpret_cast<DisplayDynamicApi::PFN_CreateDXGIFactory1>(
                reinterpret_cast<void*>(::GetProcAddress(dxgi, "CreateDXGIFactory1")));
        }
        if (HMODULE u32 = ::GetModuleHandleW(L"user32.dll")) {
            s_api.GetDisplayConfigBufferSizesFn =
                reinterpret_cast<DisplayDynamicApi::PFN_GetDisplayConfigBufferSizes>(
                    reinterpret_cast<void*>(::GetProcAddress(u32, "GetDisplayConfigBufferSizes")));
            s_api.QueryDisplayConfigFn = reinterpret_cast<DisplayDynamicApi::PFN_QueryDisplayConfig>(
                reinterpret_cast<void*>(::GetProcAddress(u32, "QueryDisplayConfig")));
            s_api.DisplayConfigGetDeviceInfoFn =
                reinterpret_cast<DisplayDynamicApi::PFN_DisplayConfigGetDeviceInfo>(
                    reinterpret_cast<void*>(::GetProcAddress(u32, "DisplayConfigGetDeviceInfo")));
        }
        if (HMODULE cb = ::LoadLibraryExW(L"combase.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32)) {
            s_api.RoInitializeFn = reinterpret_cast<DisplayDynamicApi::PFN_RoInitialize>(
                reinterpret_cast<void*>(::GetProcAddress(cb, "RoInitialize")));
            s_api.RoUninitializeFn = reinterpret_cast<DisplayDynamicApi::PFN_RoUninitialize>(
                reinterpret_cast<void*>(::GetProcAddress(cb, "RoUninitialize")));
            s_api.RoGetActivationFactoryFn = reinterpret_cast<DisplayDynamicApi::PFN_RoGetActivationFactory>(
                reinterpret_cast<void*>(::GetProcAddress(cb, "RoGetActivationFactory")));
            s_api.WindowsCreateStringReferenceFn =
                reinterpret_cast<DisplayDynamicApi::PFN_WindowsCreateStringReference>(
                    reinterpret_cast<void*>(::GetProcAddress(cb, "WindowsCreateStringReference")));
        }
    });
    return s_api;
}

// Apartment-safe WinRT query via IDisplayInformationStaticsInterop::GetForMonitor.
// Never calls RoUninitialize when RoInitialize returns RPC_E_CHANGED_MODE (preserves UI STA!).
bool QueryWinRtAdvancedColor(HMONITOR hmon, float& out_max_nits, float& out_sdr_white) noexcept {
    const auto& api = GetDisplayApi();
    if (!hmon || !api.RoInitializeFn || !api.RoGetActivationFactoryFn || !api.WindowsCreateStringReferenceFn) {
        return false;
    }

    const HRESULT hr_init = api.RoInitializeFn(RO_INIT_MULTITHREADED);
    const bool must_uninit = SUCCEEDED(hr_init); // Only S_OK / S_FALSE; NEVER for RPC_E_CHANGED_MODE!
    if (FAILED(hr_init) && hr_init != RPC_E_CHANGED_MODE) {
        return false;
    }
    struct Guard {
        bool active;
        DisplayDynamicApi::PFN_RoUninitialize fn;
        ~Guard() { if (active && fn) fn(); }
    } guard{must_uninit, api.RoUninitializeFn};

    const wchar_t* class_name = RuntimeClass_Windows_Graphics_Display_DisplayInformation;
    HSTRING_HEADER hs_hdr{};
    HSTRING hs = nullptr;
    if (FAILED(api.WindowsCreateStringReferenceFn(
            class_name, static_cast<UINT32>(wcslen(class_name)), &hs_hdr, &hs))) {
        return false;
    }

    IDisplayInformationStaticsInterop* interop = nullptr;
    HRESULT hr = api.RoGetActivationFactoryFn(
        hs, __uuidof(IDisplayInformationStaticsInterop), reinterpret_cast<void**>(&interop));
    if (FAILED(hr) || !interop) return false;

    ABI::Windows::Graphics::Display::IDisplayInformation* disp_info = nullptr;
    hr = interop->GetForMonitor(
        hmon, __uuidof(ABI::Windows::Graphics::Display::IDisplayInformation),
        reinterpret_cast<void**>(&disp_info));
    interop->Release();
    if (FAILED(hr) || !disp_info) return false;

    ABI::Windows::Graphics::Display::IDisplayInformation5* disp_info5 = nullptr;
    hr = disp_info->QueryInterface(__uuidof(ABI::Windows::Graphics::Display::IDisplayInformation5),
                                   reinterpret_cast<void**>(&disp_info5));
    disp_info->Release();
    if (FAILED(hr) || !disp_info5) return false;

    ABI::Windows::Graphics::Display::IAdvancedColorInfo* adv = nullptr;
    hr = disp_info5->GetAdvancedColorInfo(&adv);
    disp_info5->Release();
    if (FAILED(hr) || !adv) return false;

    float max_l = 0.0f;
    float sdr_w = 0.0f;
    bool ok = false;
    if (SUCCEEDED(adv->get_MaxLuminanceInNits(&max_l)) && max_l > 0.0f && std::isfinite(max_l)) {
        out_max_nits = max_l;
        ok = true;
    }
    if (SUCCEEDED(adv->get_SdrWhiteLevelInNits(&sdr_w)) && sdr_w > 0.0f && std::isfinite(sdr_w)) {
        out_sdr_white = sdr_w;
    }
    adv->Release();
    return ok;
}

bool LoadMonitorIccBytes(const wchar_t* gdi_dev_name, std::vector<uint8_t>& out_icc) {
    out_icc.clear();
    if (!gdi_dev_name || gdi_dev_name[0] == L'\0') return false;

    HDC hdc = ::CreateDCW(L"DISPLAY", gdi_dev_name, nullptr, nullptr);
    if (!hdc) return false;
    DWORD len = 0;
    ::GetICMProfileW(hdc, &len, nullptr);
    if (len == 0 || len > 4096u) {
        ::DeleteDC(hdc);
        return false;
    }
    std::vector<wchar_t> path_buf(len + 1u, L'\0');
    const BOOL got = ::GetICMProfileW(hdc, &len, path_buf.data());
    ::DeleteDC(hdc);
    if (!got || path_buf[0] == L'\0') return false;

    HANDLE hf = ::CreateFileW(path_buf.data(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                              nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hf == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER fsz{};
    if (!::GetFileSizeEx(hf, &fsz) || fsz.QuadPart < 132 || fsz.QuadPart > 8ll * 1024ll * 1024ll) {
        ::CloseHandle(hf);
        return false;
    }
    out_icc.resize(static_cast<size_t>(fsz.QuadPart));
    DWORD read_bytes = 0;
    const BOOL ok = ::ReadFile(hf, out_icc.data(), static_cast<DWORD>(out_icc.size()), &read_bytes, nullptr);
    ::CloseHandle(hf);
    if (!ok || read_bytes != out_icc.size()) {
        out_icc.clear();
        return false;
    }
    return true;
}

void QueryDisplayConfigSupplements(const wchar_t* gdi_dev_name,
                                   bool& io_wcg_active,
                                   float& out_sdr_white_nits) noexcept {
    const auto& api = GetDisplayApi();
    if (!gdi_dev_name || gdi_dev_name[0] == L'\0' ||
        !api.GetDisplayConfigBufferSizesFn || !api.QueryDisplayConfigFn || !api.DisplayConfigGetDeviceInfoFn) {
        return;
    }
    UINT32 path_count = 0, mode_count = 0;
    if (api.GetDisplayConfigBufferSizesFn(QDC_ONLY_ACTIVE_PATHS, &path_count, &mode_count) != ERROR_SUCCESS ||
        path_count == 0) {
        return;
    }
    std::vector<DISPLAYCONFIG_PATH_INFO> paths(path_count);
    std::vector<DISPLAYCONFIG_MODE_INFO> modes(mode_count);
    if (api.QueryDisplayConfigFn(QDC_ONLY_ACTIVE_PATHS, &path_count, paths.data(),
                                 &mode_count, modes.data(), nullptr) != ERROR_SUCCESS) {
        return;
    }

    for (UINT32 i = 0; i < path_count; ++i) {
        DISPLAYCONFIG_SOURCE_DEVICE_NAME src_name{};
        src_name.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
        src_name.header.size = sizeof(src_name);
        src_name.header.adapterId = paths[i].sourceInfo.adapterId;
        src_name.header.id = paths[i].sourceInfo.id;
        if (api.DisplayConfigGetDeviceInfoFn(&src_name.header) != ERROR_SUCCESS) continue;
        if (wcscmp(gdi_dev_name, src_name.viewGdiDeviceName) != 0) continue;

        DISPLAYCONFIG_GET_ADVANCED_COLOR_INFO adv{};
        adv.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_ADVANCED_COLOR_INFO;
        adv.header.size = sizeof(adv);
        adv.header.adapterId = paths[i].targetInfo.adapterId;
        adv.header.id = paths[i].targetInfo.id;
        if (api.DisplayConfigGetDeviceInfoFn(&adv.header) == ERROR_SUCCESS) {
            io_wcg_active = (adv.wideColorEnforced != 0);
        }

        DISPLAYCONFIG_SDR_WHITE_LEVEL wl{};
        wl.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SDR_WHITE_LEVEL;
        wl.header.size = sizeof(wl);
        wl.header.adapterId = paths[i].targetInfo.adapterId;
        wl.header.id = paths[i].targetInfo.id;
        if (api.DisplayConfigGetDeviceInfoFn(&wl.header) == ERROR_SUCCESS && wl.SDRWhiteLevel > 0) {
            out_sdr_white_nits = 80.0f * static_cast<float>(wl.SDRWhiteLevel) / 1000.0f;
        }
        break;
    }
}

class Win32DisplayColorMonitor final : public IDisplayColorMonitor {
public:
    bool QueryForWindow(void* native_hwnd, DisplayColorState& out_state) override {
        HWND hwnd = static_cast<HWND>(native_hwnd);
        HMONITOR hmon = nullptr;
        if (hwnd && ::IsWindow(hwnd)) {
            RECT rc{};
            if (::GetWindowRect(hwnd, &rc)) {
                POINT pt{(rc.left + rc.right) / 2, (rc.top + rc.bottom) / 2};
                hmon = ::MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST);
            } else {
                hmon = ::MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
            }
        }
        if (!hmon) {
            const POINT origin{0, 0};
            hmon = ::MonitorFromPoint(origin, MONITOR_DEFAULTTOPRIMARY);
        }
        return QueryMonitor(hmon, out_state);
    }

    bool QueryForPrimaryMonitor(DisplayColorState& out_state) override {
        const POINT origin{0, 0};
        HMONITOR hmon = ::MonitorFromPoint(origin, MONITOR_DEFAULTTOPRIMARY);
        return QueryMonitor(hmon, out_state);
    }

    void InvalidateCache() noexcept override {
        std::lock_guard<std::mutex> lk(mtx_);
        cache_count_ = 0;
        next_evict_ = 0;
    }

    size_t CachedMonitorCount() const noexcept override {
        std::lock_guard<std::mutex> lk(mtx_);
        return cache_count_;
    }

private:
    bool QueryMonitor(HMONITOR hmon, DisplayColorState& out_state) {
        out_state = {};
        out_state.monitor_id = reinterpret_cast<uint64_t>(hmon);
        out_state.sdr_white_nits = 80.0f;
        out_state.max_luminance_nits = 80.0f;
        if (!hmon) return false;

        {
            std::lock_guard<std::mutex> lk(mtx_);
            for (size_t i = 0; i < cache_count_; ++i) {
                if (cache_[i].monitor_id == out_state.monitor_id) {
                    out_state = cache_[i];
                    return true;
                }
            }
        }

        const auto& api = GetDisplayApi();
        wchar_t gdi_name[32]{};
        float dxgi_peak = 0.0f;

        if (api.CreateDxgiFactory1) {
            IDXGIFactory1* factory = nullptr;
            if (SUCCEEDED(api.CreateDxgiFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&factory))) &&
                factory) {
                bool found = false;
                for (UINT ai = 0; !found; ++ai) {
                    IDXGIAdapter1* adapter = nullptr;
                    if (factory->EnumAdapters1(ai, &adapter) == DXGI_ERROR_NOT_FOUND) break;
                    for (UINT oi = 0; !found; ++oi) {
                        IDXGIOutput* output = nullptr;
                        if (adapter->EnumOutputs(oi, &output) == DXGI_ERROR_NOT_FOUND) break;
                        DXGI_OUTPUT_DESC od{};
                        if (SUCCEEDED(output->GetDesc(&od)) && od.Monitor == hmon) {
                            found = true;
                            out_state.is_valid = true;
                            wcsncpy_s(gdi_name, od.DeviceName, _TRUNCATE);
                            IDXGIOutput6* out6 = nullptr;
                            if (SUCCEEDED(output->QueryInterface(__uuidof(IDXGIOutput6),
                                                                 reinterpret_cast<void**>(&out6))) && out6) {
                                DXGI_OUTPUT_DESC1 d1{};
                                if (SUCCEEDED(out6->GetDesc1(&d1))) {
                                    out_state.red_xy[0] = d1.RedPrimary[0];
                                    out_state.red_xy[1] = d1.RedPrimary[1];
                                    out_state.green_xy[0] = d1.GreenPrimary[0];
                                    out_state.green_xy[1] = d1.GreenPrimary[1];
                                    out_state.blue_xy[0] = d1.BluePrimary[0];
                                    out_state.blue_xy[1] = d1.BluePrimary[1];
                                    out_state.white_xy[0] = d1.WhitePoint[0];
                                    out_state.white_xy[1] = d1.WhitePoint[1];
                                    dxgi_peak = d1.MaxLuminance;
                                    out_state.is_hdr_active = IsHdrDxgiColorSpace(d1.ColorSpace);
                                    out_state.is_hdr_supported = out_state.is_hdr_active || (d1.MaxLuminance > 0.0f);
                                }
                                out6->Release();
                            }
                        }
                        output->Release();
                    }
                    adapter->Release();
                }
                factory->Release();
            }
        }

        if (gdi_name[0] == L'\0') {
            MONITORINFOEXW mi{};
            mi.cbSize = sizeof(mi);
            if (::GetMonitorInfoW(hmon, &mi)) {
                wcsncpy_s(gdi_name, mi.szDevice, _TRUNCATE);
                out_state.is_valid = true;
            }
        }

        float dc_sdr_white = 0.0f;
        QueryDisplayConfigSupplements(gdi_name, out_state.is_wcg_acm_active, dc_sdr_white);

        float winrt_max = 0.0f;
        float winrt_white = 0.0f;
        const bool has_winrt = QueryWinRtAdvancedColor(hmon, winrt_max, winrt_white);

        if (LoadMonitorIccBytes(gdi_name, out_state.monitor_icc_bytes)) {
            out_state.monitor_icc_hash64 = HashBytes64(
                out_state.monitor_icc_bytes.data(), out_state.monitor_icc_bytes.size());
        }
        const float icc_peak = ParseIccLumiNitsLocal(out_state.monitor_icc_bytes);

        // 3-tier peak fallback: WinRT -> DXGI -> ICC 'lumi'
        if (has_winrt && winrt_max > 0.0f) out_state.max_luminance_nits = winrt_max;
        else if (dxgi_peak > 0.0f)         out_state.max_luminance_nits = dxgi_peak;
        else if (icc_peak > 0.0f)          out_state.max_luminance_nits = icc_peak;

        // SDR white fallback: WinRT -> QueryDisplayConfig -> 80 nits
        if (winrt_white > 0.0f)      out_state.sdr_white_nits = winrt_white;
        else if (dc_sdr_white > 0.0f) out_state.sdr_white_nits = dc_sdr_white;
        else                         out_state.sdr_white_nits = 80.0f;

        // Apply audit 02#11 safety clamps directly to cached state
        out_state.sdr_white_nits = out_state.EffectiveSdrWhiteNits();
        out_state.max_luminance_nits = out_state.EffectivePeakNits(0.0f);

        {
            std::lock_guard<std::mutex> lk(mtx_);
            size_t slot = cache_count_;
            if (slot < kMaxCachedMonitors) {
                ++cache_count_;
            } else {
                slot = next_evict_;
                next_evict_ = (next_evict_ + 1u) % kMaxCachedMonitors;
            }
            cache_[slot] = out_state;
        }
        return out_state.is_valid;
    }

    mutable std::mutex                             mtx_;
    std::array<DisplayColorState, kMaxCachedMonitors> cache_{};
    size_t                                         cache_count_ = 0;
    size_t                                         next_evict_ = 0;
};

} // namespace

float DisplayColorState::EffectiveSdrWhiteNits() const noexcept {
    return (sdr_white_nits > 0.0f && std::isfinite(sdr_white_nits)) ? sdr_white_nits : 80.0f;
}

float DisplayColorState::EffectivePeakNits(float peak_nits_override) const noexcept {
    if (peak_nits_override > 0.0f && std::isfinite(peak_nits_override)) {
        return peak_nits_override;
    }
    const float white = EffectiveSdrWhiteNits();
    float peak = (max_luminance_nits > white && std::isfinite(max_luminance_nits))
                     ? max_luminance_nits
                     : white;
    if (is_hdr_active && peak < 400.0f) {
        peak = 1000.0f;
    }
    return peak;
}

float DisplayColorState::HdrHeadroomStops(float peak_nits_override) const noexcept {
    const float white = EffectiveSdrWhiteNits();
    if ((!is_hdr_active && peak_nits_override <= 0.0f) || white <= 0.0f) {
        return 0.0f;
    }
    const float ratio = EffectivePeakNits(peak_nits_override) / white;
    return (ratio > 1.0f) ? std::log2(ratio) : 0.0f;
}

bool CrossMonitorReloadDebouncer::ShouldTriggerReload(float new_headroom_stops,
                                                      uint64_t now_ms) noexcept {
    if (!std::isfinite(new_headroom_stops)) return false;
    if (!has_baseline) {
        has_baseline = true;
        last_headroom_stops = new_headroom_stops;
        last_reload_ms = now_ms;
        return false;
    }
    if (std::fabs(new_headroom_stops - last_headroom_stops) < 0.05f) {
        return false;
    }
    if (now_ms >= last_reload_ms && (now_ms - last_reload_ms) < 250u) {
        return false;
    }
    last_headroom_stops = new_headroom_stops;
    last_reload_ms = now_ms;
    return true;
}

void CrossMonitorReloadDebouncer::Reset() noexcept {
    last_reload_ms = 0;
    last_headroom_stops = -1.0f;
    has_baseline = false;
}

std::unique_ptr<IDisplayColorMonitor> CreateWin32DisplayColorMonitor() {
    return std::make_unique<Win32DisplayColorMonitor>();
}

} // namespace qv::pal
