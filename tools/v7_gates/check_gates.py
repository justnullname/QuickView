#!/usr/bin/env python3
"""
QuickView v7.0 Architecture Isolation, Hygiene, and PE IAT Gate Checker.

Checks:
  1. File line-count limits (.cpp soft <= 600, hard <= 800).
  2. Strict 5-layer DAG include isolation (no legacy QuickView/, no reverse deps).
  3. Zero <windows.h> / wchar_t / std::wstring in core, codecs, ui.
  4. Zero d2d1 / gdiplus in rhi and non-fallback pal_win32.
  5. Single authorized UTF-8 conversion site (pal_win32/src/win_utf8.cpp).
  6. C++ blacklist (std::function, <iostream>, <sstream>, <regex>, <locale>,
     <codecvt>, dynamic_cast, try/catch/throw).
  7. Optional PE static Import Directory (IAT) verification (--exe):
     0 d2d1.dll, 0 gdiplus.dll, <= 5 static DLL imports.
"""

from __future__ import annotations

import argparse
import os
import re
import struct
import sys
from pathlib import Path

SOFT_LINE_LIMIT = 600
HARD_LINE_LIMIT = 800
MAX_STATIC_IMPORTS = 5

INCLUDE_RE = re.compile(r'^\s*#\s*include\s*([<"])([^>"]+)[>"]', re.MULTILINE)

FORBIDDEN_GLOBAL_INCLUDES = (
    "iostream",
    "sstream",
    "regex",
    "locale",
    "codecvt",
    "pch.h",
)

FORBIDDEN_PURE_LAYER_INCLUDES = (
    "windows.h",
    "d2d1",
    "dwrite",
    "d3d11",
    "dxgi",
    "dcomp",
    "wincodec",
    "gdiplus",
    "qv_pal/",
)

FORBIDDEN_RHI_INCLUDES = (
    "d2d1",
    "gdiplus",
    "wincodec",
    "qv_pal/",
)

FORBIDDEN_PAL_NON_FALLBACK_INCLUDES = (
    "d2d1",
    "gdiplus",
)

FORBIDDEN_CPP_TOKENS = (
    (re.compile(r"\bstd::function\b"), "std::function"),
    (re.compile(r"\bdynamic_cast\b"), "dynamic_cast"),
    (re.compile(r"\btry\b"), "try"),
    (re.compile(r"\bcatch\b"), "catch"),
    (re.compile(r"\bthrow\b"), "throw"),
)

FORBIDDEN_PURE_TOKENS = (
    (re.compile(r"\bwchar_t\b"), "wchar_t"),
    (re.compile(r"\bstd::wstring\b"), "std::wstring"),
    (re.compile(r"\bstd::wstring_view\b"), "std::wstring_view"),
    (re.compile(r"\bMultiByteToWideChar\b"), "MultiByteToWideChar"),
    (re.compile(r"\bWideCharToMultiByte\b"), "WideCharToMultiByte"),
)

WIN_CONV_TOKENS = (
    (re.compile(r"\bMultiByteToWideChar\b"), "MultiByteToWideChar"),
    (re.compile(r"\bWideCharToMultiByte\b"), "WideCharToMultiByte"),
)

UI_COLOR_LITERAL_RE = re.compile(r"\b0x([0-9A-Fa-f]{8})u?\b")
UI_PACK_ARGB_RE = re.compile(r"\bPackArgb8\s*\(")
UI_COLOR_ALLOWED_MASKS = frozenset({"00FFFFFF", "FF000000"})
UI_COLOR_DATA_EXEMPT = frozenset({
    "ui/src/settings_schema.cpp",
    "ui/src/info_histogram.cpp",
    "ui/src/icon_library.cpp",
})


