# QuickView v7.0 Strict 5-Layer Microkernel DAG
# Zero dependency on legacy QuickView/ directory.

function(qv7_apply_common_flags target_name opt_mode)
    set_target_properties(${target_name} PROPERTIES
        CXX_STANDARD 23
        CXX_STANDARD_REQUIRED ON
        CXX_EXTENSIONS OFF
    )

    if(MSVC OR CMAKE_CXX_COMPILER_ID MATCHES "Clang")
        target_compile_options(${target_name} PRIVATE
            /W4 /WX /utf-8 /Gw /Gy /permissive-
            /clang:-fno-ident
            /clang:-Wunused-function
            /clang:-Wunused-variable
            /clang:-Wunused-parameter
            /clang:-Wunused-private-field
        )

        # Production targets enforce strict -fno-exceptions -fno-rtti; GTest runner keeps RTTI for gtest-printers std::any.
        if(NOT "${opt_mode}" STREQUAL "GTEST")
            target_compile_options(${target_name} PRIVATE
                /GR- /EHs-c-
                /clang:-fno-exceptions
                /clang:-fno-rtti
            )
        endif()

        if(ENABLE_ASAN)
            target_compile_options(${target_name} PRIVATE
                -fsanitize=address
                /Oy- /Od /fp:precise
                -D_DISABLE_STRING_ANNOTATION
                -D_DISABLE_VECTOR_ANNOTATION
                -D_DISABLE_OPTIONAL_ANNOTATION
                -D_DISABLE_DEQUE_ANNOTATION
            )
        elseif(ENABLE_LTO)
            if(ENABLE_SECURITY_COOKIE)
                set(_qv7_gs "/GS")
            else()
                set(_qv7_gs "/GS-")
            endif()

            if("${opt_mode}" STREQUAL "SIZE")
                set(_qv7_opt "/clang:-Oz")
            else()
                set(_qv7_opt "/O2")
            endif()

            if("${opt_mode}" STREQUAL "GTEST")
                target_compile_options(${target_name} PRIVATE
                    ${_qv7_opt} /Zc:inline /fp:precise ${_qv7_gs} /Z7
                    /clang:-flto=full
                )
            else()
                target_compile_options(${target_name} PRIVATE
                    ${_qv7_opt} /Zc:inline /fp:fast ${_qv7_gs} /Z7
                    /clang:-flto=full
                    /clang:-fwhole-program-vtables
                    /clang:-fvirtual-function-elimination
                )
            endif()
        endif()
    endif()

    if(WIN32 AND ADAPTIVE_MSVC_INCLUDE_PATHS)
        target_include_directories(${target_name} SYSTEM PRIVATE ${ADAPTIVE_MSVC_INCLUDE_PATHS})
    endif()
endfunction()

function(qv7_link_asan_runtime target_name)
    if(ENABLE_ASAN AND (MSVC OR CMAKE_CXX_COMPILER_ID MATCHES "Clang"))
        if(DEFINED ENV{LLVM_INSTALL_DIR} AND DEFINED ENV{LLVM_VERSION})
            set(_qv7_asan_dir "$ENV{LLVM_INSTALL_DIR}/lib/clang/$ENV{LLVM_VERSION}/lib/windows")
            target_link_directories(${target_name} PRIVATE ${_qv7_asan_dir})
        endif()

        if(CMAKE_SIZEOF_VOID_P EQUAL 8)
            if(CMAKE_SYSTEM_PROCESSOR MATCHES "aarch64|ARM64")
                set(_qv7_asan_arch "aarch64")
            else()
                set(_qv7_asan_arch "x86_64")
            endif()
        else()
            set(_qv7_asan_arch "i386")
        endif()

        target_link_libraries(${target_name} PRIVATE
            clang_rt.asan_dynamic-${_qv7_asan_arch}.lib
            clang_rt.asan_dynamic_runtime_thunk-${_qv7_asan_arch}.lib
        )

        # Auto-stage clang ASan runtime DLL next to executable so ctest runs cleanly out-of-the-box.
        get_filename_component(_qv7_clang_bin "${CMAKE_CXX_COMPILER}" DIRECTORY)
        get_filename_component(_qv7_llvm_root "${_qv7_clang_bin}" DIRECTORY)
        file(GLOB _qv7_asan_dll_candidates
            "${_qv7_llvm_root}/lib/clang/*/lib/windows/clang_rt.asan_dynamic-${_qv7_asan_arch}.dll"
        )
        if(_qv7_asan_dll_candidates)
            list(GET _qv7_asan_dll_candidates 0 _qv7_asan_dll)
            add_custom_command(TARGET ${target_name} POST_BUILD
                COMMAND ${CMAKE_COMMAND} -E copy_if_different
                    "${_qv7_asan_dll}"
                    "$<TARGET_FILE_DIR:${target_name}>"
                COMMENT "Staging ASan runtime DLL for ${target_name}"
            )
        endif()
    endif()
endfunction()

