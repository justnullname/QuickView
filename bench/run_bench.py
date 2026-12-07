#!/usr/bin/env python3
"""
QuickView Automated Benchmark Runner (Shared v6 / v7 Harness)

Usage:
  python bench/run_bench.py [--exe out/build/Release-LTO/QuickView.exe] [--tag v6]
"""

import argparse
import ctypes
import datetime
import json
import math
import os
import shutil
import statistics
import struct
import subprocess
import sys
import time
import winreg

# Win32 file attribute flags for cloud placeholders
FILE_ATTRIBUTE_OFFLINE = 0x1000
FILE_ATTRIBUTE_RECALL_ON_OPEN = 0x00040000
FILE_ATTRIBUTE_RECALL_ON_DATA_ACCESS = 0x00400000

_kernel32 = ctypes.windll.kernel32
_GetFileAttributesW = _kernel32.GetFileAttributesW
_GetFileAttributesW.argtypes = [ctypes.c_wchar_p]
_GetFileAttributesW.restype = ctypes.c_uint32

_CreateHardLinkW = _kernel32.CreateHardLinkW
_CreateHardLinkW.argtypes = [ctypes.c_wchar_p, ctypes.c_wchar_p, ctypes.c_void_p]
_CreateHardLinkW.restype = ctypes.c_int

_QueryPerformanceCounter = _kernel32.QueryPerformanceCounter
_QueryPerformanceCounter.argtypes = [ctypes.POINTER(ctypes.c_int64)]
_QueryPerformanceCounter.restype = ctypes.c_int

_QueryPerformanceFrequency = _kernel32.QueryPerformanceFrequency
_QueryPerformanceFrequency.argtypes = [ctypes.POINTER(ctypes.c_int64)]
_QueryPerformanceFrequency.restype = ctypes.c_int


def qpc_now() -> int:
    val = ctypes.c_int64()
    _QueryPerformanceCounter(ctypes.byref(val))
    return val.value


def percentile(values: list[float], p: float) -> float:
    if not values:
        return 0.0
    s = sorted(values)
    if len(s) == 1:
        return float(s[0])
    idx = (len(s) - 1) * p
    lo = int(math.floor(idx))
    hi = int(math.ceil(idx))
    if lo == hi:
        return float(s[lo])
    frac = idx - lo
    return float(s[lo] * (1.0 - frac) + s[hi] * frac)


def summarize(values: list[float]) -> dict:
    if not values:
        return {"count": 0, "median": None, "p95": None, "min": None, "max": None}
    return {
        "count": len(values),
        "median": round(float(statistics.median(values)), 3),
        "p95": round(percentile(values, 0.95), 3),
        "min": round(float(min(values)), 3),
        "max": round(float(max(values)), 3),
    }


def summarize_bytes(values: list[int]) -> dict:
    if not values:
        return {"count": 0, "median": None, "p95": None, "max": None}
    fvals = [float(v) for v in values]
    return {
        "count": len(values),
        "median": int(round(statistics.median(fvals))),
        "p95": int(round(percentile(fvals, 0.95))),
        "max": int(max(values)),
    }


def check_local_file_healthy(path: str) -> None:
    attrs = _GetFileAttributesW(path)
    if attrs == 0xFFFFFFFF:
        raise FileNotFoundError(f"Corpus file missing: {path}")
    bad = attrs & (FILE_ATTRIBUTE_OFFLINE | FILE_ATTRIBUTE_RECALL_ON_DATA_ACCESS | FILE_ATTRIBUTE_RECALL_ON_OPEN)
    if bad:
        raise RuntimeError(f"Cloud placeholder detected (attrs=0x{bad:X}) on: {path}")