def strip_comments_and_strings(text: str, strip_strings: bool) -> str:
    """Strip C/C++ comments (and optionally string/char literals) preserving newlines."""
    out: list[str] = []
    i = 0
    n = len(text)
    while i < n:
        c = text[i]
        nxt = text[i + 1] if i + 1 < n else ""
        # Line comment
        if c == "/" and nxt == "/":
            i += 2
            while i < n and text[i] != "\n":
                i += 1
            continue
        # Block comment
        if c == "/" and nxt == "*":
            i += 2
            while i + 1 < n and not (text[i] == "*" and text[i + 1] == "/"):
                if text[i] == "\n":
                    out.append("\n")
                i += 1
            i += 2
            continue
        # String or char literal
        if strip_strings and c in ('"', "'"):
            quote = c
            out.append(" ")
            i += 1
            while i < n:
                if text[i] == "\\":
                    i += 2
                    continue
                if text[i] == "\n":
                    out.append("\n")
                if text[i] == quote:
                    i += 1
                    break
                i += 1
            continue
        out.append(c)
        i += 1
    return "".join(out)


def classify_layer(rel_posix: str) -> str:
    parts = rel_posix.split("/")
    if not parts:
        return "unknown"
    top = parts[0]
    if top in ("core", "codecs", "rhi", "ui", "pal_win32", "app", "tests_v7"):
        return top
    return "other"


def check_source_tree(src_root: Path) -> tuple[list[str], list[str], int]:
    errors: list[str] = []
    warnings: list[str] = []
    files_checked = 0

    if not src_root.exists():
        errors.append(f"Source directory not found: {src_root}")
        return errors, warnings, 0

    for path in sorted(src_root.rglob("*")):
        if not path.is_file():
            continue
        if path.suffix.lower() not in (".cpp", ".cc", ".c", ".h", ".hpp"):
            continue

        rel_posix = path.relative_to(src_root).as_posix()
        layer = classify_layer(rel_posix)
        files_checked += 1

        try:
            raw_text = path.read_text(encoding="utf-8")
        except UnicodeDecodeError:
            errors.append(f"[UTF-8] Non-UTF-8 file detected: {rel_posix}")
            continue

        line_count = raw_text.count("\n") + (1 if raw_text and not raw_text.endswith("\n") else 0)
        if path.suffix.lower() in (".cpp", ".cc") and layer != "tests_v7":
            if line_count > HARD_LINE_LIMIT:
                errors.append(f"[LINES] {rel_posix}: {line_count} lines (hard limit {HARD_LINE_LIMIT})")
            elif line_count > SOFT_LINE_LIMIT:
                warnings.append(f"[LINES] {rel_posix}: {line_count} lines (soft limit {SOFT_LINE_LIMIT})")

        no_comments = strip_comments_and_strings(raw_text, strip_strings=False)
        code_only = strip_comments_and_strings(raw_text, strip_strings=True)

        # 1. Include checks
        for match in INCLUDE_RE.finditer(no_comments):
            inc = match.group(2).replace("\\", "/")
            inc_lower = inc.lower()

            if "quickview/" in inc_lower or inc_lower.startswith("../quickview"):
                errors.append(f"[LEGACY_INCLUDE] {rel_posix}: forbidden legacy include '{inc}'")

            for bad in FORBIDDEN_GLOBAL_INCLUDES:
                if inc_lower == bad or inc_lower.endswith("/" + bad):
                    errors.append(f"[BLACKLIST_INCLUDE] {rel_posix}: forbidden include '{inc}'")

            if layer in ("core", "codecs", "ui"):
                for bad in FORBIDDEN_PURE_LAYER_INCLUDES:
                    if bad in inc_lower:
                        errors.append(f"[LAYER_ISOLATION] {rel_posix} ({layer}): forbidden include '{inc}'")
                if layer == "core" and ("qv_codecs/" in inc_lower or "qv_rhi/" in inc_lower or "qv_ui/" in inc_lower):
                    errors.append(f"[DAG_VIOLATION] {rel_posix} (core): upward include '{inc}'")
                if layer == "codecs" and ("qv_rhi/" in inc_lower or "qv_ui/" in inc_lower):
                    errors.append(f"[DAG_VIOLATION] {rel_posix} (codecs): cross-layer include '{inc}'")

            elif layer == "rhi":
                for bad in FORBIDDEN_RHI_INCLUDES:
                    if bad in inc_lower:
                        errors.append(f"[RHI_ISOLATION] {rel_posix}: forbidden include '{inc}'")

            elif layer == "pal_win32":
                is_fallback = "/fallback/" in f"/{rel_posix}"
                if not is_fallback:
                    for bad in FORBIDDEN_PAL_NON_FALLBACK_INCLUDES:
                        if bad in inc_lower:
                            errors.append(f"[PAL_ISOLATION] {rel_posix}: forbidden include '{inc}' outside fallback/")

        # 2. C++ blacklist token checks (production layers)
        if layer != "tests_v7":
            for regex, label in FORBIDDEN_CPP_TOKENS:
                if regex.search(code_only):
                    errors.append(f"[CPP_BLACKLIST] {rel_posix}: forbidden token '{label}'")

        # 3. Pure-layer Win32/UTF-16 token checks
        if layer in ("core", "codecs", "ui"):
            for regex, label in FORBIDDEN_PURE_TOKENS:
                if regex.search(code_only):
                    errors.append(f"[UTF8_PURITY] {rel_posix} ({layer}): forbidden token '{label}'")

        # 4. Single UTF-8 conversion site check
        if rel_posix != "pal_win32/src/win_utf8.cpp" and layer != "tests_v7":
            for regex, label in WIN_CONV_TOKENS:
                if regex.search(code_only):
                    errors.append(f"[UTF8_CONVERSION] {rel_posix}: '{label}' allowed only in pal_win32/src/win_utf8.cpp")

        # 5. Zero hardcoded UI color literals outside ThemePalette (ui/src/*.cpp)
        if (
            rel_posix.startswith("ui/src/")
            and path.suffix.lower() == ".cpp"
            and rel_posix not in UI_COLOR_DATA_EXEMPT
            and not rel_posix.startswith("ui/src/i18n_blob_")
        ):
            for match in UI_COLOR_LITERAL_RE.finditer(code_only):
                hex_val = match.group(1).upper()
                if hex_val not in UI_COLOR_ALLOWED_MASKS:
                    errors.append(
                        f"[UI_COLOR_HARDCODE] {rel_posix}: hardcoded color literal 0x{hex_val} "
                        "(must come from ThemePalette / UiTokens)"
                    )
            if rel_posix != "ui/src/ui_tokens.cpp" and UI_PACK_ARGB_RE.search(code_only):
                errors.append(
                    f"[UI_COLOR_HARDCODE] {rel_posix}: forbidden PackArgb8(...) call "
                    "(must live only in ui/src/ui_tokens.cpp)"
                )

    return errors, warnings, files_checked