# ============================================================================
# Minimal Third-Party C99 JSON Engine: qv_yyjson (PRIVATE to qv_core, -Oz)
# ============================================================================
add_library(qv_yyjson STATIC
    "${CMAKE_SOURCE_DIR}/third_party/yyjson/yyjson.c"
)
set_target_properties(qv_yyjson PROPERTIES
    C_STANDARD 99
    C_STANDARD_REQUIRED ON
    C_EXTENSIONS OFF
)
target_include_directories(qv_yyjson PUBLIC
    "${CMAKE_SOURCE_DIR}/third_party/yyjson"
)
target_compile_definitions(qv_yyjson PUBLIC
    YYJSON_DISABLE_UTILS=1
    YYJSON_DISABLE_INCR_READER=1
    YYJSON_DISABLE_FILE=1
    YYJSON_DISABLE_FAST_FP_CONV=1
)
if(MSVC OR CMAKE_C_COMPILER_ID MATCHES "Clang")
    target_compile_options(qv_yyjson PRIVATE /W0 /utf-8 /Gw /Gy /FIstdio.h /clang:-fno-ident)
    if(ENABLE_ASAN)
        target_compile_options(qv_yyjson PRIVATE -fsanitize=address /Oy- /Od)
    elseif(ENABLE_LTO)
        if(ENABLE_SECURITY_COOKIE)
            set(_qv7_yy_gs "/GS")
        else()
            set(_qv7_yy_gs "/GS-")
        endif()
        target_compile_options(qv_yyjson PRIVATE
            /clang:-Oz /Zc:inline ${_qv7_yy_gs} /Z7 /clang:-flto=full
        )
    endif()
endif()
if(WIN32 AND ADAPTIVE_MSVC_INCLUDE_PATHS)
    target_include_directories(qv_yyjson SYSTEM PRIVATE ${ADAPTIVE_MSVC_INCLUDE_PATHS})
endif()

# ============================================================================
# Layer 1: qv_core (Pure C++23, ZERO Windows/D3D/D2D dependencies)
# ============================================================================
add_library(qv_core STATIC
    core/src/str_util.cpp
    core/src/pixel_frame.cpp
    core/src/config_store.cpp
    core/src/config_json.cpp
    core/src/hotkey_table.cpp
    core/src/mouse_gesture_table.cpp
    core/src/command_bus.cpp
    core/src/plugin_registry.cpp
    core/src/plugin_registry_cache.cpp
    core/src/ocr_service.cpp
    core/src/plugin_host.cpp
    core/src/memory_governor.cpp
    core/src/job_scheduler.cpp
    core/src/input_arbiter.cpp
    core/src/viewport_physics.cpp
    core/src/frame_cache.cpp
    core/src/file_navigator.cpp
    core/src/format_registry.cpp
    core/src/raw_pairing.cpp
    core/src/mip_pyramid.cpp
    core/src/tile_scheduler.cpp
    core/src/theme_system.cpp
)
target_include_directories(qv_core PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/core/include"
    "${CMAKE_CURRENT_SOURCE_DIR}/core/plugin/abi"
)
target_link_libraries(qv_core PRIVATE qv_yyjson)
qv7_apply_common_flags(qv_core SIZE)