def parse_pe_sections(exe_path: str) -> dict:
    total_size = os.path.getsize(exe_path)
    sections = []
    machine = "unknown"
    with open(exe_path, "rb") as f:
        dos = f.read(64)
        if dos[:2] != b"MZ":
            raise RuntimeError(f"Not a valid PE file: {exe_path}")
        pe_off = struct.unpack("<I", dos[60:64])[0]
        f.seek(pe_off)
        sig = f.read(4)
        if sig != b"PE\x00\x00":
            raise RuntimeError(f"Invalid PE signature in {exe_path}")
        coff = f.read(20)
        machine_id, num_sections, _ts, _sym_ptr, _num_sym, opt_hdr_size, _chars = struct.unpack("<HHIIIHH", coff)
        machine_map = {0x8664: "x64", 0xAA64: "ARM64", 0x014C: "x86"}
        machine = machine_map.get(machine_id, f"0x{machine_id:04X}")
        f.seek(opt_hdr_size, 1)
        for _ in range(num_sections):
            sec = f.read(40)
            raw_name = sec[:8].split(b"\x00", 1)[0].decode("ascii", errors="replace")
            virt_size, virt_addr, raw_size, raw_ptr = struct.unpack("<IIII", sec[8:24])
            characteristics = struct.unpack("<I", sec[36:40])[0]
            sections.append({
                "name": raw_name,
                "virtual_size": virt_size,
                "raw_size": raw_size,
                "virtual_address": f"0x{virt_addr:08X}",
                "characteristics": f"0x{characteristics:08X}",
            })

    # Optional plugin .qvx inventory alongside exe
    exe_dir = os.path.dirname(exe_path)
    plugins_dir = os.path.join(exe_dir, "plugins")
    qvx_files = []
    if os.path.isdir(plugins_dir):
        for dp, _dn, fns in os.walk(plugins_dir):
            for fn in sorted(fns):
                if fn.lower().endswith(".qvx"):
                    fp = os.path.join(dp, fn)
                    qvx_files.append({
                        "rel_path": os.path.relpath(fp, exe_dir),
                        "size_bytes": os.path.getsize(fp),
                    })

    return {
        "exe_rel_path": os.path.relpath(exe_path, os.getcwd()),
        "machine": machine,
        "total_bytes": total_size,
        "sections": sections,
        "plugins_qvx": qvx_files,
    }


def collect_environment(repo_root: str) -> dict:
    # CPU
    cpu_name = "Unknown"
    try:
        with winreg.OpenKey(winreg.HKEY_LOCAL_MACHINE, r"HARDWARE\DESCRIPTION\System\CentralProcessor\0") as k:
            cpu_name, _ = winreg.QueryValueEx(k, "ProcessorNameString")
            cpu_name = cpu_name.strip()
    except OSError:
        pass

    # OS
    os_caption = f"Windows {sys.getwindowsversion().major}.{sys.getwindowsversion().minor} (Build {sys.getwindowsversion().build})"
    try:
        with winreg.OpenKey(winreg.HKEY_LOCAL_MACHINE, r"SOFTWARE\Microsoft\Windows NT\CurrentVersion") as k:
            prod, _ = winreg.QueryValueEx(k, "ProductName")
            disp_ver = ""
            try:
                disp_ver, _ = winreg.QueryValueEx(k, "DisplayVersion")
            except OSError:
                pass
            build, _ = winreg.QueryValueEx(k, "CurrentBuild")
            ubr = 0
            try:
                ubr, _ = winreg.QueryValueEx(k, "UBR")
            except OSError:
                pass
            os_caption = f"{prod} {disp_ver} (Build {build}.{ubr})".strip()
    except OSError:
        pass

    # RAM
    class MEMORYSTATUSEX(ctypes.Structure):
        _fields_ = [
            ("dwLength", ctypes.c_ulong),
            ("dwMemoryLoad", ctypes.c_ulong),
            ("ullTotalPhys", ctypes.c_uint64),
            ("ullAvailPhys", ctypes.c_uint64),
            ("ullTotalPageFile", ctypes.c_uint64),
            ("ullAvailPageFile", ctypes.c_uint64),
            ("ullTotalVirtual", ctypes.c_uint64),
            ("ullAvailVirtual", ctypes.c_uint64),
            ("ullAvailExtendedVirtual", ctypes.c_uint64),
        ]
    ms = MEMORYSTATUSEX()
    ms.dwLength = ctypes.sizeof(ms)
    _kernel32.GlobalMemoryStatusEx(ctypes.byref(ms))

    # GPU via PowerShell CIM (one quick call)
    gpus = []
    try:
        out = subprocess.check_output(
            ["powershell", "-NoProfile", "-Command",
             "Get-CimInstance Win32_VideoController | Select-Object -ExpandProperty Name"],
            text=True, timeout=8
        )
        gpus = [line.strip() for line in out.splitlines() if line.strip()]
    except Exception:
        pass

    # Git commit & branch
    git_commit = "unknown"
    git_branch = "unknown"
    try:
        git_commit = subprocess.check_output(["git", "rev-parse", "HEAD"], cwd=repo_root, text=True).strip()
        git_branch = subprocess.check_output(["git", "rev-parse", "--abbrev-ref", "HEAD"], cwd=repo_root, text=True).strip()
    except Exception:
        pass

    return {
        "timestamp_utc": datetime.datetime.now(datetime.timezone.utc).isoformat(),
        "timestamp_local": datetime.datetime.now().isoformat(timespec="seconds"),
        "os": os_caption,
        "cpu": cpu_name,
        "logical_cores": os.cpu_count(),
        "total_ram_bytes": int(ms.ullTotalPhys),
        "gpus": gpus,
        "git_branch": git_branch,
        "git_commit": git_commit,
    }