def parse_pe_imports(exe_path: Path) -> list[str]:
    """Parse PE32/PE32+ static Import Directory DLL names without external tools."""
    data = exe_path.read_bytes()
    if len(data) < 0x40 or data[:2] != b"MZ":
        raise ValueError("Not a valid MZ executable")

    pe_off = struct.unpack_from("<I", data, 0x3C)[0]
    if data[pe_off : pe_off + 4] != b"PE\x00\x00":
        raise ValueError("Invalid PE signature")

    coff_off = pe_off + 4
    _, num_sections, _, _, _, opt_hdr_size, _ = struct.unpack_from("<HHIIIHH", data, coff_off)
    opt_off = coff_off + 20
    magic = struct.unpack_from("<H", data, opt_off)[0]

    if magic == 0x20B:  # PE32+
        dd_off = opt_off + 112
    elif magic == 0x10B:  # PE32
        dd_off = opt_off + 96
    else:
        raise ValueError(f"Unsupported PE optional header magic: 0x{magic:x}")

    import_rva, import_size = struct.unpack_from("<II", data, dd_off + 8)
    if import_rva == 0 or import_size == 0:
        return []

    sec_table_off = opt_off + opt_hdr_size
    sections: list[tuple[int, int, int]] = []
    for i in range(num_sections):
        s_off = sec_table_off + i * 40
        vsize, vaddr, raw_size, raw_ptr = struct.unpack_from("<IIII", data, s_off + 8)
        span = max(vsize, raw_size)
        sections.append((vaddr, span, raw_ptr))

    def rva_to_off(rva: int) -> int | None:
        for vaddr, span, raw_ptr in sections:
            if vaddr <= rva < vaddr + span:
                return raw_ptr + (rva - vaddr)
        return None

    desc_off = rva_to_off(import_rva)
    if desc_off is None:
        return []

    dlls: list[str] = []
    while desc_off + 20 <= len(data):
        orig_first_thunk, _, _, name_rva, first_thunk = struct.unpack_from("<IIIII", data, desc_off)
        if orig_first_thunk == 0 and name_rva == 0 and first_thunk == 0:
            break
        name_off = rva_to_off(name_rva)
        if name_off is not None:
            end = data.find(b"\x00", name_off)
            if end != -1:
                dlls.append(data[name_off:end].decode("ascii", errors="replace"))
        desc_off += 20
    return dlls