# ============================================================================
# Layer 2A: qv_codecs (Pure C++23, depends ONLY on qv_core)
# ============================================================================
add_library(qv_codecs STATIC
    codecs/src/wuffs_impl.cpp
    codecs/src/simd_pixel_ops.cpp
    codecs/src/simd_float_ops.cpp
    codecs/src/exif_parser.cpp
    codecs/src/exif_gps.cpp
    codecs/src/exif_seekable.cpp
    codecs/src/metadata_probe.cpp
    codecs/src/metadata_isobmff.cpp
    codecs/src/codec_registry.cpp
    codecs/src/preview_extractor.cpp
    codecs/src/codec_jpeg.cpp
    codecs/src/codec_png_fast.cpp
    codecs/src/codec_wuffs.cpp
    codecs/src/codec_webp.cpp
    codecs/src/codec_jxl.cpp
    codecs/src/codec_jxl_guard.cpp
    codecs/src/codec_avif.cpp
    codecs/src/anim_webp.cpp
    codecs/src/anim_avif.cpp
    codecs/src/anim_jxl.cpp
    codecs/src/anim_wuffs.cpp
    codecs/src/codec_tiff_lzw.cpp
    codecs/src/codec_tiff_decode.cpp
    codecs/src/codec_tiff.cpp
    codecs/src/codec_psd.cpp
    codecs/src/codec_exr_hdr.cpp
    codecs/src/codec_ico_ani.cpp
    codecs/src/codec_stb_eps_tga.cpp
    codecs/src/codec_raw.cpp
    codecs/src/svg_classifier.cpp
    codecs/src/codec_svg.cpp
    codecs/src/archive_vfs.cpp
    codecs/src/archive_vfs_path.cpp
    codecs/src/color_math.cpp
    codecs/src/hdr_peak_scan.cpp
    codecs/src/color_pipeline.cpp
)
target_include_directories(qv_codecs PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/codecs/include"
)
target_include_directories(qv_codecs PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/codecs/src"
)
target_include_directories(qv_codecs SYSTEM PRIVATE
    "${CMAKE_SOURCE_DIR}/third_party/wuffs/release/c"
    "${CMAKE_SOURCE_DIR}/third_party/stb"
)
target_link_libraries(qv_codecs
    PUBLIC
        qv_core
    PRIVATE
        hwy::hwy
        libjpeg-turbo::turbojpeg-static
        WebP::webpdemux
        WebP::webpdecoder
        libjxl::jxl
        libjxl::jxl_threads
        libjxl::jxl_cms
        brotli::common
        brotli::dec
        lcms2::lcms2
        avif
        dav1d::dav1d
        yuv
        libraw::raw
        tinyexr
        unrar-mini
        ZLIB::ZLIB
        lunasvg::lunasvg
)
qv7_apply_common_flags(qv_codecs SPEED)
if(ENABLE_LTO AND (MSVC OR CMAKE_CXX_COMPILER_ID MATCHES "Clang"))
    set_source_files_properties(
        codecs/src/archive_vfs.cpp
        codecs/src/archive_vfs_path.cpp
        codecs/src/codec_jxl_guard.cpp
        codecs/src/exif_gps.cpp
        codecs/src/exif_seekable.cpp
        codecs/src/metadata_probe.cpp
        codecs/src/metadata_isobmff.cpp
        codecs/src/color_pipeline.cpp
        codecs/src/svg_classifier.cpp
        codecs/src/codec_svg.cpp
        codecs/src/codec_ico_ani.cpp
        codecs/src/codec_psd.cpp
        codecs/src/codec_raw.cpp
        PROPERTIES COMPILE_OPTIONS "/clang:-Oz"
    )
endif()