def write_isolated_config(ini_path: str) -> None:
    os.makedirs(os.path.dirname(ini_path), exist_ok=True)
    content = (
        "[General]\n"
        "SingleInstance=0\n"
        "CheckUpdates=0\n"
        "AutoUpdatePlugins=0\n"
        "FileAssocAutoRepair=0\n"
        "NavLoop=1\n"
        "PrefetchGear=1\n"
        "AlwaysShowFilmstrip=0\n"
        "ConfirmDelete=0\n"
        "ShowSavePrompt=0\n"
        "[View]\n"
        "LockWindowSize=0\n"
        "AlwaysOnTop=0\n"
        "[Plugins]\n"
        "UpscalerFallbackEnabled=0\n"
        "UpscalerAutoTrigger=0\n"
        "[OCR]\n"
        "OcrAutoLiveText=0\n"
        "[Plugin.com.quickview.decoder.mupdf]\n"
        "Enabled=1\n"
        "[Plugin.com.quickview.decoder.media_ffmpeg]\n"
        "Enabled=1\n"
    )
    with open(ini_path, "w", encoding="utf-16-le") as f:
        f.write("\ufeff" + content.replace("\n", "\r\n"))


def run_process_with_timeout(cmd: list[str], cwd: str, timeout_s: float) -> tuple[int, bool]:
    try:
        proc = subprocess.Popen(cmd, cwd=cwd)
        rc = proc.wait(timeout=timeout_s)
        return rc, False
    except subprocess.TimeoutExpired:
        try:
            proc.kill()
            proc.wait(timeout=5)
        except Exception:
            pass
        return -1, True


