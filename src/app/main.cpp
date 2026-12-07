#include "qv_codecs/decoder.h"
#include "qv_core/command_bus.h"
#include "qv_core/config_store.h"
#include "qv_pal/platform.h"
#include "qv_rhi/rhi_device.h"
#include "qv_ui/ui_root.h"
#include <windows.h>

int WINAPI wWinMain(HINSTANCE hInstance, HINSTANCE hPrevInstance, PWSTR lpCmdLine, int nCmdShow) {
    (void)hInstance;
    (void)hPrevInstance;
    (void)lpCmdLine;
    (void)nCmdShow;

    // M0 skeleton bootstrap: verifies 5-layer DAG linkage and minimal static IAT.
    qv::core::ConfigStore cfg;
    auto bus = qv::core::CreateCommandBus();
    const uint32_t ver_sum = qv::codecs::GetCodecsLayerVersion() +
                             qv::rhi::GetRhiLayerVersion() +
                             qv::ui::GetUiLayerVersion();
    (void)cfg;
    (void)bus;
    return (ver_sum > 0) ? 0 : 1;
}