# ============================================================================
# Layer 2B: qv_rhi (D3D11/DComp Thin RHI, depends ONLY on qv_core, ZERO d2d1)
# ============================================================================
find_package(Python3 COMPONENTS Interpreter REQUIRED)
set(_qv7_gen_shader_dir "${CMAKE_CURRENT_BINARY_DIR}/generated_shaders")
set(_qv7_uber_canvas_hdr "${_qv7_gen_shader_dir}/uber_canvas_bytecode.h")
set(_qv7_analysis_cs_hdr "${_qv7_gen_shader_dir}/image_analysis_bytecode.h")
set(_qv7_kawase_hdr "${_qv7_gen_shader_dir}/kawase_blur_bytecode.h")
set(_qv7_sdf_glass_hdr "${_qv7_gen_shader_dir}/sdf_liquid_glass_bytecode.h")
set(_qv7_glyph_quad_hdr "${_qv7_gen_shader_dir}/glyph_icon_quad_bytecode.h")
set(_qv7_ui_tex_quad_hdr "${_qv7_gen_shader_dir}/ui_textured_quad_bytecode.h")
set(_qv7_premul_alpha_hdr "${_qv7_gen_shader_dir}/premultiply_alpha_bytecode.h")
set(_qv7_tonemap_hlsli "${CMAKE_CURRENT_SOURCE_DIR}/rhi/shaders/tone_map_common.hlsli")
add_custom_command(
    OUTPUT "${_qv7_uber_canvas_hdr}"
    COMMAND "${Python3_EXECUTABLE}" "${CMAKE_SOURCE_DIR}/tools/v7_gates/compile_hlsl_to_header.py"
        --hlsl "${CMAKE_CURRENT_SOURCE_DIR}/rhi/shaders/uber_canvas.hlsl"
        --out "${_qv7_uber_canvas_hdr}"
        --spec "VSMain:vs_5_0:kUberCanvasVsBytecode"
        --spec "PSMain:ps_5_0:kUberCanvasPsBytecode"
    DEPENDS
        "${CMAKE_CURRENT_SOURCE_DIR}/rhi/shaders/uber_canvas.hlsl"
        "${_qv7_tonemap_hlsli}"
        "${CMAKE_SOURCE_DIR}/tools/v7_gates/compile_hlsl_to_header.py"
    COMMENT "Offline FXC compiling uber_canvas.hlsl -> uber_canvas_bytecode.h"
    VERBATIM
)
add_custom_command(
    OUTPUT "${_qv7_analysis_cs_hdr}"
    COMMAND "${Python3_EXECUTABLE}" "${CMAKE_SOURCE_DIR}/tools/v7_gates/compile_hlsl_to_header.py"
        --hlsl "${CMAKE_CURRENT_SOURCE_DIR}/rhi/shaders/image_analysis_cs.hlsl"
        --out "${_qv7_analysis_cs_hdr}"
        --spec "CSHistogram256:cs_5_0:kHistogram256CsBytecode"
        --spec "CSGamutCoarse:cs_5_0:kGamutCoarseCsBytecode"
        --spec "CSGamutFine:cs_5_0:kGamutFineCsBytecode"
    DEPENDS
        "${CMAKE_CURRENT_SOURCE_DIR}/rhi/shaders/image_analysis_cs.hlsl"
        "${_qv7_tonemap_hlsli}"
        "${CMAKE_SOURCE_DIR}/tools/v7_gates/compile_hlsl_to_header.py"
    COMMENT "Offline FXC compiling image_analysis_cs.hlsl -> image_analysis_bytecode.h"
    VERBATIM
)
add_custom_command(
    OUTPUT "${_qv7_kawase_hdr}"
    COMMAND "${Python3_EXECUTABLE}" "${CMAKE_SOURCE_DIR}/tools/v7_gates/compile_hlsl_to_header.py"
        --hlsl "${CMAKE_CURRENT_SOURCE_DIR}/rhi/shaders/kawase_blur.hlsl"
        --out "${_qv7_kawase_hdr}"
        --spec "VSMain:vs_5_0:kKawaseVsBytecode"
        --spec "PSDownsample:ps_5_0:kKawaseDownPsBytecode"
        --spec "PSUpsample:ps_5_0:kKawaseUpPsBytecode"
        --spec "PSLumaDownsample:ps_5_0:kKawaseLumaPsBytecode"
    DEPENDS
        "${CMAKE_CURRENT_SOURCE_DIR}/rhi/shaders/kawase_blur.hlsl"
        "${CMAKE_SOURCE_DIR}/tools/v7_gates/compile_hlsl_to_header.py"
    COMMENT "Offline FXC compiling kawase_blur.hlsl -> kawase_blur_bytecode.h"
    VERBATIM
)
add_custom_command(
    OUTPUT "${_qv7_sdf_glass_hdr}"
    COMMAND "${Python3_EXECUTABLE}" "${CMAKE_SOURCE_DIR}/tools/v7_gates/compile_hlsl_to_header.py"
        --hlsl "${CMAKE_CURRENT_SOURCE_DIR}/rhi/shaders/sdf_liquid_glass.hlsl"
        --out "${_qv7_sdf_glass_hdr}"
        --spec "VSMain:vs_5_0:kSdfGlassVsBytecode"
        --spec "PSMain:ps_5_0:kSdfGlassPsBytecode"
    DEPENDS
        "${CMAKE_CURRENT_SOURCE_DIR}/rhi/shaders/sdf_liquid_glass.hlsl"
        "${CMAKE_SOURCE_DIR}/tools/v7_gates/compile_hlsl_to_header.py"
    COMMENT "Offline FXC compiling sdf_liquid_glass.hlsl -> sdf_liquid_glass_bytecode.h"
    VERBATIM
)
add_custom_command(
    OUTPUT "${_qv7_glyph_quad_hdr}"
    COMMAND "${Python3_EXECUTABLE}" "${CMAKE_SOURCE_DIR}/tools/v7_gates/compile_hlsl_to_header.py"
        --hlsl "${CMAKE_CURRENT_SOURCE_DIR}/rhi/shaders/glyph_icon_quad.hlsl"
        --out "${_qv7_glyph_quad_hdr}"
        --spec "VSMain:vs_5_0:kGlyphQuadVsBytecode"
        --spec "PSMain:ps_5_0:kGlyphQuadPsBytecode"
    DEPENDS
        "${CMAKE_CURRENT_SOURCE_DIR}/rhi/shaders/glyph_icon_quad.hlsl"
        "${CMAKE_SOURCE_DIR}/tools/v7_gates/compile_hlsl_to_header.py"
    COMMENT "Offline FXC compiling glyph_icon_quad.hlsl -> glyph_icon_quad_bytecode.h"
    VERBATIM
)
add_custom_command(
    OUTPUT "${_qv7_ui_tex_quad_hdr}"
    COMMAND "${Python3_EXECUTABLE}" "${CMAKE_SOURCE_DIR}/tools/v7_gates/compile_hlsl_to_header.py"
        --hlsl "${CMAKE_CURRENT_SOURCE_DIR}/rhi/shaders/ui_textured_quad.hlsl"
        --out "${_qv7_ui_tex_quad_hdr}"
        --spec "VSMain:vs_5_0:kUiTexQuadVsBytecode"
        --spec "PSMain:ps_5_0:kUiTexQuadPsBytecode"
    DEPENDS
        "${CMAKE_CURRENT_SOURCE_DIR}/rhi/shaders/ui_textured_quad.hlsl"
        "${CMAKE_SOURCE_DIR}/tools/v7_gates/compile_hlsl_to_header.py"
    COMMENT "Offline FXC compiling ui_textured_quad.hlsl -> ui_textured_quad_bytecode.h"
    VERBATIM
)
add_custom_command(
    OUTPUT "${_qv7_premul_alpha_hdr}"
    COMMAND "${Python3_EXECUTABLE}" "${CMAKE_SOURCE_DIR}/tools/v7_gates/compile_hlsl_to_header.py"
        --hlsl "${CMAKE_CURRENT_SOURCE_DIR}/rhi/shaders/premultiply_alpha.hlsl"
        --out "${_qv7_premul_alpha_hdr}"
        --spec "VSMain:vs_5_0:kPremultiplyAlphaVsBytecode"
        --spec "PSMain:ps_5_0:kPremultiplyAlphaPsBytecode"
    DEPENDS
        "${CMAKE_CURRENT_SOURCE_DIR}/rhi/shaders/premultiply_alpha.hlsl"
        "${CMAKE_SOURCE_DIR}/tools/v7_gates/compile_hlsl_to_header.py"
    COMMENT "Offline FXC compiling premultiply_alpha.hlsl -> premultiply_alpha_bytecode.h"
    VERBATIM
)
add_custom_target(qv_rhi_shaders DEPENDS
    "${_qv7_uber_canvas_hdr}"
    "${_qv7_analysis_cs_hdr}"
    "${_qv7_kawase_hdr}"
    "${_qv7_sdf_glass_hdr}"
    "${_qv7_glyph_quad_hdr}"
    "${_qv7_ui_tex_quad_hdr}"
    "${_qv7_premul_alpha_hdr}"
)