def run_first_frame_suite(exe_path: str, repo_root: str, corpus_root: str, samples: list[dict], ini_path: str, tmp_dir: str) -> list[dict]:
    results = []
    ff_samples = [s for s in samples if s.get("first_frame_bench")]
    print(f"\n[Suite 2] First-Frame End-to-End Benchmark ({len(ff_samples)} formats, 1 warmup + 5 runs each)")

    for idx, s in enumerate(ff_samples, 1):
        img_path = os.path.join(corpus_root, s["rel_path"])
        runs = []
        warmup_info = None
        total_runs = 6  # 1 warmup + 5 measured

        for r in range(total_runs):
            out_json = os.path.join(tmp_dir, f"ff_{s['id']}_{r}.json")
            if os.path.exists(out_json):
                os.remove(out_json)

            t0 = qpc_now()
            cmd = [
                exe_path,
                "--bench-first-frame",
                "--bench-t0-qpc", str(t0),
                "--bench-config", ini_path,
                "--bench-out", out_json,
                img_path,
            ]
            rc, timed_out = run_process_with_timeout(cmd, os.path.dirname(exe_path), 30.0)
            data = None
            if not timed_out and os.path.exists(out_json):
                with open(out_json, "r", encoding="utf-8") as f:
                    data = json.load(f)

            entry = {
                "run_index": r,
                "is_warmup": (r == 0),
                "exit_code": rc,
                "timed_out": timed_out,
                "status": "timeout" if timed_out else (data.get("status", "error") if data else "error"),
                "total_commit_ms": data.get("total_commit_ms") if data else None,
                "total_present_ms": data.get("total_present_ms") if data else None,
                "decode_ms": data.get("decode_ms") if data else None,
                "private_ws_bytes": data.get("private_ws_bytes") if data else None,
                "peak_ws_bytes": data.get("peak_ws_bytes") if data else None,
                "private_commit_bytes": data.get("private_commit_bytes") if data else None,
                "loader_name": data.get("loader_name") if data else None,
                "width": data.get("width") if data else None,
                "height": data.get("height") if data else None,
                "is_titan": data.get("is_titan") if data else None,
                "is_webview_svg": data.get("is_webview_svg") if data else None,
            }
            if r == 0:
                warmup_info = entry
            else:
                runs.append(entry)
            time.sleep(0.08)

        ok_runs = [x for x in runs if x["status"] == "ok" and x["total_present_ms"] is not None]
        commit_stats = summarize([x["total_commit_ms"] for x in ok_runs])
        present_stats = summarize([x["total_present_ms"] for x in ok_runs])
        decode_stats = summarize([x["decode_ms"] for x in ok_runs if x["decode_ms"] is not None])
        pws_stats = summarize_bytes([x["private_ws_bytes"] for x in ok_runs if x["private_ws_bytes"] is not None])
        peak_stats = summarize_bytes([x["peak_ws_bytes"] for x in ok_runs if x["peak_ws_bytes"] is not None])

        loader = next((x["loader_name"] for x in ok_runs if x["loader_name"]), "")
        w = next((x["width"] for x in ok_runs if x["width"]), s.get("width"))
        h = next((x["height"] for x in ok_runs if x["height"]), s.get("height"))
        status = "ok" if len(ok_runs) == len(runs) else ("partial" if ok_runs else (runs[0]["status"] if runs else "error"))

        print(f"  [{idx:2d}/{len(ff_samples)}] {s['id']:15s} ({s['format']:4s}) "
              f"Commit={commit_stats['median']}ms  Present={present_stats['median']}ms (P95={present_stats['p95']}ms)  "
              f"PWS={(pws_stats['median'] or 0)/1048576:.1f}MB  [{status}]")

        results.append({
            "id": s["id"],
            "format": s["format"],
            "rel_path": s["rel_path"],
            "size_bytes": s["size_bytes"],
            "width": w,
            "height": h,
            "loader_name": loader,
            "is_titan": any(bool(x.get("is_titan")) for x in ok_runs),
            "is_webview_svg": any(bool(x.get("is_webview_svg")) for x in ok_runs),
            "status": status,
            "warmup": warmup_info,
            "runs": runs,
            "commit_ms": commit_stats,
            "present_ms": present_stats,
            "decode_ms": decode_stats,
            "private_ws_bytes": pws_stats,
            "peak_ws_bytes": peak_stats,
        })
    return results


