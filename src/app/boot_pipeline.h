#pragma once
#include "viewer_session.h"
#include <memory>
#include <string_view>

namespace qv::app {

// Executes the Dual-Stage Zero-Wait First Frame boot sequence for a new ViewerSession:
//   1. Synchronous 64 KiB header probe (< 0.5 ms) for exact initial window geometry.
//   2. Parallel fan-out: RHI MINIMUM_POWER async init + Lane 0 Frame 0 BGRA8 decode + hidden HWND creation.
//   3. Attaches window & boot slot to ViewerSession so Frame 0 unveils synchronously in WM_PAINT.
std::unique_ptr<ViewerSession> BootCreateViewerWindow(
    AppServices& services,
    std::string_view initial_path_utf8);

} // namespace qv::app
