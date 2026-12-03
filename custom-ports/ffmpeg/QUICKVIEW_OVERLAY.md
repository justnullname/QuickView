# QuickView FFmpeg Overlay Port Notes

This overlay port mirrors upstream `vcpkg/ports/ffmpeg` (vcpkg baseline `2f8bf7a5bad48aaef99d80b221fca712f016ab8f`) with **one isolated modification** in `portfile.cmake` (lines 688-698):

- Appends `--disable-everything --disable-programs --disable-network`
- Explicitly enables only the decode-only subset needed by `media_ffmpeg.qvx` (HEIF/HEVC still images + future `QVX_IFACE_MEDIA_STREAM` video preview):
  - **HW Accel**: `hevc_d3d11va`, `hevc_d3d11va2`, `h264_d3d11va`, `h264_d3d11va2`, `av1_d3d11va`, `av1_d3d11va2`, `vp9_d3d11va`, `vp9_d3d11va2`
  - **Decoders**: `hevc`, `h264`, `av1`, `vp9`, `mjpeg`, `png`
  - **Parsers**: `hevc`, `h264`, `av1`, `vp9`
  - **Demuxers**: `mov`, `matroska`, `webm`, `avi`, `mpegts`, `flv`
  - **Protocol**: `file`

When bumping `vcpkg.json` `builtin-baseline`, refresh this directory from upstream `ports/ffmpeg` and re-apply that single `OPTIONS` block.