def run_decode_suite(exe_path: str, corpus_root: str, samples: list[dict], ini_path: str, tmp_dir: str) -> list[dict]:
    results = []
    print(f"\n[Suite 3] Corpus Decode Benchmark ({len(samples)} samples x preview & full)")

    for idx, s in enumerate(samples, 1):
        img_path = os.path.join(corpus_root, s["rel_path"])
        heavy = bool(s.get("heavy_sample")) or (s["size_bytes"] > 100 * 1024 * 1024)
        warmup = 1
        iters = 2 if heavy else 5

        mode_results = {}
        for mode in ("preview", "full"):
            out_json = os.path.join(tmp_dir, f"dec_{s['id']}_{mode}.json")
            if os.path.exists(out_json):
                os.remove(out_json)

            cmd = [
                exe_path,
                "--bench-decode",
                "--bench-decode-mode", mode,
                "--bench-warmup", str(warmup),
                "--bench-iters", str(iters),
                "--bench-config", ini_path,
                "--bench-out", out_json,
                img_path,
            ]
            rc, timed_out = run_process_with_timeout(cmd, os.path.dirname(exe_path), 30.0)
            if timed_out:
                mode_results[mode] = {
                    "status": "timeout",
                    "warmup": warmup,
                    "iters": iters,
                    "iterations_ms": [],
                    "stats_ms": summarize([]),
                    "private_ws_bytes": None,
                    "peak_ws_bytes": None,
                    "private_commit_bytes": None,
                }
            elif os.path.exists(out_json):
                with open(out_json, "r", encoding="utf-8") as f:
                    data = json.load(f)
                vals = [float(v) for v in data.get("iterations_ms", [])]
                mode_results[mode] = {
                    "status": data.get("status", "error"),
                    "warmup": warmup,
                    "iters": iters,
                    "loader_name": data.get("loader_name", ""),
                    "decoded_width": data.get("decoded_width", 0),
                    "decoded_height": data.get("decoded_height", 0),
                    "src_width": data.get("src_width", 0),
                    "src_height": data.get("src_height", 0),
                    "hr": data.get("hr", 0),
                    "iterations_ms": vals,
                    "stats_ms": summarize(vals),
                    "private_ws_bytes": data.get("private_ws_bytes"),
                    "peak_ws_bytes": data.get("peak_ws_bytes"),
                    "private_commit_bytes": data.get("private_commit_bytes"),
                }
            else:
                mode_results[mode] = {
                    "status": "error",
                    "exit_code": rc,
                    "warmup": warmup,
                    "iters": iters,
                    "iterations_ms": [],
                    "stats_ms": summarize([]),
                    "private_ws_bytes": None,
                    "peak_ws_bytes": None,
                    "private_commit_bytes": None,
                }

        prev = mode_results["preview"]
        full = mode_results["full"]
        print(f"  [{idx:2d}/{len(samples)}] {s['id']:15s} ({s['format']:4s}) "
              f"Preview={prev['stats_ms']['median']}ms [{prev['status']}] | "
              f"Full={full['stats_ms']['median']}ms Peak={((full.get('peak_ws_bytes') or 0)/1048576):.1f}MB [{full['status']}]")

        results.append({
            "id": s["id"],
            "category": s["category"],
            "format": s["format"],
            "rel_path": s["rel_path"],
            "size_bytes": s["size_bytes"],
            "heavy_sample": heavy,
            "preview": prev,
            "full": full,
        })
    return results