def check_pe_iat(exe_path: Path, max_imports: int = MAX_STATIC_IMPORTS) -> tuple[list[str], list[str], list[str]]:
    errors: list[str] = []
    warnings: list[str] = []
    if not exe_path.exists():
        errors.append(f"[IAT] Executable not found: {exe_path}")
        return errors, warnings, []

    try:
        dlls = parse_pe_imports(exe_path)
    except Exception as exc:
        errors.append(f"[IAT] Failed to parse PE imports for {exe_path}: {exc}")
        return errors, warnings, []

    non_asan_dlls: list[str] = []
    for dll in dlls:
        low = dll.lower()
        if low == "d2d1.dll":
            errors.append(f"[IAT] Forbidden static import detected: {dll}")
        if low == "gdiplus.dll":
            errors.append(f"[IAT] Forbidden static import detected: {dll}")
        if low.startswith("clang_rt.asan_dynamic"):
            warnings.append(f"[IAT] ASan runtime DLL present (expected in Debug-ASan): {dll}")
            continue
        non_asan_dlls.append(dll)

    if len(non_asan_dlls) > max_imports:
        errors.append(
            f"[IAT] Too many static DLL imports ({len(non_asan_dlls)} > {max_imports}): "
            + ", ".join(non_asan_dlls)
        )

    return errors, warnings, dlls


def main() -> int:
    parser = argparse.ArgumentParser(description="QuickView v7.0 static & PE IAT gate checker")
    parser.add_argument("--src", type=Path, default=Path("src"), help="Path to v7 src/ directory")
    parser.add_argument("--exe", type=Path, default=None, help="Optional path to QuickView7.exe for IAT check")
    parser.add_argument("--max-imports", type=int, default=MAX_STATIC_IMPORTS, help="Max static DLL imports allowed")
    args = parser.parse_args()

    errors, warnings, files_checked = check_source_tree(args.src)
    dlls: list[str] = []

    if args.exe is not None:
        iat_err, iat_warn, dlls = check_pe_iat(args.exe, args.max_imports)
        errors.extend(iat_err)
        warnings.extend(iat_warn)

    print(f"[v7_gates] Checked {files_checked} source files under '{args.src}'")
    if args.exe is not None:
        print(f"[v7_gates] PE static imports ({len(dlls)}): {', '.join(dlls) if dlls else '(none)'}")

    for w in warnings:
        print(f"  WARN: {w}")
    for e in errors:
        print(f"  FAIL: {e}")

    if errors:
        print(f"[v7_gates] FAILED with {len(errors)} error(s) and {len(warnings)} warning(s).")
        return 1

    print(f"[v7_gates] PASSED (0 errors, {len(warnings)} warnings).")
    return 0


if __name__ == "__main__":
    sys.exit(main())
