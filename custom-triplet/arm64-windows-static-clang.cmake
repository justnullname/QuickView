set(VCPKG_TARGET_ARCHITECTURE arm64)
set(VCPKG_CRT_LINKAGE static)
set(VCPKG_LIBRARY_LINKAGE static)
set(VCPKG_KEEP_ENV_VARS PATH)
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)

# Adaptive Toolchain Discovery
include("${CMAKE_CURRENT_LIST_DIR}/../cmake/AdaptiveToolchain.cmake")
adaptive_inject_env()

if(ADAPTIVE_NINJA)
    set(VCPKG_MAKE_PROGRAM "${ADAPTIVE_NINJA}")
endif()

if(ADAPTIVE_NASM)
    set(VCPKG_NASM "${ADAPTIVE_NASM}")
endif()

# Toolchain paths
set(VCPKG_C_COMPILER "${ADAPTIVE_CLANG_CL}")
set(VCPKG_CXX_COMPILER "${ADAPTIVE_CLANG_CL}")
set(VCPKG_LINKER "${CMAKE_CURRENT_LIST_DIR}/../cmake/lld-link-wrapper.bat")
set(VCPKG_AR "${ADAPTIVE_LLVM_LIB}")

# Triple for cross-compilation
set(VCPKG_C_FLAGS "--target=arm64-pc-windows-msvc /DWIN32 /D_WINDOWS /W3 /utf-8 /Gw")
set(VCPKG_CXX_FLAGS "--target=arm64-pc-windows-msvc /DWIN32 /D_WINDOWS /W3 /utf-8 /Gw")

# Release flags
set(VCPKG_C_FLAGS_RELEASE "/O2 /Oi /Ob2 -flto /DNDEBUG")
set(VCPKG_CXX_FLAGS_RELEASE "/O2 /Oi /Ob2 -flto /DNDEBUG")

# LibRaw requires C++ exceptions (/EHsc), but uses neither dynamic_cast nor typeid (/GR- is safe).
# libheif uses std::dynamic_pointer_cast (/GR) and exceptions (/EHsc) internally.
if(NOT PORT STREQUAL "libheif")
    string(APPEND VCPKG_C_FLAGS_RELEASE " /GR-")
    string(APPEND VCPKG_CXX_FLAGS_RELEASE " /GR-")
endif()
if(NOT PORT STREQUAL "libraw" AND NOT PORT STREQUAL "libheif")
    string(APPEND VCPKG_C_FLAGS_RELEASE " /EHs-c-")
    string(APPEND VCPKG_CXX_FLAGS_RELEASE " /EHs-c-")
endif()

# Let vcpkg handle the machine type and other linker flags automatically
set(VCPKG_LINKER_FLAGS_RELEASE "/OPT:REF /OPT:ICF")

set(VCPKG_CMAKE_CONFIGURE_OPTIONS 
    "-DCMAKE_SYSTEM_NAME=Windows"
    "-DCMAKE_SYSTEM_PROCESSOR=ARM64"
    "-DCMAKE_C_COMPILER_TARGET=arm64-pc-windows-msvc"
    "-DCMAKE_CXX_COMPILER_TARGET=arm64-pc-windows-msvc"
    "-DCMAKE_MAKE_PROGRAM=${ADAPTIVE_NINJA}"
    "-DCMAKE_C_COMPILER=${ADAPTIVE_CLANG_CL}"
    "-DCMAKE_CXX_COMPILER=${ADAPTIVE_CLANG_CL}"
    "-DCMAKE_LINKER=${ADAPTIVE_LLD_LINK}"
    "-DCMAKE_AR=${ADAPTIVE_LLVM_LIB}"
    "-DCMAKE_RC_COMPILER=${ADAPTIVE_LLVM_RC}"
    "-DCMAKE_C_COMPILER_FRONTEND_VARIANT=MSVC"
    "-DCMAKE_CXX_COMPILER_FRONTEND_VARIANT=MSVC"
    "-DJPEGXL_ENABLE_ENC=OFF"
    "-DJPEGXL_ENABLE_BENCHMARK=OFF"
    "-DJPEGXL_ENABLE_EXAMPLES=OFF"
    "-DLIBRAW_NO_JASPER=ON"
    "-DWEBP_BUILD_ENCODER=OFF"
    "-DWEBP_BUILD_CWEBP=OFF"
    "-DWEBP_BUILD_GIF2WEBP=OFF"
    "-DWEBP_BUILD_IMG2WEBP=OFF"
    "-DWEBP_BUILD_EXTRAS=OFF"
    "-DBROTLI_DISABLE_ENCODER=ON"
)

set(ZLIB_COMPAT ON)

if(PORT STREQUAL "libjpeg-turbo")
    list(APPEND VCPKG_CMAKE_CONFIGURE_OPTIONS "-DWITH_ARITH_ENC=OFF")
endif()

if(PORT STREQUAL "freetype")
    # CMake's cmake_llvm_rc passes CMAKE_RC_FLAGS (/c65001) to clang-cl -E which rejects it.
    list(APPEND VCPKG_CMAKE_CONFIGURE_OPTIONS "-DCMAKE_RC_FLAGS=")
endif()