def run_flip_suite(exe_path: str, corpus_root: str, flip_seq: list[str], ini_path: str, tmp_dir: str, flip_dir: str) -> dict:
    if os.path.exists(flip_dir):
        shutil.rmtree(flip_dir, ignore_errors=True)
    os.makedirs(flip_dir, exist_ok=True)

    linked_files = []
    for i, rel in enumerate(flip_seq, 1):
        src = os.path.join(corpus_root, rel)
        ext = os.path.splitext(rel)[1]
        dst = os.path.join(flip_dir, f"{i:04d}_item{ext}")
        if not _CreateHardLinkW(dst, src, None):
            err = ctypes.GetLastError()
            raise OSError(f"CreateHardLinkW failed (err={err}) for {src} -> {dst}. Ensure same volume!")
        linked_files.append(dst)

    print(f"\n[Suite 4] Continuous Flip Stress Test ({len(linked_files)} images via same-volume hardlinks)")
    out_json = os.path.join(tmp_dir, "flip_result.json")
    if os.path.exists(out_json):
        os.remove(out_json)

    cmd = [
        exe_path,
        "--bench-flip", str(len(linked_files)),
        "--bench-config", ini_path,
        "--bench-out", out_json,
        linked_files[0],
    ]
    rc, timed_out = run_process_with_timeout(cmd, os.path.dirname(exe_path), 150.0)
    data = {}
    if not timed_out and os.path.exists(out_json):
        with open(out_json, "r", encoding="utf-8") as f:
            data = json.load(f)

    steps = data.get("steps", [])
    ok_steps = [st for st in steps if not st.get("error")]
    commit_stats = summarize([st["commit_ms"] for st in ok_steps])
    present_stats = summarize([st["present_ms"] for st in ok_steps])
    pws_stats = summarize_bytes([st["private_ws_bytes"] for st in ok_steps if st.get("private_ws_bytes") is not None])
    commit_mem_stats = summarize_bytes([st["private_commit_bytes"] for st in ok_steps if st.get("private_commit_bytes") is not None])

    status = "timeout" if timed_out else data.get("status", "error")
    print(f"  Completed={data.get('completed_flips', 0)}/{len(linked_files)}  "
          f"FlipCommit Median={commit_stats['median']}ms P95={commit_stats['p95']}ms | "
          f"FlipPresent Median={present_stats['median']}ms P95={present_stats['p95']}ms | "
          f"SteadyPWS={(pws_stats['median'] or 0)/1048576:.1f}MB PeakWS={(data.get('peak_ws_bytes') or 0)/1048576:.1f}MB [{status}]")

    return {
        "status": status,
        "exit_code": rc,
        "requested_flips": len(linked_files),
        "completed_flips": data.get("completed_flips", len(steps)),
        "commit_ms": commit_stats,
        "present_ms": present_stats,
        "steady_private_ws_bytes": pws_stats,
        "steady_private_commit_bytes": commit_mem_stats,
        "final_private_ws_bytes": data.get("final_private_ws_bytes"),
        "final_private_commit_bytes": data.get("final_private_commit_bytes"),
        "peak_ws_bytes": data.get("peak_ws_bytes"),
        "steps": steps,
    }


def fmt_mb(b: int | None) -> str:
    if b is None:
        return "-"
    return f"{b / (1024 * 1024):.2f} MB"


def fmt_ms(v: float | None) -> str:
    if v is None:
        return "-"
    return f"{v:.2f} ms"