add_library(qv_rhi STATIC
    rhi/src/d3d11_device.cpp
    rhi/src/rhi_processor_interop.cpp
    rhi/src/rhi_window_state.cpp
    rhi/src/dcomp_frame0_gdi.cpp
    rhi/src/dcomp_presenter.cpp
    rhi/src/texture_pool.cpp
    rhi/src/texture_premultiply_pass.cpp
    rhi/src/tile_atlas.cpp
    rhi/src/uber_canvas_pass.cpp
    rhi/src/analysis_pass.cpp
    rhi/src/svg_path_rasterizer.cpp
    rhi/src/glyph_icon_atlas.cpp
    rhi/src/blur_pyramid_cache.cpp
    rhi/src/kawase_blur_pass.cpp
    rhi/src/ui_textured_quad_pass.cpp
    rhi/src/sdf_ui_batcher.cpp
    rhi/src/sdf_ui_warp_test_helper.cpp
)
add_dependencies(qv_rhi qv_rhi_shaders)
target_compile_definitions(qv_rhi PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_include_directories(qv_rhi PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/rhi/include"
)
target_include_directories(qv_rhi PRIVATE
    "${_qv7_gen_shader_dir}"
)
target_link_libraries(qv_rhi PUBLIC qv_core)
qv7_apply_common_flags(qv_rhi SIZE)

# ============================================================================
# Layer 3: qv_ui (Pure C++23 Declarative UI, depends ONLY on qv_core & qv_rhi)
# ============================================================================
add_library(qv_ui STATIC
    ui/src/ui_tokens.cpp
    ui/src/i18n_strings.cpp
    ui/src/i18n_blob_en.cpp
    ui/src/i18n_blob_zh_cn.cpp
    ui/src/i18n_blob_zh_tw.cpp
    ui/src/i18n_blob_ja.cpp
    ui/src/i18n_blob_ru.cpp
    ui/src/i18n_blob_de.cpp
    ui/src/i18n_blob_es.cpp
    ui/src/i18n_blob_fr.cpp
    ui/src/icon_library.cpp
    ui/src/widgets.cpp
    ui/src/toolbar_view.cpp
    ui/src/toolbar_layout.cpp
    ui/src/toolbar_playback_bar.cpp
    ui/src/hud_osd.cpp
    ui/src/debug_hud.cpp
    ui/src/canvas_overlay.cpp
    ui/src/info_panel.cpp
    ui/src/info_rows_builder.cpp
    ui/src/info_lite_builder.cpp
    ui/src/info_hdr_builder.cpp
    ui/src/info_histogram.cpp
    ui/src/minimap_view.cpp
    ui/src/gallery_filmstrip.cpp
    ui/src/gallery_hotspot.cpp
    ui/src/gallery_grid_input.cpp
    ui/src/gallery_view.cpp
    ui/src/gallery_detail_format.cpp
    ui/src/context_menu_view.cpp
    ui/src/context_menu_controller.cpp
    ui/src/text_field.cpp
    ui/src/gesture_wheel_view.cpp
    ui/src/modal_views.cpp
    ui/src/settings_schema.cpp
    ui/src/settings_schema_more.cpp
    ui/src/settings_view.cpp
    ui/src/settings_view_editors.cpp
    ui/src/settings_view_ext_actions.cpp
    ui/src/settings_view_gestures.cpp
    ui/src/settings_view_popup.cpp
    ui/src/settings_view_input.cpp
    ui/src/settings_view_plugins.cpp
    ui/src/settings_view_plugins_input.cpp
    ui/src/window_controls_view.cpp
    ui/src/ui_root.cpp
)
target_include_directories(qv_ui PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/ui/include"
)
target_link_libraries(qv_ui PUBLIC qv_core qv_rhi)
qv7_apply_common_flags(qv_ui SIZE)

# ============================================================================
# Layer 4: qv_pal_win32 (Win32 Edge PAL, depends on qv_core & qv_rhi)
# ============================================================================
add_library(qv_pal_win32 STATIC
    pal_win32/src/win_utf8.cpp
    pal_win32/src/win_atomic_io.cpp
    pal_win32/src/win_dll_loader.cpp
    pal_win32/src/win_vmem.cpp
    pal_win32/src/win_platform.cpp
    pal_win32/src/win_dir_watcher.cpp
    pal_win32/src/process_router.cpp
    pal_win32/src/win_dwm_backdrop.cpp
    pal_win32/src/win_dwrite_rasterizer.cpp
    pal_win32/src/win_window.cpp
    pal_win32/src/win_window_input.cpp
    pal_win32/src/win_window_sizing.cpp
    pal_win32/src/win_ime.cpp
    pal_win32/src/win_popup_window.cpp
    pal_win32/src/win_shell_ops.cpp
    pal_win32/src/display_color_monitor.cpp
    pal_win32/src/explorer_cursor.cpp
    pal_win32/src/webview_svg_host.cpp
    pal_win32/src/webview_svg_policy.cpp
    pal_win32/src/fallback/winrt_pdf_fallback.cpp
    pal_win32/src/fallback/winrt_ocr_fallback.cpp
    pal_win32/src/fallback/metafile_gdiplus.cpp
    pal_win32/src/fallback/wic_fallback.cpp
)
target_include_directories(qv_pal_win32 PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/pal_win32/include"
)
target_include_directories(qv_pal_win32 SYSTEM PRIVATE
    "${CMAKE_SOURCE_DIR}/third_party/webview2"
)
set(_qv7_wv2_arch "win-x64")
if(CMAKE_SYSTEM_PROCESSOR MATCHES "aarch64|ARM64")
    set(_qv7_wv2_arch "win-arm64")
endif()
set(_qv7_wv2_lib "${CMAKE_SOURCE_DIR}/third_party/webview2/${_qv7_wv2_arch}/WebView2LoaderStatic.lib")
target_link_libraries(qv_pal_win32 PUBLIC qv_core qv_rhi PRIVATE ZLIB::ZLIB "${_qv7_wv2_lib}")
target_compile_definitions(qv_pal_win32 PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
qv7_apply_common_flags(qv_pal_win32 SIZE)

# ============================================================================
# Layer 5: QuickView7 (Minimal Static IAT: kernel32, user32, gdi32, ntdll)
# ============================================================================
add_executable(QuickView7 WIN32
    app/main.cpp
    app/boot_pipeline.cpp
    app/viewer_session.cpp
    app/viewer_session_jobs.cpp
    app/viewer_session_input.cpp
    app/viewer_color_bridge.cpp
    app/viewer_titan_bridge.cpp
    app/viewer_titan_master.cpp
    app/viewer_media_bridge.cpp
    app/viewer_toolbar_commands.cpp
    app/viewer_gallery_bridge.cpp
    app/viewer_gallery_metadata.cpp
    app/viewer_metadata_bridge.cpp
    app/viewer_info_meta.cpp
    app/viewer_thumb_cache.cpp
    app/viewer_config_bridge.cpp
    app/viewer_panel_sync.cpp
    app/viewer_input_router.cpp
    app/viewer_mouse_gestures.cpp
    app/viewer_context_menu.cpp
    app/viewer_context_builder.cpp
    app/viewer_context_commands.cpp
    app/viewer_modal_bridge.cpp
    app/viewer_settings_bridge.cpp
    app/viewer_plugin_bridge.cpp
    app/viewer_plugin_decoder.cpp
    app/viewer_book_mode.cpp
    app/viewer_sr_bridge.cpp
    app/viewer_ocr_bridge.cpp
    app/viewer_ui_bridge.cpp
    app/bench_hooks.cpp
    app/res/QuickView7.rc
)
    target_link_libraries(QuickView7 PRIVATE
        qv_pal_win32
        qv_ui
        qv_rhi
        qv_codecs
        qv_core
        kernel32.lib
        user32.lib
        gdi32.lib
        ntdll.lib
        advapi32.lib
        ole32.lib
        version.lib
        shell32.lib
        shlwapi.lib
        delayimp.lib
    )
target_compile_definitions(QuickView7 PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
qv7_apply_common_flags(QuickView7 SIZE)
qv7_link_asan_runtime(QuickView7)

if(MSVC OR CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    set(_qv7_arch_flag "/machine:x64")
    if(CMAKE_SYSTEM_PROCESSOR MATCHES "aarch64|ARM64")
        set(_qv7_arch_flag "/machine:ARM64")
    endif()
    target_link_options(QuickView7 PRIVATE
        /SUBSYSTEM:WINDOWS
        ${_qv7_arch_flag}
        /STACK:4194304
        /DYNAMICBASE /NXCOMPAT
        /DELAYLOAD:ws2_32.dll
        /DELAYLOAD:advapi32.dll
        /DELAYLOAD:ole32.dll
        /DELAYLOAD:version.dll
        /DELAYLOAD:shell32.dll
        /DELAYLOAD:shlwapi.dll
    )
    if(ENABLE_LTO)
        target_link_options(QuickView7 PRIVATE
            /DEBUG /OPT:REF /OPT:ICF /opt:lldlto=3 /opt:lldltojobs=1
            "/MAP:${CMAKE_BINARY_DIR}/QuickView7.map"
        )
    endif()
endif()

# ============================================================================
# v7 Unit Tests (QuickView7Tests — ASan Mandatory Gate)
# ============================================================================
if(TARGET GTest::gtest_main)
    add_executable(QuickView7Tests
        tests_v7/ConfigStoreTests.cpp
        tests_v7/CommandBusTests.cpp
        tests_v7/InputArbiterTests.cpp
        tests_v7/MemoryGovernorTests.cpp
        tests_v7/StrUtilAndExtTests.cpp
        tests_v7/ViewportPhysicsTests.cpp
        tests_v7/NavigatorAndCacheTests.cpp
        tests_v7/BasicCodecTests.cpp
        tests_v7/SimdAndPngFastTests.cpp
        tests_v7/CodecSecurityAndLimitsTests.cpp
        tests_v7/ArchiveVfsTests.cpp
        tests_v7/RawPairingTests.cpp
        tests_v7/MipPyramidTests.cpp
        tests_v7/JxlAvifAndAnimTests.cpp
        tests_v7/PalAndRouterTests.cpp
        tests_v7/RhiTakeoverTests.cpp
        tests_v7/MultiWindowRhiTests.cpp
        tests_v7/ColorPipelineTests.cpp
        tests_v7/SvgAndFallbackTests.cpp
        tests_v7/WebViewSvgPolicyTests.cpp
        tests_v7/SharpnessMtfTests.cpp
        tests_v7/SdfAtlasTests.cpp
        tests_v7/GlassEngineTests.cpp
        tests_v7/ThemeSystemTests.cpp
        tests_v7/UiLayoutAndPolicyTests.cpp
        tests_v7/MetadataAndI18nTests.cpp
        tests_v7/SettingsViewTests.cpp
        tests_v7/ThumbCacheAndPrimarySwapTests.cpp
        tests_v7/PluginHostV7Tests.cpp
        tests_v7/AiAndOcrPluginsTests.cpp
        app/viewer_session.cpp
        app/viewer_session_jobs.cpp
        app/viewer_session_input.cpp
        app/viewer_color_bridge.cpp
        app/viewer_titan_bridge.cpp
        app/viewer_titan_master.cpp
        app/viewer_media_bridge.cpp
        app/viewer_toolbar_commands.cpp
        app/viewer_gallery_bridge.cpp
        app/viewer_gallery_metadata.cpp
        app/viewer_metadata_bridge.cpp
        app/viewer_info_meta.cpp
        app/viewer_thumb_cache.cpp
        app/viewer_config_bridge.cpp
        app/viewer_panel_sync.cpp
        app/viewer_input_router.cpp
        app/viewer_mouse_gestures.cpp
        app/viewer_context_menu.cpp
        app/viewer_context_builder.cpp
        app/viewer_context_commands.cpp
        app/viewer_modal_bridge.cpp
        app/viewer_settings_bridge.cpp
        app/viewer_plugin_bridge.cpp
        app/viewer_plugin_decoder.cpp
        app/viewer_book_mode.cpp
        app/viewer_sr_bridge.cpp
        app/viewer_ocr_bridge.cpp
        app/viewer_ui_bridge.cpp
        app/bench_hooks.cpp
    )
    set_source_files_properties(
        app/viewer_session.cpp
        app/viewer_session_jobs.cpp
        app/viewer_session_input.cpp
        app/viewer_color_bridge.cpp
        app/viewer_titan_bridge.cpp
        app/viewer_titan_master.cpp
        app/viewer_media_bridge.cpp
        app/viewer_toolbar_commands.cpp
        app/viewer_gallery_bridge.cpp
        app/viewer_gallery_metadata.cpp
        app/viewer_metadata_bridge.cpp
        app/viewer_info_meta.cpp
        app/viewer_thumb_cache.cpp
        app/viewer_config_bridge.cpp
        app/viewer_panel_sync.cpp
        app/viewer_input_router.cpp
        app/viewer_mouse_gestures.cpp
        app/viewer_context_menu.cpp
        app/viewer_context_builder.cpp
        app/viewer_context_commands.cpp
        app/viewer_modal_bridge.cpp
        app/viewer_settings_bridge.cpp
        app/viewer_plugin_bridge.cpp
        app/viewer_plugin_decoder.cpp
        app/viewer_book_mode.cpp
        app/viewer_sr_bridge.cpp
        app/viewer_ocr_bridge.cpp
        app/viewer_ui_bridge.cpp
        app/bench_hooks.cpp
        PROPERTIES COMPILE_DEFINITIONS "UNICODE;_UNICODE;WIN32_LEAN_AND_MEAN;NOMINMAX"
    )
    target_include_directories(QuickView7Tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/app")
    target_link_libraries(QuickView7Tests PRIVATE
        qv_core
        qv_codecs
        qv_rhi
        qv_ui
        qv_pal_win32
        libjpeg-turbo::turbojpeg-static
        ZLIB::ZLIB
        GTest::gtest_main
        GTest::gtest
        kernel32.lib
        user32.lib
        gdi32.lib
        advapi32.lib
        ole32.lib
        version.lib
        shell32.lib
        shlwapi.lib
    )
    target_compile_definitions(QuickView7Tests PRIVATE
        GTEST_HAS_EXCEPTIONS=0
        QV_TEST_IMG_DIR="${CMAKE_SOURCE_DIR}/Local-Files/test_img"
        QV_FIXTURES_DIR="${CMAKE_SOURCE_DIR}/tests/fixtures"
        QV_MOCK_QVX_PATH="$<TARGET_FILE:qv7_mock_contributes_plugin>"
    )
    add_dependencies(QuickView7Tests qv7_mock_contributes_plugin)
    qv7_apply_common_flags(QuickView7Tests GTEST)
    qv7_link_asan_runtime(QuickView7Tests)
    if(MSVC OR CMAKE_CXX_COMPILER_ID MATCHES "Clang")
        target_link_options(QuickView7Tests PRIVATE /STACK:4194304,3670016)
    endif()
    add_test(NAME QuickView7Tests COMMAND QuickView7Tests)
endif()

# Test-only Mock QVX v3.3 plugin (.qvx) — NEVER linked into QuickView7.exe.
if(TARGET GTest::gtest_main)
    add_library(qv7_mock_contributes_plugin SHARED
        tests_v7/mock_contributes_plugin.cpp
    )
    set_target_properties(qv7_mock_contributes_plugin PROPERTIES
        PREFIX ""
        SUFFIX ".qvx"
        C_STANDARD 11
        CXX_STANDARD 23
        CXX_STANDARD_REQUIRED ON
    )
    target_include_directories(qv7_mock_contributes_plugin PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/core/plugin/abi"
    )
    target_compile_definitions(qv7_mock_contributes_plugin PRIVATE QVX_BUILDING_PLUGIN=1)
    if(ENABLE_ASAN AND (MSVC OR CMAKE_CXX_COMPILER_ID MATCHES "Clang"))
        target_compile_options(qv7_mock_contributes_plugin PRIVATE /W4 /WX /utf-8 /Oy- /Od -fsanitize=address)
        qv7_link_asan_runtime(qv7_mock_contributes_plugin)
    elseif(MSVC OR CMAKE_CXX_COMPILER_ID MATCHES "Clang")
        target_compile_options(qv7_mock_contributes_plugin PRIVATE /W4 /WX /utf-8 /clang:-Oz)
    endif()
    if(WIN32 AND ADAPTIVE_MSVC_INCLUDE_PATHS)
        target_include_directories(qv7_mock_contributes_plugin SYSTEM PRIVATE ${ADAPTIVE_MSVC_INCLUDE_PATHS})
    endif()
endif()

if(ENABLE_LTO AND (MSVC OR CMAKE_CXX_COMPILER_ID MATCHES "Clang"))
    set_source_files_properties(
        core/src/format_registry.cpp
        ui/src/settings_view_ext_actions.cpp
        core/src/ocr_service.cpp
        rhi/src/rhi_processor_interop.cpp
        pal_win32/src/fallback/winrt_ocr_fallback.cpp
        ui/src/canvas_overlay.cpp
        app/viewer_sr_bridge.cpp
        app/viewer_ocr_bridge.cpp
        core/src/plugin_registry.cpp
        core/src/plugin_registry_cache.cpp
        core/src/plugin_host.cpp
        pal_win32/src/win_dll_loader.cpp
        ui/src/settings_view_plugins.cpp
        ui/src/settings_view_plugins_input.cpp
        app/viewer_plugin_bridge.cpp
        PROPERTIES COMPILE_OPTIONS "/clang:-Oz"
    )
endif()

# ============================================================================
# Standalone Raw Decode Reference Tool (isolated from QuickView7.exe)
# ============================================================================
add_executable(QuickView7RawDecodeRef
    "${CMAKE_SOURCE_DIR}/tools/v7_gates/raw_decode_ref.cpp"
)
target_link_libraries(QuickView7RawDecodeRef PRIVATE
    qv_pal_win32
    qv_codecs
    qv_core
    kernel32.lib
    user32.lib
    gdi32.lib
    advapi32.lib
    ole32.lib
    version.lib
    shell32.lib
    shlwapi.lib
)
target_compile_definitions(QuickView7RawDecodeRef PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
qv7_apply_common_flags(QuickView7RawDecodeRef SPEED)
qv7_link_asan_runtime(QuickView7RawDecodeRef)
