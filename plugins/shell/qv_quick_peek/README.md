# Quick Peek (`com.quickview.shell.quick_peek`)

Ultra-lightweight QuickLook-style instant file preview for Windows Explorer & Desktop.

## Architecture
- **`QuickViewPeek.exe`**: Pure Win32 resident trigger daemon linking **only** `kernel32.dll` and `user32.dll` (< 0.5 MB Private Working Set, 0.00% idle CPU, zero keyboard hooks).
- **`qv_quick_peek.qvx`**: Lazy-loaded QVX v3 control, autostart manager (HKCU `Run` for unpackaged / WinRT `StartupTask` for MSIX), and Win11 multi-tab `IShellWindows` selection resolver (never loaded during normal QuickView startups).
- **`QuickView.exe --peek-viewer`**: Reuses QuickView's full native rendering & plugin decoder pipeline, stays warm for 45 seconds after hide for instant re-open, then exits cleanly to 0 MB.