def write_markdown_report(baseline: dict, md_path: str) -> None:
    env = baseline["environment"]
    pe = baseline["binary"]
    ff = baseline["first_frame"]
    dec = baseline["decode_corpus"]
    flip = baseline["flip_stress"]

    lines = []
    lines.append(f"# QuickView {baseline['tag']} Baseline Benchmark Report\n")
    lines.append(f"- **Generated (Local)**: `{env['timestamp_local']}`")
    lines.append(f"- **Git**: `{env['git_branch']}` @ `{env['git_commit'][:12]}`")
    lines.append(f"- **OS**: {env['os']}")
    lines.append(f"- **CPU**: {env['cpu']} ({env['logical_cores']} logical cores)")
    lines.append(f"- **RAM**: {env['total_ram_bytes'] / (1024**3):.2f} GiB")
    lines.append(f"- **GPU**: {', '.join(env['gpus']) if env['gpus'] else 'Unknown'}\n")

    lines.append("## 1. Binary Size & PE Sections\n")
    lines.append(f"- **Target**: `{pe['exe_rel_path']}` (`{pe['machine']}`)")
    lines.append(f"- **Total File Size**: **{pe['total_bytes']:,} B** ({pe['total_bytes'] / (1024*1024):.2f} MiB)\n")
    lines.append("| Section | Virtual Size (B) | Raw Size (B) | Raw Size (KiB) |")
    lines.append("| :--- | ---: | ---: | ---: |")
    for sec in pe["sections"]:
        lines.append(f"| `{sec['name']}` | {sec['virtual_size']:,} | {sec['raw_size']:,} | {sec['raw_size'] / 1024:.1f} KiB |")

    if pe.get("plugins_qvx"):
        total_qvx = sum(p["size_bytes"] for p in pe["plugins_qvx"])
        lines.append(f"\n- **Bundled `.qvx` Plugins** ({len(pe['plugins_qvx'])} files): {total_qvx:,} B ({total_qvx/(1024*1024):.2f} MiB)\n")

    lines.append("\n## 2. Startup-to-First-Frame Present Latency & Memory (Warm: 1 Warmup + 5 Runs)\n")
    lines.append("| Format | Sample ID | Resolution | Commit Median | Commit P95 | Present Median | Present P95 | Decode Median | Private WS | Peak WS | Status |")
    lines.append("| :--- | :--- | :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | :--- |")
    for item in ff:
        res = f"{item['width']}x{item['height']}" if item.get("width") and item.get("height") else "-"
        lines.append(
            f"| {item['format']} | `{item['id']}` | {res} | "
            f"{fmt_ms(item['commit_ms']['median'])} | {fmt_ms(item['commit_ms']['p95'])} | "
            f"{fmt_ms(item['present_ms']['median'])} | {fmt_ms(item['present_ms']['p95'])} | "
            f"{fmt_ms(item['decode_ms']['median'])} | "
            f"{fmt_mb(item['private_ws_bytes']['median'])} | {fmt_mb(item['peak_ws_bytes']['max'])} | {item['status']} |"
        )

    lines.append("\n## 3. Fixed Corpus Decode Benchmark (25 Samples)\n")
    lines.append("| ID | Format | Size | Preview Median | Preview Status | Full Median | Full P95 | Decoded Dims | Full Peak WS | Full Status |")
    lines.append("| :--- | :--- | ---: | ---: | :--- | ---: | ---: | :--- | ---: | :--- |")
    for item in dec:
        prev = item["preview"]
        full = item["full"]
        dims = f"{full.get('decoded_width', 0)}x{full.get('decoded_height', 0)}" if full.get("decoded_width") else "-"
        lines.append(
            f"| `{item['id']}` | {item['format']} | {fmt_mb(item['size_bytes'])} | "
            f"{fmt_ms(prev['stats_ms']['median'])} | {prev['status']} | "
            f"{fmt_ms(full['stats_ms']['median'])} | {fmt_ms(full['stats_ms']['p95'])} | "
            f"{dims} | {fmt_mb(full.get('peak_ws_bytes'))} | {full['status']} |"
        )

    lines.append("\n## 4. Continuous Flip Stress Test (70 Images)\n")
    lines.append(f"- **Status**: `{flip['status']}` ({flip['completed_flips']} / {flip['requested_flips']} flips)")
    lines.append(f"- **Single Flip Commit**: Median **{fmt_ms(flip['commit_ms']['median'])}**, P95 **{fmt_ms(flip['commit_ms']['p95'])}**")
    lines.append(f"- **Single Flip Present**: Median **{fmt_ms(flip['present_ms']['median'])}**, P95 **{fmt_ms(flip['present_ms']['p95'])}**")
    lines.append(f"- **Steady Private Working Set**: Median **{fmt_mb(flip['steady_private_ws_bytes']['median'])}**, Final **{fmt_mb(flip['final_private_ws_bytes'])}**")
    lines.append(f"- **Steady Private Commit**: Median **{fmt_mb(flip['steady_private_commit_bytes']['median'])}**, Final **{fmt_mb(flip['final_private_commit_bytes'])}**")
    lines.append(f"- **Peak Working Set**: **{fmt_mb(flip['peak_ws_bytes'])}**\n")

    with open(md_path, "w", encoding="utf-8") as f:
        f.write("\n".join(lines))


def main() -> int:
    parser = argparse.ArgumentParser(description="Run QuickView Benchmark Suite")
    parser.add_argument("--exe", default=r"out\build\Release-LTO\QuickView.exe")
    parser.add_argument("--manifest", default=r"bench\corpus_manifest.json")
    parser.add_argument("--tag", default="v6")
    parser.add_argument("--out-json", default=None)
    parser.add_argument("--out-md", default=None)
    args = parser.parse_args()

    repo_root = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
    exe_path = os.path.abspath(os.path.join(repo_root, args.exe)) if not os.path.isabs(args.exe) else args.exe
    manifest_path = os.path.abspath(os.path.join(repo_root, args.manifest)) if not os.path.isabs(args.manifest) else args.manifest

    if not os.path.exists(exe_path):
        print(f"ERROR: Target executable not found: {exe_path}", file=sys.stderr)
        return 1

    with open(manifest_path, "r", encoding="utf-8") as f:
        manifest = json.load(f)

    corpus_root = os.path.abspath(os.path.join(repo_root, manifest["corpus_root_rel"]))
    samples = manifest["samples"]
    flip_seq = manifest["flip_sequence"]

    print("[Pre-Check] Validating corpus files & cloud placeholder attributes...")
    for s in samples:
        check_local_file_healthy(os.path.join(corpus_root, s["rel_path"]))
    for rel in flip_seq:
        check_local_file_healthy(os.path.join(corpus_root, rel))
    print(f"  Verified {len(samples)} corpus samples + {len(flip_seq)} flip images (all local, non-placeholder).")

    tmp_root = os.path.join(repo_root, "bench", ".tmp_run")
    tmp_cfg_dir = os.path.join(repo_root, "bench", ".tmp_config")
    tmp_flip_dir = os.path.join(repo_root, "bench", ".tmp_flip_seq")
    ini_path = os.path.join(tmp_cfg_dir, "QuickView.ini")

    out_json = args.out_json or os.path.join(repo_root, "bench", f"{args.tag}_baseline.json")
    out_md = args.out_md or os.path.join(repo_root, "bench", f"{args.tag}_baseline_report.md")

    try:
        os.makedirs(tmp_root, exist_ok=True)
        write_isolated_config(ini_path)

        env = collect_environment(repo_root)
        print(f"[Suite 1] Analyzing PE binary: {exe_path}")
        pe_info = parse_pe_sections(exe_path)
        print(f"  Total={pe_info['total_bytes']:,} B ({len(pe_info['sections'])} sections)")

        ff_results = run_first_frame_suite(exe_path, repo_root, corpus_root, samples, ini_path, tmp_root)
        dec_results = run_decode_suite(exe_path, corpus_root, samples, ini_path, tmp_root)
        flip_results = run_flip_suite(exe_path, corpus_root, flip_seq, ini_path, tmp_root, tmp_flip_dir)

        baseline = {
            "schema_version": 1,
            "tag": args.tag,
            "environment": env,
            "binary": pe_info,
            "first_frame": ff_results,
            "decode_corpus": dec_results,
            "flip_stress": flip_results,
        }

        with open(out_json, "w", encoding="utf-8") as f:
            json.dump(baseline, f, ensure_ascii=False, indent=2)
        write_markdown_report(baseline, out_md)
        print(f"\n[Done] Baseline written to:\n  - {out_json}\n  - {out_md}")
    finally:
        for d in (tmp_root, tmp_cfg_dir, tmp_flip_dir):
            if os.path.exists(d):
                shutil.rmtree(d, ignore_errors=True)

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
