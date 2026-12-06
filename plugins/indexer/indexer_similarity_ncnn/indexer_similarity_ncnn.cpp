// ============================================================================
// indexer_similarity_ncnn.cpp - Visual Similarity & Duplicate Indexer (QVX v3)
// ============================================================================
// High-performance local similarity indexer implementing QVX_IFACE_INDEXER:
// - L0 fast file fingerprint (size + sampled 64-bit hash, 0 decode)
// - L1 256-bit perceptual hash + 32-byte opponent chrominance layout
// - L2 NCNN Vulkan/CPU embeddings (DINOv2-ViT-S/14 & SSCD ResNet50)
// - SQLite3 WAL persistence with dual scores (visual_score, color_score)
// - Multi-threaded thumbnail decode -> NCNN inference -> atomic batch commit
// - Crash/power-loss resume & poison-file circuit breaker
// ============================================================================

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include "Plugin/qvx_sdk.hpp"
#include "Plugin/abi/qvx_indexer.h"
#include "SupportedExtensions.h"
#include "perceptual_features.h"

#include <windows.h>
#include <shlwapi.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <new>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <vector>

#include "sqlite3.h"
#include <net.h>
#include <gpu.h>
#include <mat.h>

#pragma comment(lib, "shlwapi.lib")

namespace {

constexpr const char* kPluginId = "com.quickview.indexer.similarity_ncnn";
#ifndef QVX_PLUGIN_VERSION_STR
#error "QVX_PLUGIN_VERSION_STR must be injected by CMake from manifest.json"
#endif

constexpr int kEdgeCapPerImage = 32;
constexpr int kBinaryShortlistK = 64;
constexpr float kMinStoreScoreNeural = 0.35f;
constexpr float kMinStoreScorePerceptual = 0.72f;
constexpr float kDefaultColorSameThresh = 0.65f;
constexpr float kMinValidGrayStdDev = 8.0f;

QVX_HostServices g_host{};
bool g_hasHost = false;
std::mutex g_globalMutex;
bool g_gpuCreated = false;
std::atomic<uint32_t> g_liveContextCount{ 0 };

std::atomic<float> g_paramMinSimilarity{ 0.85f };
std::atomic<bool>  g_paramAllowColorVariant{ false };
std::atomic<bool>  g_paramUseGpu{ true };
std::atomic<bool>  g_paramWatchEnabled{ true };
std::atomic<int>   g_paramMaxEdges{ kEdgeCapPerImage };

constexpr const wchar_t* kWorkerMutexName = L"Local\\QuickView_IndexerWorker_com.quickview.indexer.similarity_ncnn";
constexpr const wchar_t* kWorkerCancelEventName = L"Local\\QuickView_IndexerCancel_com.quickview.indexer.similarity_ncnn";

// --- UTF-8 / Wide / Path Utilities ---
std::wstring Utf8ToWide(std::string_view utf8) {
    if (utf8.empty()) return {};
    const int len = MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
    if (len <= 0) return {};
    std::wstring out(static_cast<size_t>(len), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), out.data(), len);
    return out;
}

std::string WideToUtf8(std::wstring_view wide) {
    if (wide.empty()) return {};
    const int len = WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), nullptr, 0, nullptr, nullptr);
    if (len <= 0) return {};
    std::string out(static_cast<size_t>(len), '\0');
    WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), out.data(), len, nullptr, nullptr);
    return out;
}

std::wstring NormalizeWidePath(std::wstring_view path) {
    std::wstring out(path);
    std::replace(out.begin(), out.end(), L'/', L'\\');
    while (out.size() > 3 && out.back() == L'\\') {
        out.pop_back();
    }
    return out;
}

std::string NormalizeUtf8Path(std::string_view utf8) {
    return WideToUtf8(NormalizeWidePath(Utf8ToWide(utf8)));
}

std::string ToLowerPathUtf8(std::string_view utf8) {
    std::wstring w = Utf8ToWide(utf8);
    if (!w.empty()) {
        CharLowerBuffW(w.data(), static_cast<DWORD>(w.size()));
        return WideToUtf8(w);
    }
    std::string out(utf8);
    for (char& ch : out) {
        if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch + 32);
    }
    return out;
}

std::wstring ToLongPathSafe(const std::wstring& path) {
    if (path.size() < 248 || path.rfind(L"\\\\?\\", 0) == 0) return path;
    if (path.rfind(L"\\\\", 0) == 0) return L"\\\\?\\UNC\\" + path.substr(2);
    return L"\\\\?\\" + path;
}

bool FileExistsW(const std::wstring& path) {
    const std::wstring lp = ToLongPathSafe(path);
    const DWORD attr = GetFileAttributesW(lp.c_str());
    return attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

QVX_HostServices SnapshotGlobalHost(bool& outHasHost) {
    std::lock_guard<std::mutex> lock(g_globalMutex);
    outHasHost = g_hasHost;
    return g_host;
}

std::wstring GetPluginDirW(const QVX_HostServices* host = nullptr) {
    QVX_HostServices local{};
    bool hasLocal = false;
    if (host) {
        local = *host;
        hasLocal = true;
    } else {
        local = SnapshotGlobalHost(hasLocal);
    }
    if (hasLocal && local.get_plugin_dir) {
        const char* p = local.get_plugin_dir(local.host_ctx);
        if (p && p[0]) return NormalizeWidePath(Utf8ToWide(p));
    }
    HMODULE hMod = nullptr;
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                           GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCWSTR>(&GetPluginDirW), &hMod) && hMod) {
        wchar_t buf[MAX_PATH * 2]{};
        if (GetModuleFileNameW(hMod, buf, static_cast<DWORD>(std::size(buf))) > 0) {
            PathRemoveFileSpecW(buf);
            return NormalizeWidePath(buf);
        }
    }
    return {};
}

std::wstring GetDataDirW(const QVX_HostServices* host = nullptr) {
    QVX_HostServices local{};
    bool hasLocal = false;
    if (host) {
        local = *host;
        hasLocal = true;
    } else {
        local = SnapshotGlobalHost(hasLocal);
    }
    if (hasLocal && local.get_data_dir) {
        const char* p = local.get_data_dir(local.host_ctx);
        if (p && p[0]) return NormalizeWidePath(Utf8ToWide(p));
    }
    return GetPluginDirW(host);
}

void EnsureDirRecursiveW(const std::wstring& dir) {
    if (dir.empty()) return;
    DWORD attr = GetFileAttributesW(dir.c_str());
    if (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) != 0) return;
    const size_t slash = dir.find_last_of(L'\\');
    if (slash != std::wstring::npos && slash > 2) {
        EnsureDirRecursiveW(dir.substr(0, slash));
    }
    CreateDirectoryW(dir.c_str(), nullptr);
}

bool IsSupportedImageExtension(std::wstring_view fileName) noexcept {
    const std::wstring_view ext = QuickView::ExtensionOf(fileName);
    return QuickView::IsPlaylistImageExtension(ext);
}

// --- Localization (0:en-US, 1:zh-CN, 2:zh-TW, 3:ja-JP, 4:ru-RU, 5:de-DE, 6:es-ES, 7:fr-FR) ---
static std::atomic<size_t> g_localeIdx{ 0 };

size_t ResolveLocaleIdx(const char* lang) noexcept {
    if (!lang || !lang[0]) return 0;
    auto eq2 = [](const char* s, char a, char b) noexcept -> bool {
        auto lo = [](char c) noexcept -> char { return (c >= 'A' && c <= 'Z') ? static_cast<char>(c + 32) : c; };
        return lo(s[0]) == a && lo(s[1]) == b;
    };
    if (eq2(lang, 'z', 'h')) {
        for (const char* p = lang; *p; ++p) {
            if (*p == 'T' || *p == 't' || *p == 'H' || *p == 'h') {
                if (p != lang && (p[-1] == '-' || p[-1] == '_')) {
                    if ((p[0] == 'T' || p[0] == 't') && (p[1] == 'W' || p[1] == 'w')) return 2;
                    if ((p[0] == 'H' || p[0] == 'h') && (p[1] == 'K' || p[1] == 'k' || p[1] == 'a' || p[1] == 'A')) {
                        if (std::strstr(lang, "Hant") || std::strstr(lang, "hant") || p[1] == 'K' || p[1] == 'k') return 2;
                    }
                }
            }
        }
        return 1;
    }
    if (eq2(lang, 'j', 'a')) return 3;
    if (eq2(lang, 'r', 'u')) return 4;
    if (eq2(lang, 'd', 'e')) return 5;
    if (eq2(lang, 'e', 's')) return 6;
    if (eq2(lang, 'f', 'r')) return 7;
    return 0;
}

int32_t Indexer_SetLanguage(const char* lang_code) {
    g_localeIdx.store(ResolveLocaleIdx(lang_code), std::memory_order_release);
    return QVX_OK;
}

// --- Preset Model Configuration ---
struct PresetSpec {
    const char* id;
    const char* displayNames[8];
    const char* descriptions[8];
    const char* paramFile;
    const char* binFile;
    uint32_t inputSize;
    uint32_t embedDim;
    const char* modelTag;
    bool isNeural;
    const char* assetId;
    const char* downloadUrl;
    uint64_t assetSizeBytes;
};

static constexpr PresetSpec kPresets[] = {
    {
        "dinov2_semantic",
        {
            "DINOv2 ViT-S/14 (Semantic + Copy)",
            "DINOv2 ViT-S/14 (语义 + 查重全能)",
            "DINOv2 ViT-S/14 (語意 + 查重全能)",
            "DINOv2 ViT-S/14 (意味類似 + 重複検出)",
            "DINOv2 ViT-S/14 (Семантика + дубликаты)",
            "DINOv2 ViT-S/14 (Semantik + Duplikate)",
            "DINOv2 ViT-S/14 (Semántica + Duplicados)",
            "DINOv2 ViT-S/14 (Sémantique + Doublons)"
        },
        {
            "All-round 384-dim vision backbone for exact duplicates, edited variants, and semantic series search.",
            "全能 384 维视觉模型，兼顾完全重复图、裁剪/水印/调色变体及同题材语义相似图搜索。",
            "全能 384 維視覺模型，兼顧完全重複圖、裁切/浮水印/調色變體及同題材語意相似圖搜尋。",
            "384次元汎用ビジョンモデル。完全重複・編集版・同系統の意味的類似検索に対応。",
            "Универсальная 384-мерная модель для точных дубликатов, отредактированных копий и семантического поиска.",
            "Allround-384-Dim-Vision-Modell für exakte Duplikate, bearbeitete Varianten und semantische Suche.",
            "Modelo visual integral de 384 dim. para duplicados exactos, variantes editadas y búsqueda semántica.",
            "Modèle visuel polyvalent 384 dim. pour doublons exacts, variantes retouchées et recherche sémantique."
        },
        "dinov2_vits14.param",
        "dinov2_vits14.bin",
        224,
        384,
        "dinov2_vits14",
        true,
        "dinov2_vits14",
        "https://justnullname.github.io/QuickView/models/dinov2_vits14.zip",
        43540748ULL
    },
    {
        "sscd_copy_detect",
        {
            "Meta SSCD ResNet50 (Copy Detection)",
            "Meta SSCD ResNet50 (高精查重专精)",
            "Meta SSCD ResNet50 (高精查重專精)",
            "Meta SSCD ResNet50 (コピー検出特化)",
            "Meta SSCD ResNet50 (Поиск копий)",
            "Meta SSCD ResNet50 (Kopienerkennung)",
            "Meta SSCD ResNet50 (Detección de copias)",
            "Meta SSCD ResNet50 (Détection de copies)"
        },
        {
            "512-dim copy-detection specialist calibrated for crops, borders, watermarks, and recompressions.",
            "512 维查重专精模型，针对裁剪、加边框、水印、缩放与重压缩变体深度校准，误报极低。",
            "512 維查重專精模型，針對裁切、邊框、浮水印、縮放與重壓縮變體深度校準，誤報極低。",
            "512次元コピー検出特化モデル。トリミング・枠・透かし・再圧縮に対して高精度。",
            "512-мерная модель поиска копий, откалиброванная для обрезки, рамок, водяных знаков и пересжатия.",
            "512-Dim-Spezialist für Kopienerkennung bei Zuschnitt, Rahmen, Wasserzeichen und Neukomprimierung.",
            "Especialista de 512 dim. en detección de copias para recortes, bordes, marcas de agua y recompresión.",
            "Spécialiste 512 dim. de détection de copies pour recadrages, bordures, filigranes et recompressions."
        },
        "sscd_resnet50.param",
        "sscd_resnet50.bin",
        288,
        512,
        "sscd_resnet50",
        true,
        "sscd_resnet50",
        "https://justnullname.github.io/QuickView/models/sscd_resnet50.zip",
        49125527ULL
    },
    {
        "fast_perceptual",
        {
            "Ultra-Fast Perceptual (0-Model Fallback)",
            "极速感知指纹 (零模型极轻模式)",
            "極速感知指紋 (零模型極輕模式)",
            "超高速知覚ハッシュ (モデル不要)",
            "Сверхбыстрый перцептивный (без ИИ)",
            "Ultraschneller Wahrnehmungs-Hash (ohne KI)",
            "Perceptual ultrarrápido (sin modelo IA)",
            "Perceptuel ultra-rapide (sans modèle IA)"
        },
        {
            "Zero-weight 256-bit DCT/gradient hash + Lab chrominance layout for instant CPU duplicate detection.",
            "零模型纯算法（256-bit 感知哈希 + CIE-Lab 色彩分布），纯 CPU 极速查重与轻量去重。",
            "零模型純演算法（256-bit 感知雜湊 + CIE-Lab 色彩分佈），純 CPU 極速查重與輕量去重。",
            "モデル不要の256bit知覚ハッシュ＋Lab色分布。CPUのみで超高速に重複画像を検出。",
            "256-битный перцептивный хэш + цветовая схема Lab без нейросетей для мгновенного поиска на CPU.",
            "Modellfreier 256-Bit-Wahrnehmungs-Hash + Lab-Farblayout für sofortige CPU-Duplikatsuche.",
            "Hash perceptual de 256 bits + distribución Lab sin modelo para detección instantánea en CPU.",
            "Hachage perceptuel 256 bits + profil couleur Lab sans modèle pour détection instantanée sur CPU."
        },
        "",
        "",
        0,
        0,
        "fast_perceptual",
        false,
        nullptr,
        nullptr,
        0ULL
    }
};

bool ResolvePresetModelPaths(
    const PresetSpec& spec,
    const QVX_HostServices* host,
    std::wstring& outParam,
    std::wstring& outBin
) {
    outParam.clear();
    outBin.clear();
    if (!spec.isNeural) return true;

    const std::wstring wParam = Utf8ToWide(spec.paramFile);
    const std::wstring wBin   = Utf8ToWide(spec.binFile);

    // 1. Prefer persistent writable data_dir/models (downloaded assets survive plugin updates)
    const std::wstring dataDir = GetDataDirW(host);
    if (!dataDir.empty()) {
        const std::wstring p = dataDir + L"\\models\\" + wParam;
        const std::wstring b = dataDir + L"\\models\\" + wBin;
        if (FileExistsW(p) && FileExistsW(b)) {
            outParam = p;
            outBin = b;
            return true;
        }
    }

    // 2. Fallback to plugin_dir/models (dev builds & bundled test fixtures)
    const std::wstring plugDir = GetPluginDirW(host);
    if (!plugDir.empty()) {
        const std::wstring p = plugDir + L"\\models\\" + wParam;
        const std::wstring b = plugDir + L"\\models\\" + wBin;
        if (FileExistsW(p) && FileExistsW(b)) {
            outParam = p;
            outBin = b;
            return true;
        }
    }
    return false;
}

bool IsPresetModelPresent(const PresetSpec& spec, const QVX_HostServices* host = nullptr) {
    if (!spec.isNeural) return true;
    std::wstring p, b;
    return ResolvePresetModelPaths(spec, host, p, b);
}

const PresetSpec& ResolveActivePreset(const char* requestedId, const QVX_HostServices* host = nullptr) {
    if (requestedId && requestedId[0] != '\0') {
        for (const auto& p : kPresets) {
            if (std::strcmp(p.id, requestedId) == 0 && IsPresetModelPresent(p, host)) {
                return p;
            }
        }
    }
    for (const auto& p : kPresets) {
        if (IsPresetModelPresent(p, host)) return p;
    }
    return kPresets[2];
}

// --- NCNN Inference Engine ---
class NeuralEmbedder {
public:
    NeuralEmbedder() = default;
    ~NeuralEmbedder() { Unload(); }

    bool Init(const PresetSpec& spec, bool wantGpu, const QVX_HostServices* host = nullptr) {
        Unload();
        m_spec = spec;
        if (!spec.isNeural) return true;

        std::wstring paramPathW;
        std::wstring binPathW;
        if (!ResolvePresetModelPaths(spec, host, paramPathW, binPathW)) {
            return false;
        }

        auto loadModelWide = [&](ncnn::Net& net) -> bool {
            FILE* fpParam = nullptr;
            if (_wfopen_s(&fpParam, ToLongPathSafe(paramPathW).c_str(), L"rb") != 0 || !fpParam) return false;
            const int rcParam = net.load_param(fpParam);
            std::fclose(fpParam);
            if (rcParam != 0) return false;

            FILE* fpBin = nullptr;
            if (_wfopen_s(&fpBin, ToLongPathSafe(binPathW).c_str(), L"rb") != 0 || !fpBin) return false;
            const int rcBin = net.load_model(fpBin);
            std::fclose(fpBin);
            return rcBin == 0;
        };

        m_useVulkan = false;
        if (wantGpu) {
            std::lock_guard<std::mutex> lock(g_globalMutex);
            if (!g_gpuCreated) {
                ncnn::create_gpu_instance();
                g_gpuCreated = true;
            }
            if (ncnn::get_gpu_count() > 0) {
                m_useVulkan = true;
            }
        }

        m_net.opt.use_vulkan_compute = m_useVulkan;
        m_net.opt.use_fp16_packed = true;
        m_net.opt.use_fp16_storage = true;
        // Keep fp32 arithmetic to avoid Vulkan Attention fp16 overflow/NaN on ViT layers (DINOv2).
        m_net.opt.use_fp16_arithmetic = false;
        m_net.opt.num_threads = m_useVulkan ? 2 : 4;

        if (!loadModelWide(m_net)) {
            if (m_useVulkan) {
                // Retry pure CPU fallback if Vulkan pipeline fails.
                m_net.clear();
                m_useVulkan = false;
                m_net.opt.use_vulkan_compute = false;
                m_net.opt.num_threads = 4;
                if (!loadModelWide(m_net)) {
                    m_net.clear();
                    return false;
                }
            } else {
                m_net.clear();
                return false;
            }
        }
        m_loaded = true;
        return true;
    }

    void Unload() {
        m_net.clear();
        m_loaded = false;
    }

    bool IsLoaded() const noexcept { return m_loaded; }
    const PresetSpec& Spec() const noexcept { return m_spec; }

    bool Extract(const uint8_t* bgra, uint32_t w, uint32_t h, uint32_t stride, std::vector<float>& outNormEmb) {
        outNormEmb.clear();
        if (!m_loaded || !m_spec.isNeural || !bgra || w == 0 || h == 0 ||
            w > 65536u || h > 65536u ||
            static_cast<uint64_t>(stride) < static_cast<uint64_t>(w) * 4ull ||
            static_cast<uint64_t>(stride) * static_cast<uint64_t>(h) > 0x7FFFFFFFULL) {
            return false;
        }

        const int sz = static_cast<int>(m_spec.inputSize);
        ncnn::Mat in = ncnn::Mat::from_pixels_resize(
            bgra, ncnn::Mat::PIXEL_BGRA2RGB,
            static_cast<int>(w), static_cast<int>(h), static_cast<int>(stride),
            sz, sz);
        if (in.empty()) return false;

        // Standard ImageNet normalization (mean * 255, 1 / (std * 255))
        static constexpr float kMeans[3] = { 123.675f, 116.28f, 103.53f };
        static constexpr float kNorms[3] = { 1.0f / 58.395f, 1.0f / 57.12f, 1.0f / 57.375f };
        in.substract_mean_normalize(kMeans, kNorms);

        ncnn::Extractor ex = m_net.create_extractor();
        if (ex.input("in0", in) != 0) return false;

        ncnn::Mat out;
        if (ex.extract("out0", out) != 0 || out.empty() || out.elemsize != sizeof(float)) return false;

        // Read logical elements channel-by-channel to avoid reading uninitialized cstep padding
        const int channels = (out.dims >= 3 && out.c > 0) ? out.c : 1;
        const int rows = (out.dims >= 2 && out.h > 0) ? out.h : 1;
        const int cols = (out.w > 0) ? out.w : 0;
        const size_t planeElems = static_cast<size_t>(rows) * static_cast<size_t>(cols);
        const size_t n = static_cast<size_t>(channels) * planeElems;
        if (n == 0 || (m_spec.embedDim > 0 && n > static_cast<size_t>(m_spec.embedDim) * 2u)) return false;

        outNormEmb.resize(n);
        double normSq = 0.0;
        size_t dstIdx = 0;
        for (int q = 0; q < channels; ++q) {
            const float* src = (out.dims >= 3) ? out.channel(q) : static_cast<const float*>(out.data);
            for (size_t j = 0; j < planeElems; ++j) {
                const float v = std::isfinite(src[j]) ? src[j] : 0.0f;
                outNormEmb[dstIdx++] = v;
                normSq += static_cast<double>(v) * static_cast<double>(v);
            }
        }
        const float invNorm = (normSq > 1e-12) ? static_cast<float>(1.0 / std::sqrt(normSq)) : 0.0f;
        if (invNorm <= 0.0f) {
            outNormEmb.clear();
            return false;
        }
        for (size_t i = 0; i < n; ++i) {
            outNormEmb[i] *= invNorm;
        }
        return true;
    }

private:
    PresetSpec m_spec{};
    ncnn::Net m_net;
    bool m_useVulkan = false;
    bool m_loaded = false;
};

// --- SQLite3 Helper & Schema ---
bool ExecSql(sqlite3* db, const char* sql) {
    if (!db || !sql) return false;
    char* err = nullptr;
    const int rc = sqlite3_exec(db, sql, nullptr, nullptr, &err);
    if (err) sqlite3_free(err);
    return rc == SQLITE_OK;
}

class SqlTransaction {
public:
    explicit SqlTransaction(sqlite3* db) noexcept : m_db(db) {
        if (m_db) {
            m_active = ExecSql(m_db, "BEGIN IMMEDIATE;");
        }
    }

    ~SqlTransaction() noexcept {
        if (m_active && m_db) {
            ExecSql(m_db, "ROLLBACK;");
        }
    }

    SqlTransaction(const SqlTransaction&) = delete;
    SqlTransaction& operator=(const SqlTransaction&) = delete;

    [[nodiscard]] bool IsActive() const noexcept { return m_active; }

    bool Commit() noexcept {
        if (!m_active || !m_db) return false;
        const bool ok = ExecSql(m_db, "COMMIT;");
        if (ok) {
            m_active = false;
        }
        return ok;
    }

private:
    sqlite3* m_db = nullptr;
    bool m_active = false;
};

bool IsProcessAlive(uint32_t pid) {
    if (pid == 0) return false;
    HANDLE hProc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, static_cast<DWORD>(pid));
    if (!hProc) return false;
    DWORD exitCode = 0;
    const BOOL ok = GetExitCodeProcess(hProc, &exitCode);
    CloseHandle(hProc);
    return ok != FALSE && exitCode == STILL_ACTIVE;
}

void WriteScanProgressMeta(sqlite3* db, int state, uint64_t done, uint64_t total, uint64_t failed, float progress) {
    if (!db) return;
    const float clampedProg = std::clamp(progress, 0.0f, 1.0f);
    char progBuf[32]{};
    std::snprintf(progBuf, sizeof(progBuf), "%.4f", clampedProg);
    const std::string pidStr = (state != 0) ? std::to_string(GetCurrentProcessId()) : "0";

    const char* keys[6] = {
        "scan_state", "scan_done", "scan_total", "scan_failed", "scan_progress", "scan_worker_pid"
    };
    const std::string vals[6] = {
        std::to_string(state),
        std::to_string(done),
        std::to_string(total),
        std::to_string(failed),
        std::string(progBuf),
        pidStr
    };

    SqlTransaction tx(db);
    if (!tx.IsActive()) return;
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(db, "INSERT OR REPLACE INTO meta_state(k, v) VALUES(?, ?);", -1, &st, nullptr) == SQLITE_OK) {
        for (int i = 0; i < 6; ++i) {
            sqlite3_reset(st);
            sqlite3_clear_bindings(st);
            sqlite3_bind_text(st, 1, keys[i], -1, SQLITE_STATIC);
            sqlite3_bind_text(st, 2, vals[i].c_str(), static_cast<int>(vals[i].size()), SQLITE_TRANSIENT);
            sqlite3_step(st);
        }
        sqlite3_finalize(st);
        tx.Commit();
    }
}

bool InitializeSchema(sqlite3* db) {
    ExecSql(db, "PRAGMA journal_mode=WAL;");
    ExecSql(db, "PRAGMA synchronous=NORMAL;");
    ExecSql(db, "PRAGMA temp_store=MEMORY;");
    ExecSql(db, "PRAGMA busy_timeout=5000;");

    static constexpr const char* kSchemaSql = R"SQL(
        CREATE TABLE IF NOT EXISTS image_records (
            id          INTEGER PRIMARY KEY AUTOINCREMENT,
            file_path   TEXT UNIQUE NOT NULL COLLATE NOCASE,
            file_size   INTEGER NOT NULL,
            mtime       INTEGER NOT NULL,
            fast_hash   INTEGER NOT NULL,
            phash       BLOB,
            cld         BLOB,
            embed_fp16  BLOB,
            embed_bin   BLOB,
            model_tag   TEXT NOT NULL DEFAULT '',
            low_entropy INTEGER NOT NULL DEFAULT 0,
            state       INTEGER NOT NULL DEFAULT 0,
            fail_count  INTEGER NOT NULL DEFAULT 0
        );
        CREATE INDEX IF NOT EXISTS idx_img_fast_hash ON image_records(fast_hash, file_size);
        CREATE INDEX IF NOT EXISTS idx_img_state ON image_records(state);

        CREATE TABLE IF NOT EXISTS similarity_edges (
            file_a_id    INTEGER NOT NULL,
            file_b_id    INTEGER NOT NULL,
            visual_score REAL NOT NULL,
            color_score  REAL NOT NULL,
            flags        INTEGER NOT NULL,
            PRIMARY KEY (file_a_id, file_b_id)
        );
        CREATE INDEX IF NOT EXISTS idx_edge_a_score ON similarity_edges(file_a_id, visual_score DESC);

        CREATE TABLE IF NOT EXISTS meta_state (
            k TEXT PRIMARY KEY,
            v TEXT NOT NULL
        );
    )SQL";
    return ExecSql(db, kSchemaSql);
}

std::string GetDbPathUtf8(const QVX_HostServices* host = nullptr) {
    const std::wstring dir = GetDataDirW(host);
    EnsureDirRecursiveW(dir);
    return WideToUtf8(dir + L"\\similarity_index.db");
}

// --- In-Memory Compact DOD Feature Record ---
struct MemImageEntry {
    int64_t id = 0;
    std::string filePath;
    uint64_t fileSize = 0;
    uint64_t mtime = 0;
    uint64_t fastHash = 0;
    uint64_t phash[4]{};
    int8_t   cld[32]{};
    std::vector<uint16_t> embedFp16;
    uint64_t embedBin[8]{}; // supports up to 512 dims (64 bytes = 1 cacheline)
    size_t binWords = 0;
    std::string modelTag;
    bool lowEntropy = false;
};

struct DecodedWorkItem {
    std::string filePathUtf8;
    std::wstring filePathW;
    uint64_t fileSize = 0;
    uint64_t mtime = 0;
    uint64_t fastHash = 0;
    bool decodeOk = false;
    bool skippedCloud = false;
    uint8_t* bgra = nullptr;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t stride = 0;
};

struct IndexerContextImpl {
    QVX_HostServices host{};
    bool hasHost = false;
    PresetSpec preset{};
    bool readOnly = true;
    std::vector<std::wstring> watchRoots;
    sqlite3* db = nullptr;
    std::mutex mutex;
    std::condition_variable workerCv;
    bool workerRunning = false;
    bool clearRequested = false;
    bool destroying = false;
    std::atomic<bool> stopRequested{ false };
    NeuralEmbedder queryEmbedder;
    std::string queryEmbedderPresetId;
    bool queryEmbedderGpu = false;
};

struct IndexerResultBuf {
    std::vector<QVX_IndexerHit> hits;
    std::string utf8Pool;
};

sqlite3* OpenReadWriteDb(const QVX_HostServices* host) {
    const std::string dbPath = GetDbPathUtf8(host);
    sqlite3* db = nullptr;
    if (sqlite3_open_v2(dbPath.c_str(), &db,
                        SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_FULLMUTEX, nullptr) != SQLITE_OK) {
        if (db) sqlite3_close_v2(db);
        return nullptr;
    }
    if (!InitializeSchema(db)) {
        sqlite3_close_v2(db);
        return nullptr;
    }
    return db;
}

bool EnsureDbOpenLocked(IndexerContextImpl& ctx) {
    if (ctx.db) return true;
    const QVX_HostServices* hostPtr = ctx.hasHost ? &ctx.host : nullptr;
    const std::string dbPath = GetDbPathUtf8(hostPtr);
    if (ctx.readOnly) {
        if (!FileExistsW(Utf8ToWide(dbPath))) return false;
        if (sqlite3_open_v2(dbPath.c_str(), &ctx.db, SQLITE_OPEN_READONLY | SQLITE_OPEN_NOMUTEX, nullptr) != SQLITE_OK) {
            if (ctx.db) { sqlite3_close_v2(ctx.db); ctx.db = nullptr; }
            return false;
        }
        ExecSql(ctx.db, "PRAGMA busy_timeout=1500;");
        return true;
    }

    ctx.db = OpenReadWriteDb(hostPtr);
    return ctx.db != nullptr;
}

void DeleteRecordByPathSql(sqlite3* db, const std::string& normPath) {
    if (!db || normPath.empty()) return;
    sqlite3_stmt* sel = nullptr;
    if (sqlite3_prepare_v2(db, "SELECT id FROM image_records WHERE file_path = ?;", -1, &sel, nullptr) == SQLITE_OK) {
        sqlite3_bind_text(sel, 1, normPath.c_str(), static_cast<int>(normPath.size()), SQLITE_TRANSIENT);
        if (sqlite3_step(sel) == SQLITE_ROW) {
            const int64_t id = sqlite3_column_int64(sel, 0);
            sqlite3_stmt* delEdge = nullptr;
            if (sqlite3_prepare_v2(db, "DELETE FROM similarity_edges WHERE file_a_id = ? OR file_b_id = ?;", -1, &delEdge, nullptr) == SQLITE_OK) {
                sqlite3_bind_int64(delEdge, 1, id);
                sqlite3_bind_int64(delEdge, 2, id);
                sqlite3_step(delEdge);
                sqlite3_finalize(delEdge);
            }
            sqlite3_stmt* delRec = nullptr;
            if (sqlite3_prepare_v2(db, "DELETE FROM image_records WHERE id = ?;", -1, &delRec, nullptr) == SQLITE_OK) {
                sqlite3_bind_int64(delRec, 1, id);
                sqlite3_step(delRec);
                sqlite3_finalize(delRec);
            }
        }
        sqlite3_finalize(sel);
    }
}

template <typename AbortFn>
void EnumerateDirectoryImages(
    const std::wstring& rootDir,
    bool skipCloud,
    AbortFn&& isAborted,
    std::vector<std::tuple<std::wstring, uint64_t, uint64_t>>& outFiles
) {
    constexpr size_t kMaxTraversalDepth = 128;
    constexpr DWORD kRecallOnOpen = 0x00040000u;
    constexpr DWORD kRecallOnDataAccess = 0x00400000u;
    constexpr DWORD kCloudMask = FILE_ATTRIBUTE_OFFLINE | kRecallOnOpen | kRecallOnDataAccess;

    struct DirFrame {
        std::wstring path;
        size_t depth;
    };
    std::vector<DirFrame> stack;
    stack.push_back({ rootDir, 0 });

    while (!stack.empty()) {
        if (isAborted()) return;
        DirFrame cur = std::move(stack.back());
        stack.pop_back();

        WIN32_FIND_DATAW fd{};
        const std::wstring pattern = ToLongPathSafe(cur.path + L"\\*");
        HANDLE hFind = FindFirstFileW(pattern.c_str(), &fd);
        if (hFind == INVALID_HANDLE_VALUE) continue;

        do {
            if (isAborted()) break;
            if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
            if ((fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) continue; // skip junctions/symlinks
            const std::wstring full = cur.path + L"\\" + fd.cFileName;
            if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
                if (cur.depth < kMaxTraversalDepth) {
                    stack.push_back({ full, cur.depth + 1 });
                }
            } else {
                if (skipCloud && (fd.dwFileAttributes & kCloudMask) != 0) continue;
                if (!IsSupportedImageExtension(fd.cFileName)) continue;
                const uint64_t size = (static_cast<uint64_t>(fd.nFileSizeHigh) << 32) | fd.nFileSizeLow;
                if (size == 0) continue;
                const uint64_t mtime = (static_cast<uint64_t>(fd.ftLastWriteTime.dwHighDateTime) << 32) |
                                       fd.ftLastWriteTime.dwLowDateTime;
                outFiles.emplace_back(full, size, mtime);
            }
        } while (FindNextFileW(hFind, &fd));

        FindClose(hFind);
    }
}

void FormatScoreBadge(float visualScore, uint32_t flags, char* outBuf, size_t bufLen) {
    if ((flags & QVX_INDEX_HIT_EXACT_MATCH) != 0) {
        std::snprintf(outBuf, bufLen, "100%%");
        return;
    }
    // Strictly reserve "100%" for verified byte-identical files (QVX_INDEX_HIT_EXACT_MATCH).
    // Visual-only matches cap at 99.9% so subtle local edits/watermarks/digits are never mistaken for exact copies.
    const float pct = std::clamp(visualScore * 100.0f, 0.0f, 99.9f);
    if ((flags & QVX_INDEX_HIT_COLOR_VARIANT) != 0) {
        std::snprintf(outBuf, bufLen, "%.0f%% Color", (std::min)(pct, 99.0f));
    } else if (pct >= 99.0f) {
        std::snprintf(outBuf, bufLen, "%.1f%%", pct);
    } else {
        std::snprintf(outBuf, bufLen, "%.0f%%", pct);
    }
}

bool ComputeVisualAndColorPair(
    const MemImageEntry& a,
    const MemImageEntry& b,
    bool useNeural,
    float& outVisual,
    float& outColor
) noexcept {
    outColor = QuickView::Similarity::ComputeColorSimilarity32B(a.cld, b.cld);
    if (useNeural && !a.embedFp16.empty() && a.embedFp16.size() == b.embedFp16.size()) {
        outVisual = QuickView::Similarity::CosineFp16(
            a.embedFp16.data(), b.embedFp16.data(), a.embedFp16.size());
        return true;
    }
    outVisual = QuickView::Similarity::PerceptualSimilarity256(a.phash, b.phash);
    return false;
}

// --- VTable Implementations ---
uint32_t Indexer_GetPresetCount() {
    return static_cast<uint32_t>(std::size(kPresets));
}

const QVX_IndexerPresetInfo* Indexer_GetPresetInfo(uint32_t index) {
    if (index >= std::size(kPresets)) return nullptr;
    static thread_local QVX_IndexerPresetInfo infos[std::size(kPresets)]{};
    const size_t rawLoc = g_localeIdx.load(std::memory_order_acquire);
    const size_t loc = (rawLoc < 8u) ? rawLoc : 0u;
    const auto& spec = kPresets[index];
    auto& info = infos[index];
    info.struct_size = sizeof(QVX_IndexerPresetInfo);
    info.preset_id = spec.id;
    info.display_name = spec.displayNames[loc];
    info.description = spec.descriptions[loc];
    info.required_asset_id = spec.assetId;
    info.is_installed = IsPresetModelPresent(spec);
    info.asset_size_bytes = spec.assetSizeBytes;
    info.asset_download_url = spec.downloadUrl;
    info.asset_sha256 = nullptr;
    return &info;
}

QVX_IndexerContext Indexer_CreateContext(const char* preset_id, bool read_only) {
    auto* ctx = new (std::nothrow) IndexerContextImpl{};
    if (!ctx) return nullptr;
    ctx->host = SnapshotGlobalHost(ctx->hasHost);
    const QVX_HostServices* hostPtr = ctx->hasHost ? &ctx->host : nullptr;
    ctx->preset = ResolveActivePreset(preset_id, hostPtr);
    ctx->readOnly = read_only;
    g_liveContextCount.fetch_add(1, std::memory_order_acq_rel);
    if (!read_only) {
        EnsureDbOpenLocked(*ctx);
    }
    return ctx;
}

void Indexer_DestroyContext(QVX_IndexerContext ctx) {
    auto* c = static_cast<IndexerContextImpl*>(ctx);
    if (!c) return;
    {
        std::unique_lock<std::mutex> lock(c->mutex);
        c->destroying = true;
        c->stopRequested.store(true, std::memory_order_release);
        c->workerCv.wait(lock, [c]() { return !c->workerRunning; });
        c->queryEmbedder.Unload();
        if (c->db) {
            sqlite3_close_v2(c->db);
            c->db = nullptr;
        }
    }
    delete c;
    g_liveContextCount.fetch_sub(1, std::memory_order_acq_rel);
}

int32_t Indexer_SetWatchRoots(QVX_IndexerContext ctx, const char* const* utf8_dirs, uint32_t count) {
    auto* c = static_cast<IndexerContextImpl*>(ctx);
    if (!c) return QVX_E_INVALIDARG;
    std::lock_guard<std::mutex> lock(c->mutex);
    c->watchRoots.clear();
    if (utf8_dirs && count > 0) {
        c->watchRoots.reserve(count);
        for (uint32_t i = 0; i < count; ++i) {
            if (utf8_dirs[i] && utf8_dirs[i][0] != '\0') {
                c->watchRoots.push_back(NormalizeWidePath(Utf8ToWide(utf8_dirs[i])));
            }
        }
    }
    return QVX_OK;
}

int32_t Indexer_GetStatus(QVX_IndexerContext ctx, QVX_IndexerStatus* out_status) {
    auto* c = static_cast<IndexerContextImpl*>(ctx);
    if (!c || !out_status || out_status->struct_size < sizeof(QVX_IndexerStatus)) {
        return QVX_E_INVALIDARG;
    }
    std::memset(out_status, 0, sizeof(QVX_IndexerStatus));
    out_status->struct_size = sizeof(QVX_IndexerStatus);
    out_status->state = QVX_INDEX_STATE_IDLE;

    std::lock_guard<std::mutex> lock(c->mutex);
    if (!EnsureDbOpenLocked(*c)) {
        return QVX_OK; // Empty DB before first scan
    }

    // Check active worker progress persisted in meta_state
    {
        int scanState = 0;
        uint64_t scanDone = 0;
        uint64_t scanTotal = 0;
        uint64_t scanFailed = 0;
        float scanProg = 0.0f;
        uint32_t workerPid = 0;

        sqlite3_stmt* stMeta = nullptr;
        if (sqlite3_prepare_v2(
                c->db,
                "SELECT k, v FROM meta_state WHERE k IN ('scan_state','scan_done','scan_total','scan_failed','scan_progress','scan_worker_pid');",
                -1, &stMeta, nullptr) == SQLITE_OK) {
            while (sqlite3_step(stMeta) == SQLITE_ROW) {
                const char* k = reinterpret_cast<const char*>(sqlite3_column_text(stMeta, 0));
                const char* v = reinterpret_cast<const char*>(sqlite3_column_text(stMeta, 1));
                if (!k || !v) continue;
                if (std::strcmp(k, "scan_state") == 0) scanState = std::atoi(v);
                else if (std::strcmp(k, "scan_done") == 0) scanDone = std::strtoull(v, nullptr, 10);
                else if (std::strcmp(k, "scan_total") == 0) scanTotal = std::strtoull(v, nullptr, 10);
                else if (std::strcmp(k, "scan_failed") == 0) scanFailed = std::strtoull(v, nullptr, 10);
                else if (std::strcmp(k, "scan_progress") == 0) scanProg = std::strtof(v, nullptr);
                else if (std::strcmp(k, "scan_worker_pid") == 0) workerPid = static_cast<uint32_t>(std::strtoul(v, nullptr, 10));
            }
            sqlite3_finalize(stMeta);
        }

        if (scanState == 1 && workerPid != 0 && IsProcessAlive(workerPid)) {
            const uint64_t processed = scanDone + scanFailed;
            out_status->state = QVX_INDEX_STATE_SCANNING;
            out_status->indexed_files = scanDone;
            out_status->total_files = scanTotal;
            out_status->failed_files = scanFailed;
            out_status->pending_files = (scanTotal > processed) ? (scanTotal - processed) : 0;
            out_status->progress = (scanTotal > 0)
                ? std::clamp(static_cast<float>(processed) / static_cast<float>(scanTotal), 0.0f, 1.0f)
                : std::clamp(scanProg, 0.0f, 1.0f);
            return QVX_OK;
        }
    }

    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(c->db, "SELECT state, COUNT(*) FROM image_records GROUP BY state;", -1, &stmt, nullptr) == SQLITE_OK) {
        while (sqlite3_step(stmt) == SQLITE_ROW) {
            const int st = sqlite3_column_int(stmt, 0);
            const uint64_t cnt = static_cast<uint64_t>(sqlite3_column_int64(stmt, 1));
            if (st == 1) out_status->indexed_files = cnt;
            else if (st == 0) out_status->pending_files = cnt;
            else if (st < 0) out_status->failed_files = cnt;
        }
        sqlite3_finalize(stmt);
    }
    out_status->total_files = out_status->indexed_files + out_status->pending_files + out_status->failed_files;
    out_status->progress = (out_status->total_files > 0)
        ? static_cast<float>(out_status->indexed_files) / static_cast<float>(out_status->total_files)
        : 0.0f;
    return QVX_OK;
}

void Indexer_OnFileEvent(QVX_IndexerContext ctx, const char* file_path_utf8, uint32_t event_kind) {
    auto* c = static_cast<IndexerContextImpl*>(ctx);
    if (!c || !file_path_utf8 || file_path_utf8[0] == '\0') return;
    if (event_kind != QVX_INDEX_FILE_DELETED) return;

    const std::string normPath = NormalizeUtf8Path(file_path_utf8);
    if (normPath.empty()) return;

    std::lock_guard<std::mutex> lock(c->mutex);
    if (!c->readOnly && EnsureDbOpenLocked(*c)) {
        SqlTransaction tx(c->db);
        if (tx.IsActive()) {
            DeleteRecordByPathSql(c->db, normPath);
            tx.Commit();
        }
        return;
    }
    const std::string dbPath = GetDbPathUtf8(c->hasHost ? &c->host : nullptr);
    if (!FileExistsW(Utf8ToWide(dbPath))) return;
    sqlite3* rwDb = nullptr;
    if (sqlite3_open_v2(dbPath.c_str(), &rwDb, SQLITE_OPEN_READWRITE | SQLITE_OPEN_NOMUTEX, nullptr) == SQLITE_OK) {
        ExecSql(rwDb, "PRAGMA busy_timeout=1500;");
        {
            SqlTransaction tx(rwDb);
            if (tx.IsActive()) {
                DeleteRecordByPathSql(rwDb, normPath);
                tx.Commit();
            }
        }
        sqlite3_close_v2(rwDb);
    }
}

int32_t Indexer_ClearIndex(QVX_IndexerContext ctx) {
    auto* c = static_cast<IndexerContextImpl*>(ctx);
    if (!c) return QVX_E_INVALIDARG;

    // Signal any external --indexer-worker process to abort and wait for its mutex to release.
    HANDLE hCancelEvt = CreateEventW(nullptr, TRUE, FALSE, kWorkerCancelEventName);
    if (hCancelEvt) {
        SetEvent(hCancelEvt);
        const ULONGLONG waitStart = GetTickCount64();
        while (GetTickCount64() - waitStart < 3500ULL) {
            HANDLE hWorkerMtx = OpenMutexW(SYNCHRONIZE, FALSE, kWorkerMutexName);
            if (!hWorkerMtx) break;
            CloseHandle(hWorkerMtx);
            Sleep(25);
        }
    }

    int32_t rc = QVX_OK;
    {
        std::unique_lock<std::mutex> lock(c->mutex);
        c->clearRequested = true;
        c->stopRequested.store(true, std::memory_order_release);
        c->workerCv.wait(lock, [c]() { return !c->workerRunning; });
        if (c->db) {
            sqlite3_close_v2(c->db);
            c->db = nullptr;
        }
        const std::wstring dbPathW = Utf8ToWide(GetDbPathUtf8(c->hasHost ? &c->host : nullptr));
        const BOOL delDb = DeleteFileW(dbPathW.c_str());
        const bool dbStillExists = (delDb == FALSE) && FileExistsW(dbPathW);
        if (!dbStillExists) {
            DeleteFileW((dbPathW + L"-wal").c_str());
            DeleteFileW((dbPathW + L"-shm").c_str());
        } else {
            // Another handle prevented deleting .db; clear logically inside a transaction without corrupting WAL.
            sqlite3* rwDb = nullptr;
            const std::string dbPathUtf8 = WideToUtf8(dbPathW);
            if (sqlite3_open_v2(dbPathUtf8.c_str(), &rwDb, SQLITE_OPEN_READWRITE | SQLITE_OPEN_FULLMUTEX, nullptr) == SQLITE_OK && rwDb) {
                ExecSql(rwDb, "PRAGMA busy_timeout=3000;");
                bool cleared = false;
                {
                    SqlTransaction tx(rwDb);
                    if (tx.IsActive()) {
                        if (ExecSql(rwDb, "DELETE FROM similarity_edges;") &&
                            ExecSql(rwDb, "DELETE FROM image_records;") &&
                            ExecSql(rwDb, "DELETE FROM meta_state;")) {
                            cleared = tx.Commit();
                        }
                    }
                }
                ExecSql(rwDb, "PRAGMA wal_checkpoint(TRUNCATE);");
                sqlite3_close_v2(rwDb);
                if (!cleared) rc = QVX_E_FAIL;
            } else {
                if (rwDb) sqlite3_close_v2(rwDb);
                rc = QVX_E_FAIL;
            }
        }
        c->clearRequested = false;
        if (!c->destroying) {
            c->stopRequested.store(false, std::memory_order_release);
        }
    }

    if (hCancelEvt) {
        ResetEvent(hCancelEvt);
        CloseHandle(hCancelEvt);
    }
    return rc;
}

int32_t Indexer_Query(QVX_IndexerContext ctx, const QVX_IndexerQuery* query, QVX_IndexerResult* out_result) {
    auto* c = static_cast<IndexerContextImpl*>(ctx);
    if (!c || !query || !out_result ||
        query->struct_size < sizeof(QVX_IndexerQuery) ||
        out_result->struct_size < sizeof(QVX_IndexerResult)) {
        return QVX_E_INVALIDARG;
    }
    if (qvx::IsCancelled(query)) return QVX_E_ABORT;

    auto* buf = new (std::nothrow) IndexerResultBuf{};
    if (!buf) return QVX_E_OUTOFMEMORY;

    auto appendHit = [buf](const char* pathStr, float vScore, float cScore, uint32_t groupId, uint32_t flags) {
        QVX_IndexerHit h{};
        h.path_utf8_offset = static_cast<uint32_t>(buf->utf8Pool.size());
        h.path_utf8_len = static_cast<uint32_t>(std::strlen(pathStr));
        buf->utf8Pool.append(pathStr);
        buf->utf8Pool.push_back('\0');

        const float reportedScore = ((flags & QVX_INDEX_HIT_EXACT_MATCH) != 0)
            ? 1.0f
            : std::clamp(vScore, 0.0f, 0.999f);

        char badge[32]{};
        FormatScoreBadge(reportedScore, flags, badge, sizeof(badge));
        h.badge_utf8_offset = static_cast<uint32_t>(buf->utf8Pool.size());
        h.badge_utf8_len = static_cast<uint32_t>(std::strlen(badge));
        buf->utf8Pool.append(badge);
        buf->utf8Pool.push_back('\0');

        h.visual_score = reportedScore;
        h.color_score = cScore;
        h.group_id = groupId;
        h.flags = flags;
        buf->hits.push_back(h);
    };

    const uint32_t maxRes = std::clamp(query->max_results > 0 ? query->max_results : 64u, 1u, 10000u);
    const float minScore = std::clamp(query->min_score, 0.0f, 1.0f);

    if (query->kind == QVX_INDEX_QUERY_BY_PATH) {
        if (!query->file_path_utf8 || query->file_path_utf8[0] == '\0') {
            delete buf;
            return QVX_E_INVALIDARG;
        }
        const std::string normPath = NormalizeUtf8Path(query->file_path_utf8);
        int64_t selfId = 0;
        uint64_t selfSize = 0;
        uint64_t selfHash = 0;
        std::vector<std::string> exactCandidates;
        struct EdgeRow {
            std::string path;
            float vScore = 0.0f;
            float cScore = 1.0f;
            uint32_t flags = 0;
        };
        std::vector<EdgeRow> edgeRows;

        {
            std::lock_guard<std::mutex> lock(c->mutex);
            if (EnsureDbOpenLocked(*c)) {
                sqlite3_stmt* stSelf = nullptr;
                if (sqlite3_prepare_v2(c->db, "SELECT id, file_size, fast_hash FROM image_records WHERE file_path = ? AND state = 1;", -1, &stSelf, nullptr) == SQLITE_OK) {
                    sqlite3_bind_text(stSelf, 1, normPath.c_str(), static_cast<int>(normPath.size()), SQLITE_TRANSIENT);
                    if (sqlite3_step(stSelf) == SQLITE_ROW) {
                        selfId = sqlite3_column_int64(stSelf, 0);
                        selfSize = static_cast<uint64_t>(sqlite3_column_int64(stSelf, 1));
                        selfHash = static_cast<uint64_t>(sqlite3_column_int64(stSelf, 2));
                    }
                    sqlite3_finalize(stSelf);
                }

                if (selfId > 0) {
                    if (selfHash != 0 && selfSize > 0) {
                        sqlite3_stmt* stExact = nullptr;
                        if (sqlite3_prepare_v2(c->db, "SELECT file_path FROM image_records WHERE fast_hash = ? AND file_size = ? AND id != ? AND state = 1 LIMIT ?;", -1, &stExact, nullptr) == SQLITE_OK) {
                            sqlite3_bind_int64(stExact, 1, static_cast<sqlite3_int64>(selfHash));
                            sqlite3_bind_int64(stExact, 2, static_cast<sqlite3_int64>(selfSize));
                            sqlite3_bind_int64(stExact, 3, selfId);
                            sqlite3_bind_int(stExact, 4, static_cast<int>(maxRes));
                            while (sqlite3_step(stExact) == SQLITE_ROW) {
                                const char* p = reinterpret_cast<const char*>(sqlite3_column_text(stExact, 0));
                                if (p && p[0]) exactCandidates.emplace_back(p);
                            }
                            sqlite3_finalize(stExact);
                        }
                    }

                    const char* sqlEdges =
                        "SELECT r.file_path, e.visual_score, e.color_score, e.flags "
                        "FROM similarity_edges e "
                        "JOIN image_records r ON r.id = e.file_b_id "
                        "WHERE e.file_a_id = ? AND r.state = 1 AND e.visual_score >= ? "
                        "  AND (? != 0 OR e.color_score >= ?) "
                        "ORDER BY e.visual_score DESC LIMIT ?;";
                    sqlite3_stmt* stEdge = nullptr;
                    if (sqlite3_prepare_v2(c->db, sqlEdges, -1, &stEdge, nullptr) == SQLITE_OK) {
                        sqlite3_bind_int64(stEdge, 1, selfId);
                        sqlite3_bind_double(stEdge, 2, static_cast<double>(minScore));
                        sqlite3_bind_int(stEdge, 3, query->allow_color_variant ? 1 : 0);
                        sqlite3_bind_double(stEdge, 4, static_cast<double>(kDefaultColorSameThresh));
                        sqlite3_bind_int(stEdge, 5, static_cast<int>(maxRes));
                        while (sqlite3_step(stEdge) == SQLITE_ROW) {
                            const char* p = reinterpret_cast<const char*>(sqlite3_column_text(stEdge, 0));
                            if (!p || p[0] == '\0') continue;
                            EdgeRow er;
                            er.path = p;
                            er.vScore = static_cast<float>(sqlite3_column_double(stEdge, 1));
                            er.cScore = static_cast<float>(sqlite3_column_double(stEdge, 2));
                            er.flags = static_cast<uint32_t>(sqlite3_column_int(stEdge, 3));
                            edgeRows.push_back(std::move(er));
                        }
                        sqlite3_finalize(stEdge);
                    }
                }
            }
        }

        if (selfId > 0) {
            std::vector<std::string> seenPaths;
            const std::wstring selfPathW = Utf8ToWide(normPath);
            for (const auto& candPath : exactCandidates) {
                if (qvx::IsCancelled(query) || buf->hits.size() >= maxRes) break;
                const std::wstring candPathW = Utf8ToWide(candPath);
                if (QuickView::Similarity::AreFilesByteIdentical(selfPathW.c_str(), candPathW.c_str(), selfSize)) {
                    appendHit(candPath.c_str(), 1.0f, 1.0f, static_cast<uint32_t>(selfId), QVX_INDEX_HIT_EXACT_MATCH);
                    seenPaths.push_back(candPath);
                }
            }
            for (const auto& er : edgeRows) {
                if (qvx::IsCancelled(query) || buf->hits.size() >= maxRes) break;
                bool dup = false;
                for (const auto& s : seenPaths) {
                    if (_stricmp(s.c_str(), er.path.c_str()) == 0) { dup = true; break; }
                }
                if (dup) continue;
                uint32_t flags = er.flags;
                if (er.cScore < kDefaultColorSameThresh) flags |= QVX_INDEX_HIT_COLOR_VARIANT;
                appendHit(er.path.c_str(), er.vScore, er.cScore, static_cast<uint32_t>(selfId), flags);
                seenPaths.push_back(er.path);
            }
        }
    } else if (query->kind == QVX_INDEX_QUERY_BY_IMAGE) {
        if (!query->image_pixels || query->image_width == 0 || query->image_height == 0 ||
            query->image_width > 65536u || query->image_height > 65536u ||
            query->image_format != QVX_PIXFMT_BGRA8888 ||
            static_cast<uint64_t>(query->image_stride) < static_cast<uint64_t>(query->image_width) * 4ull ||
            static_cast<uint64_t>(query->image_stride) * static_cast<uint64_t>(query->image_height) > 0x7FFFFFFFULL) {
            delete buf;
            return QVX_E_INVALIDARG;
        }
        MemImageEntry qEntry;
        QuickView::Similarity::Compute256BitHash(query->image_pixels, query->image_width, query->image_height, query->image_stride, qEntry.phash);
        QuickView::Similarity::ComputeColorLayout32B(query->image_pixels, query->image_width, query->image_height, query->image_stride, qEntry.cld);

        std::vector<MemImageEntry> dbEntries;
        {
            std::lock_guard<std::mutex> lock(c->mutex);
            std::vector<float> normEmb;
            const bool wantGpu = g_paramUseGpu.load(std::memory_order_acquire);
            if (c->preset.isNeural) {
                if (!c->queryEmbedder.IsLoaded() ||
                    c->queryEmbedderPresetId != c->preset.id ||
                    c->queryEmbedderGpu != wantGpu) {
                    const QVX_HostServices* hostPtr = c->hasHost ? &c->host : nullptr;
                    if (c->queryEmbedder.Init(c->preset, wantGpu, hostPtr)) {
                        c->queryEmbedderPresetId = c->preset.id;
                        c->queryEmbedderGpu = wantGpu;
                    } else {
                        c->queryEmbedderPresetId.clear();
                    }
                }
                if (c->queryEmbedder.IsLoaded() &&
                    c->queryEmbedder.Extract(query->image_pixels, query->image_width, query->image_height, query->image_stride, normEmb)) {
                    qEntry.embedFp16.resize(normEmb.size());
                    for (size_t i = 0; i < normEmb.size(); ++i) {
                        qEntry.embedFp16[i] = QuickView::Similarity::FloatToFp16(normEmb[i]);
                    }
                }
            }

            if (EnsureDbOpenLocked(*c)) {
                sqlite3_stmt* st = nullptr;
                if (sqlite3_prepare_v2(c->db, "SELECT file_path, phash, cld, embed_fp16, low_entropy FROM image_records WHERE state = 1;", -1, &st, nullptr) == SQLITE_OK) {
                    while (sqlite3_step(st) == SQLITE_ROW) {
                        if (sqlite3_column_int(st, 4) != 0) continue;
                        const char* p = reinterpret_cast<const char*>(sqlite3_column_text(st, 0));
                        if (!p || p[0] == '\0') continue;
                        MemImageEntry rec;
                        rec.filePath = p;
                        const void* pPh = sqlite3_column_blob(st, 1);
                        if (pPh && sqlite3_column_bytes(st, 1) == 32) std::memcpy(rec.phash, pPh, 32);
                        const void* pCld = sqlite3_column_blob(st, 2);
                        if (pCld && sqlite3_column_bytes(st, 2) == 32) std::memcpy(rec.cld, pCld, 32);
                        const void* pEmb = sqlite3_column_blob(st, 3);
                        const int pEmbLen = sqlite3_column_bytes(st, 3);
                        if (pEmb && pEmbLen >= 2) {
                            const size_t cnt = static_cast<size_t>(pEmbLen) / 2;
                            rec.embedFp16.resize(cnt);
                            std::memcpy(rec.embedFp16.data(), pEmb, cnt * 2);
                        }
                        dbEntries.push_back(std::move(rec));
                    }
                    sqlite3_finalize(st);
                }
            }
        }

        struct ScoredCandidate { std::string path; float v; float c; uint32_t flags; };
        std::vector<ScoredCandidate> cands;
        for (const auto& rec : dbEntries) {
            if (qvx::IsCancelled(query)) break;
            float vs = 0.0f, cs = 1.0f;
            const bool usedNeural = ComputeVisualAndColorPair(qEntry, rec, !qEntry.embedFp16.empty(), vs, cs);
            const float effMinScore = usedNeural ? minScore : (std::max)(minScore, kMinStoreScorePerceptual);
            if (vs < effMinScore) continue;
            if (!query->allow_color_variant && cs < kDefaultColorSameThresh) continue;
            uint32_t flags = QVX_INDEX_HIT_VISUAL_MATCH;
            if (cs < kDefaultColorSameThresh) flags |= QVX_INDEX_HIT_COLOR_VARIANT;
            cands.push_back({ rec.filePath, vs, cs, flags });
        }
        std::sort(cands.begin(), cands.end(), [](const ScoredCandidate& x, const ScoredCandidate& y) { return x.v > y.v; });
        if (cands.size() > maxRes) cands.resize(maxRes);
        for (const auto& sc : cands) {
            appendHit(sc.path.c_str(), sc.v, sc.c, 0, sc.flags);
        }
    } else if (query->kind == QVX_INDEX_QUERY_ALL_GROUPS) {
        const uint32_t groupMaxRes = std::clamp(query->max_results > 0 ? query->max_results : 500u, 1u, 10000u);
        struct NodeRec {
            int64_t id = 0;
            std::string path;
            uint64_t fileSize = 0;
            uint64_t fastHash = 0;
            float bestScore = 0.0f;
            float bestColor = 1.0f;
            uint32_t flags = QVX_INDEX_HIT_NONE;
        };
        struct RawEdgeRow {
            int64_t idA = 0;
            int64_t idB = 0;
            float vScore = 0.0f;
            float cScore = 1.0f;
            uint32_t flags = 0;
        };
        std::vector<NodeRec> nodes;
        std::vector<RawEdgeRow> rawEdges;

        {
            std::lock_guard<std::mutex> lock(c->mutex);
            if (EnsureDbOpenLocked(*c)) {
                {
                    sqlite3_stmt* st = nullptr;
                    if (sqlite3_prepare_v2(c->db, "SELECT id, file_path, file_size, fast_hash FROM image_records WHERE state = 1 ORDER BY id ASC;", -1, &st, nullptr) == SQLITE_OK) {
                        while (sqlite3_step(st) == SQLITE_ROW) {
                            const char* p = reinterpret_cast<const char*>(sqlite3_column_text(st, 1));
                            if (!p || p[0] == '\0') continue;
                            NodeRec nr;
                            nr.id = sqlite3_column_int64(st, 0);
                            nr.path = p;
                            nr.fileSize = static_cast<uint64_t>(sqlite3_column_int64(st, 2));
                            nr.fastHash = static_cast<uint64_t>(sqlite3_column_int64(st, 3));
                            nodes.push_back(std::move(nr));
                        }
                        sqlite3_finalize(st);
                    }
                }
                if (nodes.size() >= 2) {
                    sqlite3_stmt* stEdge = nullptr;
                    if (sqlite3_prepare_v2(c->db, "SELECT file_a_id, file_b_id, visual_score, color_score, flags FROM similarity_edges WHERE visual_score >= ?;", -1, &stEdge, nullptr) == SQLITE_OK) {
                        sqlite3_bind_double(stEdge, 1, static_cast<double>(minScore));
                        while (sqlite3_step(stEdge) == SQLITE_ROW) {
                            RawEdgeRow re;
                            re.idA = sqlite3_column_int64(stEdge, 0);
                            re.idB = sqlite3_column_int64(stEdge, 1);
                            re.vScore = static_cast<float>(sqlite3_column_double(stEdge, 2));
                            re.cScore = static_cast<float>(sqlite3_column_double(stEdge, 3));
                            re.flags = static_cast<uint32_t>(sqlite3_column_int(stEdge, 4));
                            rawEdges.push_back(re);
                        }
                        sqlite3_finalize(stEdge);
                    }
                }
            }
        }

        const size_t nCount = nodes.size();
        if (nCount >= 2) {
            std::vector<int> parent(nCount);
            for (size_t i = 0; i < nCount; ++i) parent[i] = static_cast<int>(i);

            auto findRoot = [&parent](int x) -> int {
                int root = x;
                while (parent[root] != root) root = parent[root];
                while (parent[x] != root) {
                    int nxt = parent[x];
                    parent[x] = root;
                    x = nxt;
                }
                return root;
            };
            auto unite = [&](int a, int b) {
                const int ra = findRoot(a);
                const int rb = findRoot(b);
                if (ra != rb) parent[rb] = ra;
            };

            // 1. Merge L0 exact matches by (fastHash, fileSize) outside c->mutex
            std::vector<int> hashOrder(nCount);
            for (size_t i = 0; i < nCount; ++i) hashOrder[i] = static_cast<int>(i);
            std::sort(hashOrder.begin(), hashOrder.end(), [&](int a, int b) {
                if (nodes[a].fastHash != nodes[b].fastHash) return nodes[a].fastHash < nodes[b].fastHash;
                return nodes[a].fileSize < nodes[b].fileSize;
            });
            for (size_t bStart = 0; bStart < nCount; ) {
                if (qvx::IsCancelled(query)) break;
                size_t bEnd = bStart + 1;
                const uint64_t hKey = nodes[hashOrder[bStart]].fastHash;
                const uint64_t sKey = nodes[hashOrder[bStart]].fileSize;
                while (bEnd < nCount &&
                       nodes[hashOrder[bEnd]].fastHash == hKey &&
                       nodes[hashOrder[bEnd]].fileSize == sKey) {
                    ++bEnd;
                }
                if (hKey != 0 && sKey > 0 && bEnd - bStart >= 2) {
                    std::vector<std::wstring> bucketPaths;
                    bucketPaths.reserve(bEnd - bStart);
                    for (size_t k = bStart; k < bEnd; ++k) {
                        bucketPaths.push_back(Utf8ToWide(nodes[hashOrder[k]].path));
                    }
                    for (size_t a = 0; a < bucketPaths.size(); ++a) {
                        const int idxA = hashOrder[bStart + a];
                        for (size_t b = a + 1; b < bucketPaths.size(); ++b) {
                            const int idxB = hashOrder[bStart + b];
                            if (findRoot(idxA) == findRoot(idxB) &&
                                (nodes[idxA].flags & QVX_INDEX_HIT_EXACT_MATCH) != 0 &&
                                (nodes[idxB].flags & QVX_INDEX_HIT_EXACT_MATCH) != 0) {
                                continue;
                            }
                            if (QuickView::Similarity::AreFilesByteIdentical(
                                    bucketPaths[a].c_str(), bucketPaths[b].c_str(), sKey)) {
                                unite(idxA, idxB);
                                nodes[idxA].bestScore = 1.0f;
                                nodes[idxB].bestScore = 1.0f;
                                nodes[idxA].flags |= QVX_INDEX_HIT_EXACT_MATCH;
                                nodes[idxB].flags |= QVX_INDEX_HIT_EXACT_MATCH;
                            }
                        }
                    }
                }
                bStart = bEnd;
            }

            // 2. Merge similarity edges (nodes is sorted by id ASC)
            auto findNodeIndexById = [&](int64_t targetId) -> int {
                auto it = std::lower_bound(nodes.begin(), nodes.end(), targetId, [](const NodeRec& r, int64_t id) {
                    return r.id < id;
                });
                if (it != nodes.end() && it->id == targetId) {
                    return static_cast<int>(std::distance(nodes.begin(), it));
                }
                return -1;
            };

            for (const auto& re : rawEdges) {
                if (qvx::IsCancelled(query)) break;
                const bool isExact = (re.flags & QVX_INDEX_HIT_EXACT_MATCH) != 0;
                if (!isExact && !query->allow_color_variant && re.cScore < kDefaultColorSameThresh) continue;

                const int idxA = findNodeIndexById(re.idA);
                const int idxB = findNodeIndexById(re.idB);
                if (idxA < 0 || idxB < 0 || idxA == idxB) continue;

                unite(idxA, idxB);
                auto updateNode = [&](int idx) {
                    if (re.vScore > nodes[idx].bestScore) {
                        nodes[idx].bestScore = re.vScore;
                        nodes[idx].bestColor = re.cScore;
                    }
                    nodes[idx].flags |= QVX_INDEX_HIT_VISUAL_MATCH;
                    if (isExact) nodes[idx].flags |= QVX_INDEX_HIT_EXACT_MATCH;
                    if (re.cScore < kDefaultColorSameThresh) nodes[idx].flags |= QVX_INDEX_HIT_COLOR_VARIANT;
                };
                updateNode(idxA);
                updateNode(idxB);
            }

            // 3. Bucket connected components with >= 2 members
            std::vector<std::pair<int, int>> rootPairs;
            rootPairs.reserve(nCount);
            for (size_t i = 0; i < nCount; ++i) {
                rootPairs.push_back({ findRoot(static_cast<int>(i)), static_cast<int>(i) });
            }
            std::sort(rootPairs.begin(), rootPairs.end(), [](const auto& a, const auto& b) {
                if (a.first != b.first) return a.first < b.first;
                return a.second < b.second;
            });

            struct GroupCluster {
                std::vector<int> members;
                uint64_t totalBytes = 0;
                float maxScore = 0.0f;
            };
            std::vector<GroupCluster> clusters;
            size_t pos = 0;
            while (pos < rootPairs.size()) {
                const int r = rootPairs[pos].first;
                size_t endPos = pos + 1;
                while (endPos < rootPairs.size() && rootPairs[endPos].first == r) ++endPos;
                if (endPos - pos >= 2) {
                    GroupCluster gc;
                    gc.members.reserve(endPos - pos);
                    for (size_t k = pos; k < endPos; ++k) {
                        const int idx = rootPairs[k].second;
                        gc.members.push_back(idx);
                        gc.totalBytes += nodes[idx].fileSize;
                        if (nodes[idx].bestScore > gc.maxScore) gc.maxScore = nodes[idx].bestScore;
                    }
                    std::sort(gc.members.begin(), gc.members.end(), [&](int a, int b) {
                        if (nodes[a].fileSize != nodes[b].fileSize) return nodes[a].fileSize > nodes[b].fileSize;
                        return nodes[a].bestScore > nodes[b].bestScore;
                    });
                    clusters.push_back(std::move(gc));
                }
                pos = endPos;
            }

            std::sort(clusters.begin(), clusters.end(), [](const GroupCluster& a, const GroupCluster& b) {
                if (a.members.size() != b.members.size()) return a.members.size() > b.members.size();
                return a.totalBytes > b.totalBytes;
            });

            uint32_t gid = 1;
            for (const auto& gc : clusters) {
                // Ensure we never truncate a cluster down to a 1-member orphan group.
                if (buf->hits.size() + 2u > groupMaxRes) break;
                for (int idx : gc.members) {
                    if (buf->hits.size() >= groupMaxRes) break;
                    const auto& nr = nodes[idx];
                    const uint32_t flags = (nr.flags != QVX_INDEX_HIT_NONE) ? nr.flags : QVX_INDEX_HIT_VISUAL_MATCH;
                    const float score = ((flags & QVX_INDEX_HIT_EXACT_MATCH) != 0)
                        ? 1.0f
                        : ((nr.bestScore > 0.0f) ? (std::min)(nr.bestScore, 0.999f) : 0.999f);
                    appendHit(nr.path.c_str(), score, nr.bestColor, gid, flags);
                }
                if (buf->hits.size() >= groupMaxRes) break;
                ++gid;
            }
        }
    }

    out_result->hit_count = static_cast<uint32_t>(buf->hits.size());
    out_result->hits = buf->hits.empty() ? nullptr : buf->hits.data();
    out_result->utf8_pool_bytes = static_cast<uint32_t>(buf->utf8Pool.size());
    out_result->utf8_pool = buf->utf8Pool.empty() ? nullptr : buf->utf8Pool.data();
    out_result->plugin_private = buf;
    return QVX_OK;
}

void Indexer_FreeResult(QVX_IndexerContext ctx, QVX_IndexerResult* result) {
    (void)ctx;
    if (!result) return;
    delete static_cast<IndexerResultBuf*>(result->plugin_private);
    result->hit_count = 0;
    result->hits = nullptr;
    result->utf8_pool_bytes = 0;
    result->utf8_pool = nullptr;
    result->plugin_private = nullptr;
}

int32_t Indexer_RunWorker(
    QVX_IndexerContext ctx,
    const QVX_IndexerWorkerConfig* cfg,
    QVX_CancelToken cancel,
    QVX_IndexerEventFn on_event,
    void* user_data
) {
    auto* c = static_cast<IndexerContextImpl*>(ctx);
    if (!c || !cfg || cfg->struct_size < sizeof(QVX_IndexerWorkerConfig)) {
        return QVX_E_INVALIDARG;
    }
    if (c->readOnly) return QVX_E_INVALIDARG;

    sqlite3* db = nullptr;
    std::vector<std::wstring> roots;
    PresetSpec preset{};
    {
        std::lock_guard<std::mutex> lock(c->mutex);
        if (c->destroying || c->clearRequested) return QVX_E_ABORT;
        if (c->workerRunning) return QVX_E_FAIL;
        c->workerRunning = true;
        roots = c->watchRoots;
        preset = c->preset;
    }

    HANDLE hCancelEvt = OpenEventW(SYNCHRONIZE, FALSE, kWorkerCancelEventName);

    struct WorkerScopeGuard {
        IndexerContextImpl* ctx = nullptr;
        sqlite3*& dbRef;
        HANDLE& evtRef;
        ~WorkerScopeGuard() noexcept {
            if (dbRef) {
                sqlite3_close_v2(dbRef);
                dbRef = nullptr;
            }
            if (evtRef) {
                CloseHandle(evtRef);
                evtRef = nullptr;
            }
            if (ctx) {
                std::lock_guard<std::mutex> lock(ctx->mutex);
                ctx->workerRunning = false;
                ctx->workerCv.notify_all();
            }
        }
    } workerGuard{ c, db, hCancelEvt };

    const QVX_HostServices* hostPtr = c->hasHost ? &c->host : nullptr;
    db = OpenReadWriteDb(hostPtr);
    if (!db) return QVX_E_FAIL;

    auto isAborted = [&]() noexcept -> bool {
        if (qvx::IsCancelled(cancel) || c->stopRequested.load(std::memory_order_acquire)) return true;
        if (hCancelEvt && WaitForSingleObject(hCancelEvt, 0) == WAIT_OBJECT_0) return true;
        return false;
    };

    // Write initial scanning heartbeat so UI reflects progress immediately
    WriteScanProgressMeta(db, 1, 0, 0, 0, 0.0f);

    // 1. Crash/Power-Loss Recovery: inspect previous inflight_path
    {
        std::string prevInflight;
        sqlite3_stmt* stMeta = nullptr;
        if (sqlite3_prepare_v2(db, "SELECT v FROM meta_state WHERE k = 'inflight_path';", -1, &stMeta, nullptr) == SQLITE_OK) {
            if (sqlite3_step(stMeta) == SQLITE_ROW) {
                const char* v = reinterpret_cast<const char*>(sqlite3_column_text(stMeta, 0));
                if (v) prevInflight = v;
            }
            sqlite3_finalize(stMeta);
        }
        if (!prevInflight.empty()) {
            SqlTransaction tx(db);
            if (tx.IsActive()) {
                sqlite3_stmt* stFail = nullptr;
                if (sqlite3_prepare_v2(db,
                    "INSERT INTO image_records(file_path, file_size, mtime, fast_hash, state, fail_count) "
                    "VALUES(?, 0, 0, 0, 0, 1) "
                    "ON CONFLICT(file_path) DO UPDATE SET fail_count = fail_count + 1, "
                    "state = CASE WHEN fail_count + 1 >= 2 THEN -1 ELSE state END;",
                    -1, &stFail, nullptr) == SQLITE_OK) {
                    sqlite3_bind_text(stFail, 1, prevInflight.c_str(), static_cast<int>(prevInflight.size()), SQLITE_TRANSIENT);
                    sqlite3_step(stFail);
                    sqlite3_finalize(stFail);
                }
                ExecSql(db, "DELETE FROM meta_state WHERE k = 'inflight_path';");
                tx.Commit();
            }
        }
    }

    if (cfg->full_rescan) {
        SqlTransaction tx(db);
        if (tx.IsActive()) {
            ExecSql(db, "DELETE FROM similarity_edges;");
            ExecSql(db, "UPDATE image_records SET state = 0 WHERE state = 1;");
            tx.Commit();
        }
    }

    // 2. Enumerate image files under watchRoots
    std::vector<std::tuple<std::wstring, uint64_t, uint64_t>> diskFiles;
    for (const auto& root : roots) {
        if (isAborted()) {
            WriteScanProgressMeta(db, 0, 0, 0, 0, 0.0f);
            return QVX_E_ABORT;
        }
        EnumerateDirectoryImages(root, cfg->skip_cloud_placeholders, isAborted, diskFiles);
    }

    // Load existing DB snapshot
    struct DbRowSnap {
        int64_t id = 0;
        std::string path;
        std::string lowerPath;
        uint64_t size = 0;
        uint64_t mtime = 0;
        uint64_t fastHash = 0;
        std::string modelTag;
        int state = 0;
        MemImageEntry mem;
        bool seenOnDisk = false;
    };
    std::vector<DbRowSnap> dbRows;
    {
        sqlite3_stmt* st = nullptr;
        if (sqlite3_prepare_v2(db,
            "SELECT id, file_path, file_size, mtime, fast_hash, phash, cld, embed_fp16, embed_bin, model_tag, low_entropy, state FROM image_records;",
            -1, &st, nullptr) == SQLITE_OK) {
            while (sqlite3_step(st) == SQLITE_ROW) {
                DbRowSnap r;
                r.id = sqlite3_column_int64(st, 0);
                const char* p = reinterpret_cast<const char*>(sqlite3_column_text(st, 1));
                r.path = p ? p : "";
                r.lowerPath = ToLowerPathUtf8(r.path);
                r.size = static_cast<uint64_t>(sqlite3_column_int64(st, 2));
                r.mtime = static_cast<uint64_t>(sqlite3_column_int64(st, 3));
                r.fastHash = static_cast<uint64_t>(sqlite3_column_int64(st, 4));
                const void* pPh = sqlite3_column_blob(st, 5);
                if (pPh && sqlite3_column_bytes(st, 5) == 32) std::memcpy(r.mem.phash, pPh, 32);
                const void* pCld = sqlite3_column_blob(st, 6);
                if (pCld && sqlite3_column_bytes(st, 6) == 32) std::memcpy(r.mem.cld, pCld, 32);
                const void* pEmb = sqlite3_column_blob(st, 7);
                const int embBytes = sqlite3_column_bytes(st, 7);
                if (pEmb && embBytes >= 2) {
                    r.mem.embedFp16.resize(static_cast<size_t>(embBytes) / 2);
                    std::memcpy(r.mem.embedFp16.data(), pEmb, r.mem.embedFp16.size() * 2);
                }
                const void* pBin = sqlite3_column_blob(st, 8);
                const int binBytes = sqlite3_column_bytes(st, 8);
                if (pBin && binBytes > 0 && binBytes <= 64) {
                    std::memcpy(r.mem.embedBin, pBin, static_cast<size_t>(binBytes));
                    r.mem.binWords = static_cast<size_t>(binBytes) / 8;
                }
                const char* mTag = reinterpret_cast<const char*>(sqlite3_column_text(st, 9));
                r.modelTag = mTag ? mTag : "";
                r.mem.lowEntropy = (sqlite3_column_int(st, 10) != 0);
                r.state = sqlite3_column_int(st, 11);
                r.mem.id = r.id;
                r.mem.filePath = r.path;
                r.mem.fileSize = r.size;
                r.mem.mtime = r.mtime;
                r.mem.fastHash = r.fastHash;
                dbRows.push_back(std::move(r));
            }
            sqlite3_finalize(st);
        }
    }

    std::sort(dbRows.begin(), dbRows.end(), [](const DbRowSnap& a, const DbRowSnap& b) {
        return a.lowerPath < b.lowerPath;
    });

    auto findDbByPath = [&dbRows](const std::string& p) -> DbRowSnap* {
        const std::string key = ToLowerPathUtf8(p);
        auto it = std::lower_bound(dbRows.begin(), dbRows.end(), key,
            [](const DbRowSnap& r, const std::string& k) { return r.lowerPath < k; });
        if (it != dbRows.end() && it->lowerPath == key) return &(*it);
        return nullptr;
    };

    struct PendingTask {
        std::wstring widePath;
        std::string utf8Path;
        uint64_t size = 0;
        uint64_t mtime = 0;
        uint64_t fastHash = 0;
    };
    std::vector<PendingTask> toProcess;
    std::vector<MemImageEntry> memIndex;
    memIndex.reserve(diskFiles.size());

    // Deduplicate overlapping/nested watchRoots paths (case-insensitive)
    if (diskFiles.size() > 1) {
        std::sort(diskFiles.begin(), diskFiles.end(), [](const auto& a, const auto& b) {
            return _wcsicmp(std::get<0>(a).c_str(), std::get<0>(b).c_str()) < 0;
        });
        diskFiles.erase(std::unique(diskFiles.begin(), diskFiles.end(), [](const auto& a, const auto& b) {
            return _wcsicmp(std::get<0>(a).c_str(), std::get<0>(b).c_str()) == 0;
        }), diskFiles.end());
    }

    bool modelChangedOnAnyRow = false;
    uint64_t poisonSkippedCount = 0;
    for (const auto& df : diskFiles) {
        const std::wstring& wPath = std::get<0>(df);
        const uint64_t sz = std::get<1>(df);
        const uint64_t mt = std::get<2>(df);
        const std::string uPath = NormalizeUtf8Path(WideToUtf8(wPath));
        DbRowSnap* existing = findDbByPath(uPath);
        if (existing) {
            existing->seenOnDisk = true;
            if (existing->state == -1) {
                ++poisonSkippedCount;
                continue; // Poison-skipped
            }
            if (existing->state == 1 && !existing->modelTag.empty() && existing->modelTag != preset.modelTag) {
                modelChangedOnAnyRow = true;
            }
            if (existing->state == 1 && existing->size == sz && existing->mtime == mt && existing->modelTag == preset.modelTag) {
                existing->mem.modelTag = existing->modelTag;
                memIndex.push_back(existing->mem);
                continue;
            }
        }
        toProcess.push_back({ wPath, uPath, sz, mt, 0 });
    }

    // Collect deleted/moved records & prepare move/rename reuse pool
    std::vector<DbRowSnap> missingPool;
    {
        SqlTransaction tx(db);
        if (tx.IsActive()) {
            if (modelChangedOnAnyRow) {
                ExecSql(db, "DELETE FROM similarity_edges;");
            }
            for (const auto& r : dbRows) {
                if (!r.seenOnDisk && r.state == 1) {
                    missingPool.push_back(r);
                    DeleteRecordByPathSql(db, r.path);
                } else if (!r.seenOnDisk && (r.state == 0 || r.state == -1)) {
                    DeleteRecordByPathSql(db, r.path);
                }
            }
            tx.Commit();
        }
    }

    QVX_IndexerStatus stReport{};
    stReport.struct_size = sizeof(QVX_IndexerStatus);
    stReport.state = QVX_INDEX_STATE_SCANNING;
    stReport.total_files = diskFiles.size();
    stReport.indexed_files = memIndex.size();
    stReport.failed_files = poisonSkippedCount;
    stReport.pending_files = toProcess.size();
    stReport.progress = (stReport.total_files > 0)
        ? static_cast<float>(stReport.indexed_files + stReport.failed_files) / static_cast<float>(stReport.total_files)
        : 1.0f;
    WriteScanProgressMeta(db, 1, stReport.indexed_files, stReport.total_files, stReport.failed_files, stReport.progress);
    if (on_event) on_event(1, &stReport, user_data);

    if (toProcess.empty()) {
        stReport.state = QVX_INDEX_STATE_IDLE;
        stReport.progress = 1.0f;
        WriteScanProgressMeta(db, 0, stReport.indexed_files, stReport.total_files, stReport.failed_files, 1.0f);
        if (on_event) on_event(2, &stReport, user_data);
        return QVX_OK;
    }

    // 3. Separate move/rename 0-compute reuses vs files requiring decode + inference
    std::vector<PendingTask> decodeTasks;
    std::vector<MemImageEntry> reusedEntries;
    if (missingPool.empty()) {
        decodeTasks = std::move(toProcess);
    } else {
        std::sort(missingPool.begin(), missingPool.end(), [](const DbRowSnap& a, const DbRowSnap& b) {
            if (a.fastHash != b.fastHash) return a.fastHash < b.fastHash;
            return a.size < b.size;
        });

        for (auto& pt : toProcess) {
            if (isAborted()) {
                WriteScanProgressMeta(db, 0, stReport.indexed_files, stReport.total_files, stReport.failed_files, stReport.progress);
                return QVX_E_ABORT;
            }
            const uint64_t fh = QuickView::Similarity::ComputeFastFileHash(pt.widePath.c_str(), pt.size);
            pt.fastHash = fh;
            bool reused = false;
            auto it = std::lower_bound(missingPool.begin(), missingPool.end(), std::pair<uint64_t, uint64_t>{ fh, pt.size },
                [](const DbRowSnap& m, const std::pair<uint64_t, uint64_t>& key) {
                    if (m.fastHash != key.first) return m.fastHash < key.first;
                    return m.size < key.second;
                });
            for (; it != missingPool.end() && it->fastHash == fh && it->size == pt.size; ++it) {
                if (it->modelTag == preset.modelTag && it->state == 1) {
                    MemImageEntry e = it->mem;
                    e.id = 0;
                    e.filePath = pt.utf8Path;
                    e.fileSize = pt.size;
                    e.mtime = pt.mtime;
                    e.fastHash = fh;
                    e.modelTag = it->modelTag;
                    reusedEntries.push_back(std::move(e));
                    reused = true;
                    break;
                }
            }
            if (!reused) {
                decodeTasks.push_back(std::move(pt));
            }
        }
    }

    // 4. Initialize NCNN Embedder only when needed
    NeuralEmbedder embedder;
    bool embedderReady = false;
    if (!decodeTasks.empty() && preset.isNeural) {
        embedderReady = embedder.Init(preset, g_paramUseGpu.load(std::memory_order_acquire), hostPtr);
    }

    bool hasReusedNeuralEmbed = false;
    for (const auto& re : reusedEntries) {
        if (!re.embedFp16.empty()) {
            hasReusedNeuralEmbed = true;
            break;
        }
    }
    const bool useNeuralForMatch = embedderReady || (preset.isNeural && hasReusedNeuralEmbed);

    // Helper to insert a processed MemImageEntry into DB and build Top-K edges against memIndex
    const int edgeCap = std::clamp(g_paramMaxEdges.load(std::memory_order_acquire), 8, 64);
    const std::string defaultModelTag = embedderReady ? std::string(preset.modelTag) : std::string("fast_perceptual");

    auto commitBatch = [&](std::vector<MemImageEntry>& batchEntries, const std::vector<std::string>& failedPaths) -> bool {
        const size_t prevMemSize = memIndex.size();
        SqlTransaction tx(db);
        if (!tx.IsActive()) return false;

        bool sqlOk = true;
        // Record failed/poison files
        for (const auto& fp : failedPaths) {
            sqlite3_stmt* stFail = nullptr;
            if (sqlite3_prepare_v2(db,
                "INSERT INTO image_records(file_path, file_size, mtime, fast_hash, state, fail_count) "
                "VALUES(?, 0, 0, 0, -1, 2) "
                "ON CONFLICT(file_path) DO UPDATE SET fail_count = fail_count + 1, "
                "state = CASE WHEN fail_count + 1 >= 2 THEN -1 ELSE 0 END;",
                -1, &stFail, nullptr) == SQLITE_OK) {
                sqlite3_bind_text(stFail, 1, fp.c_str(), static_cast<int>(fp.size()), SQLITE_TRANSIENT);
                if (sqlite3_step(stFail) != SQLITE_DONE) sqlOk = false;
                sqlite3_finalize(stFail);
            } else {
                sqlOk = false;
            }
        }

        sqlite3_stmt* stUpsert = nullptr;
        if (sqlite3_prepare_v2(db,
            "INSERT INTO image_records(file_path, file_size, mtime, fast_hash, phash, cld, embed_fp16, embed_bin, model_tag, low_entropy, state, fail_count) "
            "VALUES(?, ?, ?, ?, ?, ?, ?, ?, ?, ?, 1, 0) "
            "ON CONFLICT(file_path) DO UPDATE SET "
            "file_size=excluded.file_size, mtime=excluded.mtime, fast_hash=excluded.fast_hash, "
            "phash=excluded.phash, cld=excluded.cld, embed_fp16=excluded.embed_fp16, "
            "embed_bin=excluded.embed_bin, model_tag=excluded.model_tag, low_entropy=excluded.low_entropy, "
            "state=1, fail_count=0;",
            -1, &stUpsert, nullptr) != SQLITE_OK) sqlOk = false;

        sqlite3_stmt* stGetId = nullptr;
        if (sqlite3_prepare_v2(db, "SELECT id FROM image_records WHERE file_path = ?;", -1, &stGetId, nullptr) != SQLITE_OK) sqlOk = false;

        sqlite3_stmt* stDelOldEdge = nullptr;
        if (sqlite3_prepare_v2(db, "DELETE FROM similarity_edges WHERE file_a_id = ? OR file_b_id = ?;", -1, &stDelOldEdge, nullptr) != SQLITE_OK) sqlOk = false;

        sqlite3_stmt* stInsEdge = nullptr;
        if (sqlite3_prepare_v2(db,
            "INSERT OR REPLACE INTO similarity_edges(file_a_id, file_b_id, visual_score, color_score, flags) "
            "VALUES(?, ?, ?, ?, ?);",
            -1, &stInsEdge, nullptr) != SQLITE_OK) sqlOk = false;

        sqlite3_stmt* stTrimEdge = nullptr;
        if (sqlite3_prepare_v2(db,
            "DELETE FROM similarity_edges WHERE file_a_id = ? AND file_b_id NOT IN "
            "(SELECT file_b_id FROM similarity_edges WHERE file_a_id = ? ORDER BY visual_score DESC LIMIT ?);",
            -1, &stTrimEdge, nullptr) != SQLITE_OK) sqlOk = false;

        for (auto& e : batchEntries) {
            if (!sqlOk) break;
            sqlite3_reset(stUpsert);
            sqlite3_bind_text(stUpsert, 1, e.filePath.c_str(), static_cast<int>(e.filePath.size()), SQLITE_TRANSIENT);
            sqlite3_bind_int64(stUpsert, 2, static_cast<sqlite3_int64>(e.fileSize));
            sqlite3_bind_int64(stUpsert, 3, static_cast<sqlite3_int64>(e.mtime));
            sqlite3_bind_int64(stUpsert, 4, static_cast<sqlite3_int64>(e.fastHash));
            sqlite3_bind_blob(stUpsert, 5, e.phash, 32, SQLITE_TRANSIENT);
            sqlite3_bind_blob(stUpsert, 6, e.cld, 32, SQLITE_TRANSIENT);
            if (!e.embedFp16.empty()) {
                sqlite3_bind_blob(stUpsert, 7, e.embedFp16.data(), static_cast<int>(e.embedFp16.size() * 2), SQLITE_TRANSIENT);
                sqlite3_bind_blob(stUpsert, 8, e.embedBin, static_cast<int>(e.binWords * 8), SQLITE_TRANSIENT);
            } else {
                sqlite3_bind_null(stUpsert, 7);
                sqlite3_bind_null(stUpsert, 8);
            }
            const std::string& rowTag = e.modelTag.empty() ? defaultModelTag : e.modelTag;
            sqlite3_bind_text(stUpsert, 9, rowTag.c_str(), static_cast<int>(rowTag.size()), SQLITE_TRANSIENT);
            sqlite3_bind_int(stUpsert, 10, e.lowEntropy ? 1 : 0);
            if (sqlite3_step(stUpsert) != SQLITE_DONE) { sqlOk = false; break; }

            sqlite3_reset(stGetId);
            sqlite3_bind_text(stGetId, 1, e.filePath.c_str(), static_cast<int>(e.filePath.size()), SQLITE_TRANSIENT);
            if (sqlite3_step(stGetId) == SQLITE_ROW) {
                e.id = sqlite3_column_int64(stGetId, 0);
            } else {
                sqlOk = false;
                break;
            }
            if (e.id <= 0) { sqlOk = false; break; }

            sqlite3_reset(stDelOldEdge);
            sqlite3_bind_int64(stDelOldEdge, 1, e.id);
            sqlite3_bind_int64(stDelOldEdge, 2, e.id);
            if (sqlite3_step(stDelOldEdge) != SQLITE_DONE) { sqlOk = false; break; }

            // Build Top-K edges unless low-entropy hub guard triggered
            if (!e.lowEntropy && !memIndex.empty()) {
                struct EdgeCand { int64_t otherId; float v; float c; uint32_t flags; };
                std::vector<EdgeCand> cands;

                if (memIndex.size() > 512 && e.binWords > 0) {
                    struct ShortItem { size_t idx; int dist; };
                    std::vector<ShortItem> shortlist;
                    shortlist.reserve(memIndex.size());
                    for (size_t idx = 0; idx < memIndex.size(); ++idx) {
                        const auto& o = memIndex[idx];
                        if (o.id <= 0 || o.id == e.id || o.lowEntropy || o.binWords != e.binWords) continue;
                        if (o.fastHash != 0 && o.fastHash == e.fastHash && o.fileSize == e.fileSize &&
                            QuickView::Similarity::AreFilesByteIdentical(
                                Utf8ToWide(o.filePath).c_str(), Utf8ToWide(e.filePath).c_str(), e.fileSize)) {
                            continue;
                        }
                        shortlist.push_back({ idx, QuickView::Similarity::BinaryHammingDistance(e.embedBin, o.embedBin, e.binWords) });
                    }
                    const size_t kTop = (std::min)(shortlist.size(), static_cast<size_t>(kBinaryShortlistK));
                    std::partial_sort(shortlist.begin(), shortlist.begin() + kTop, shortlist.end(),
                                      [](const ShortItem& x, const ShortItem& y) { return x.dist < y.dist; });
                    for (size_t k = 0; k < kTop; ++k) {
                        const auto& o = memIndex[shortlist[k].idx];
                        float vs = 0.0f, cs = 1.0f;
                        const bool usedNeural = ComputeVisualAndColorPair(e, o, useNeuralForMatch, vs, cs);
                        const float thresh = usedNeural ? kMinStoreScoreNeural : kMinStoreScorePerceptual;
                        if (vs >= thresh) {
                            uint32_t flags = QVX_INDEX_HIT_VISUAL_MATCH;
                            if (cs < kDefaultColorSameThresh) flags |= QVX_INDEX_HIT_COLOR_VARIANT;
                            cands.push_back({ o.id, vs, cs, flags });
                        }
                    }
                } else {
                    for (const auto& o : memIndex) {
                        if (o.id <= 0 || o.id == e.id || o.lowEntropy) continue;
                        if (o.fastHash != 0 && o.fastHash == e.fastHash && o.fileSize == e.fileSize &&
                            QuickView::Similarity::AreFilesByteIdentical(
                                Utf8ToWide(o.filePath).c_str(), Utf8ToWide(e.filePath).c_str(), e.fileSize)) {
                            continue;
                        }
                        float vs = 0.0f, cs = 1.0f;
                        const bool usedNeural = ComputeVisualAndColorPair(e, o, useNeuralForMatch, vs, cs);
                        const float thresh = usedNeural ? kMinStoreScoreNeural : kMinStoreScorePerceptual;
                        if (vs >= thresh) {
                            uint32_t flags = QVX_INDEX_HIT_VISUAL_MATCH;
                            if (cs < kDefaultColorSameThresh) flags |= QVX_INDEX_HIT_COLOR_VARIANT;
                            cands.push_back({ o.id, vs, cs, flags });
                        }
                    }
                }

                std::sort(cands.begin(), cands.end(), [](const EdgeCand& x, const EdgeCand& y) { return x.v > y.v; });
                if (cands.size() > static_cast<size_t>(edgeCap)) cands.resize(static_cast<size_t>(edgeCap));

                for (const auto& ec : cands) {
                    sqlite3_reset(stInsEdge);
                    sqlite3_bind_int64(stInsEdge, 1, e.id);
                    sqlite3_bind_int64(stInsEdge, 2, ec.otherId);
                    sqlite3_bind_double(stInsEdge, 3, static_cast<double>(ec.v));
                    sqlite3_bind_double(stInsEdge, 4, static_cast<double>(ec.c));
                    sqlite3_bind_int(stInsEdge, 5, static_cast<int>(ec.flags));
                    if (sqlite3_step(stInsEdge) != SQLITE_DONE) { sqlOk = false; break; }

                    sqlite3_reset(stInsEdge);
                    sqlite3_bind_int64(stInsEdge, 1, ec.otherId);
                    sqlite3_bind_int64(stInsEdge, 2, e.id);
                    sqlite3_bind_double(stInsEdge, 3, static_cast<double>(ec.v));
                    sqlite3_bind_double(stInsEdge, 4, static_cast<double>(ec.c));
                    sqlite3_bind_int(stInsEdge, 5, static_cast<int>(ec.flags));
                    if (sqlite3_step(stInsEdge) != SQLITE_DONE) { sqlOk = false; break; }

                    sqlite3_reset(stTrimEdge);
                    sqlite3_bind_int64(stTrimEdge, 1, ec.otherId);
                    sqlite3_bind_int64(stTrimEdge, 2, ec.otherId);
                    sqlite3_bind_int(stTrimEdge, 3, edgeCap);
                    if (sqlite3_step(stTrimEdge) != SQLITE_DONE) { sqlOk = false; break; }
                }
                if (!sqlOk) break;
            }
            memIndex.push_back(e);
        }

        if (stUpsert) sqlite3_finalize(stUpsert);
        if (stGetId) sqlite3_finalize(stGetId);
        if (stDelOldEdge) sqlite3_finalize(stDelOldEdge);
        if (stInsEdge) sqlite3_finalize(stInsEdge);
        if (stTrimEdge) sqlite3_finalize(stTrimEdge);

        if (!sqlOk) {
            memIndex.resize(prevMemSize);
            return false;
        }
        ExecSql(db, "DELETE FROM meta_state WHERE k = 'inflight_path';");
        if (!tx.Commit()) {
            memIndex.resize(prevMemSize);
            return false;
        }
        return true;
    };

    if (!reusedEntries.empty()) {
        // Chunk reused commits so cancellation/ClearIndex stays responsive even on massive renames
        constexpr size_t kReuseChunk = 32;
        std::vector<MemImageEntry> chunk;
        chunk.reserve(kReuseChunk);
        for (size_t off = 0; off < reusedEntries.size(); off += kReuseChunk) {
            if (isAborted()) {
                WriteScanProgressMeta(db, 0, stReport.indexed_files, stReport.total_files, stReport.failed_files, stReport.progress);
                return QVX_E_ABORT;
            }
            const size_t end = (std::min)(reusedEntries.size(), off + kReuseChunk);
            chunk.clear();
            for (size_t k = off; k < end; ++k) {
                chunk.push_back(std::move(reusedEntries[k]));
            }
            const uint64_t chunkCnt = chunk.size();
            if (commitBatch(chunk, {})) {
                stReport.indexed_files += chunkCnt;
            }
            stReport.pending_files = (stReport.pending_files > chunkCnt) ? (stReport.pending_files - chunkCnt) : 0;
            stReport.progress = (stReport.total_files > 0)
                ? static_cast<float>(stReport.indexed_files + stReport.failed_files) / static_cast<float>(stReport.total_files)
                : 1.0f;
            WriteScanProgressMeta(db, 1, stReport.indexed_files, stReport.total_files, stReport.failed_files, stReport.progress);
        }
    }

    // 5. Multi-threaded producer-consumer thumbnail decode -> inference -> atomic DB commit
    if (!decodeTasks.empty()) {
        std::atomic<size_t> nextTaskIdx{ 0 };
        std::mutex qMtx;
        std::condition_variable qCvNotEmpty;
        std::condition_variable qCvNotFull;
        std::deque<DecodedWorkItem> decodedQueue;
        std::atomic<int> activeProducers{ 0 };
        constexpr size_t kMaxQueue = 16;

        const unsigned hw = std::thread::hardware_concurrency();
        const int numWorkers = std::clamp(static_cast<int>(hw > 2 ? hw / 2 : 2), 1, 4);
        activeProducers.store(numWorkers, std::memory_order_release);

        std::vector<std::thread> producers;
        producers.reserve(static_cast<size_t>(numWorkers));
        for (int t = 0; t < numWorkers; ++t) {
            producers.emplace_back([&]() {
                while (!isAborted()) {
                    const size_t idx = nextTaskIdx.fetch_add(1, std::memory_order_relaxed);
                    if (idx >= decodeTasks.size()) break;

                    const PendingTask& pt = decodeTasks[idx];
                    DecodedWorkItem item;
                    item.filePathUtf8 = pt.utf8Path;
                    item.filePathW = pt.widePath;
                    item.fileSize = pt.size;
                    item.mtime = pt.mtime;
                    item.fastHash = (pt.fastHash != 0)
                        ? pt.fastHash
                        : QuickView::Similarity::ComputeFastFileHash(pt.widePath.c_str(), pt.size);

                    if (c->hasHost && c->host.decode_thumbnail) {
                        const uint32_t maxEdge = preset.isNeural ? (std::max)(preset.inputSize, 256u) : 256u;
                        const int32_t dr = c->host.decode_thumbnail(
                            c->host.host_ctx, pt.utf8Path.c_str(), maxEdge,
                            &item.bgra, &item.width, &item.height, &item.stride);
                        if (dr == QVX_OK && item.bgra && item.width > 0 && item.height > 0 &&
                            item.width <= 65536u && item.height <= 65536u &&
                            static_cast<uint64_t>(item.stride) >= static_cast<uint64_t>(item.width) * 4ull) {
                            item.decodeOk = true;
                        } else if (dr == QVX_S_FALSE) {
                            item.skippedCloud = true;
                            if (item.bgra && c->host.free_buffer) {
                                c->host.free_buffer(c->host.host_ctx, item.bgra);
                                item.bgra = nullptr;
                            }
                        } else if (item.bgra && c->host.free_buffer) {
                            c->host.free_buffer(c->host.host_ctx, item.bgra);
                            item.bgra = nullptr;
                        }
                    }

                    std::unique_lock<std::mutex> ql(qMtx);
                    qCvNotFull.wait(ql, [&]() { return decodedQueue.size() < kMaxQueue || isAborted(); });
                    if (isAborted()) {
                        if (item.bgra && c->hasHost && c->host.free_buffer) c->host.free_buffer(c->host.host_ctx, item.bgra);
                        break;
                    }
                    decodedQueue.push_back(std::move(item));
                    qCvNotEmpty.notify_one();
                }
                if (activeProducers.fetch_sub(1, std::memory_order_acq_rel) == 1) {
                    std::lock_guard<std::mutex> ql(qMtx);
                    qCvNotEmpty.notify_all();
                }
            });
        }

        std::vector<MemImageEntry> batchEntries;
        std::vector<std::string> failedPaths;
        std::vector<float> emb;
        batchEntries.reserve(32);

        auto recordInflightPath = [db](const std::string& p) {
            sqlite3_stmt* stM = nullptr;
            if (sqlite3_prepare_v2(db, "INSERT OR REPLACE INTO meta_state(k, v) VALUES('inflight_path', ?);", -1, &stM, nullptr) == SQLITE_OK) {
                sqlite3_bind_text(stM, 1, p.c_str(), static_cast<int>(p.size()), SQLITE_TRANSIENT);
                sqlite3_step(stM);
                sqlite3_finalize(stM);
            }
        };

        ULONGLONG lastProgressFlushMs = GetTickCount64();

        while (true) {
            DecodedWorkItem item;
            {
                std::unique_lock<std::mutex> ql(qMtx);
                qCvNotEmpty.wait(ql, [&]() {
                    return !decodedQueue.empty() || activeProducers.load(std::memory_order_acquire) == 0;
                });
                if (decodedQueue.empty()) break;
                item = std::move(decodedQueue.front());
                decodedQueue.pop_front();
                qCvNotFull.notify_one();
            }

            if (isAborted()) {
                if (item.bgra && c->hasHost && c->host.free_buffer) c->host.free_buffer(c->host.host_ctx, item.bgra);
                continue;
            }
            if (item.skippedCloud) {
                if (stReport.pending_files > 0) --stReport.pending_files;
                if (stReport.total_files > 0) --stReport.total_files;
                continue;
            }
            if (!item.decodeOk || !item.bgra) {
                failedPaths.push_back(item.filePathUtf8);
                ++stReport.failed_files;
            } else {
                recordInflightPath(item.filePathUtf8);

                MemImageEntry entry;
                entry.filePath = item.filePathUtf8;
                entry.fileSize = item.fileSize;
                entry.mtime = item.mtime;
                entry.fastHash = item.fastHash;

                const float stdDev = QuickView::Similarity::ComputeGrayStdDev(item.bgra, item.width, item.height, item.stride);
                entry.lowEntropy = (stdDev < kMinValidGrayStdDev);

                QuickView::Similarity::Compute256BitHash(item.bgra, item.width, item.height, item.stride, entry.phash);
                QuickView::Similarity::ComputeColorLayout32B(item.bgra, item.width, item.height, item.stride, entry.cld);

                if (embedderReady && !entry.lowEntropy) {
                    emb.clear();
                    if (embedder.Extract(item.bgra, item.width, item.height, item.stride, emb) && !emb.empty()) {
                        entry.embedFp16.resize(emb.size());
                        for (size_t i = 0; i < emb.size(); ++i) {
                            entry.embedFp16[i] = QuickView::Similarity::FloatToFp16(emb[i]);
                        }
                        entry.binWords = (std::min)(static_cast<size_t>(8), (emb.size() + 63) / 64);
                        QuickView::Similarity::QuantizeBinary64Words(emb.data(), emb.size(), entry.embedBin, entry.binWords);
                    }
                }

                if (c->hasHost && c->host.free_buffer) c->host.free_buffer(c->host.host_ctx, item.bgra);
                item.bgra = nullptr;

                entry.modelTag = defaultModelTag;
                batchEntries.push_back(std::move(entry));
                ++stReport.indexed_files;
            }

            if (stReport.pending_files > 0) --stReport.pending_files;
            const size_t pendingCommitCount = batchEntries.size() + failedPaths.size();
            const ULONGLONG nowMs = GetTickCount64();
            if (pendingCommitCount >= 8 || (pendingCommitCount > 0 && (nowMs - lastProgressFlushMs) >= 250ULL)) {
                commitBatch(batchEntries, failedPaths);
                batchEntries.clear();
                failedPaths.clear();
                lastProgressFlushMs = nowMs;
                stReport.progress = (stReport.total_files > 0)
                    ? static_cast<float>(stReport.indexed_files + stReport.failed_files) / static_cast<float>(stReport.total_files)
                    : 1.0f;
                WriteScanProgressMeta(db, 1, stReport.indexed_files, stReport.total_files, stReport.failed_files, stReport.progress);
                std::snprintf(stReport.current_item, sizeof(stReport.current_item), "%s", item.filePathUtf8.c_str());
                if (on_event) on_event(1, &stReport, user_data);
            }
        }

        for (auto& t : producers) {
            if (t.joinable()) t.join();
        }
        if (!isAborted() && (!batchEntries.empty() || !failedPaths.empty())) {
            commitBatch(batchEntries, failedPaths);
        }
    }

    embedder.Unload();

    if (isAborted()) {
        stReport.state = QVX_INDEX_STATE_IDLE;
        WriteScanProgressMeta(db, 0, stReport.indexed_files, stReport.total_files, stReport.failed_files, stReport.progress);
        ExecSql(db, "PRAGMA wal_checkpoint(TRUNCATE);");
        return QVX_E_ABORT;
    }

    stReport.state = QVX_INDEX_STATE_IDLE;
    stReport.pending_files = 0;
    stReport.progress = 1.0f;
    WriteScanProgressMeta(db, 0, stReport.indexed_files, stReport.total_files, stReport.failed_files, 1.0f);
    ExecSql(db, "PRAGMA wal_checkpoint(TRUNCATE);");
    if (on_event) on_event(2, &stReport, user_data);
    return QVX_OK;
}

// --- Dynamic Parameters & Assets ---
uint32_t Common_GetParamCount() {
    return 5;
}

const QVX_ParamDesc* Common_GetParamDesc(uint32_t index) {
    if (index >= 5u) return nullptr;
    static constexpr const char* kParamNames[5][8] = {
        {
            "Minimum Similarity", "最低相似度阈值", "最低相似度閾值", "最小類似度しきい値",
            "Мин. схожесть", "Mindestähnlichkeit", "Similitud mínima", "Similarité minimale"
        },
        {
            "Allow Color Variants", "允许同构异色匹配", "允許同構異色比對", "色違い・カラーバリエーションを許可",
            "Учитывать цветовые варианты", "Farbvarianten zulassen", "Permitir variantes de color", "Autoriser les variantes de couleur"
        },
        {
            "Use Vulkan GPU", "启用 Vulkan GPU 加速", "啟用 Vulkan GPU 加速", "Vulkan GPU アクセラレーション",
            "Использовать Vulkan GPU", "Vulkan-GPU verwenden", "Usar GPU Vulkan", "Utiliser le GPU Vulkan"
        },
        {
            "Watch Folders", "自动监控目录变动", "自動監控目錄變動", "フォルダ変更を自動監視",
            "Отслеживать папки", "Ordner überwachen", "Vigilar carpetas", "Surveiller les dossiers"
        },
        {
            "Max Edges Per Image", "单图最大关联数", "單圖最大關聯數", "画像ごとの最大関連数",
            "Макс. связей на фото", "Max. Verknüpfungen pro Bild", "Máx. enlaces por imagen", "Liens max par image"
        }
    };
    static constexpr const char* kParamTips[5][8] = {
        {
            "Similarity threshold for matching images (0.35 - 1.00). Higher values are stricter.",
            "判定相似或重复的最低分数阈值（0.35 - 1.00），数值越高越严格。",
            "判定相似或重複的最低分數閾值（0.35 - 1.00），數值越高越嚴格。",
            "類似・重複と判定するしきい値（0.35〜1.00）。高いほど厳密になります。",
            "Порог схожести (0.35 - 1.00). Чем выше значение, тем строже отбор.",
            "Ähnlichkeitsschwelle (0,35 - 1,00). Höhere Werte sind strenger.",
            "Umbral de similitud (0.35 - 1.00). Valores más altos son más estrictos.",
            "Seuil de similarité (0,35 - 1,00). Des valeurs plus élevées sont plus strictes."
        },
        {
            "Match same composition across different color/hue variants (e.g., outfit recolors).",
            "开启后可找出构图一致但配色/色相不同的图片（例如同款服装的不同配色渲染）。",
            "開啟後可找出構圖一致但配色/色相不同的圖片（例如同款服裝的不同配色渲染）。",
            "構図が同じで色違い・色調補正された画像（例：色違いの衣装）もマッチします。",
            "Находить изображения с одинаковой композицией, но разной цветовой палитрой.",
            "Erkennt gleiche Kompositionen mit unterschiedlichen Farben/Farbvarianten.",
            "Coincide la misma composición con diferentes colores o tonos (ej. variantes de color).",
            "Associe la même composition avec des couleurs ou teintes différentes."
        },
        {
            "Accelerate neural visual embedding extraction with Vulkan GPU.",
            "使用 Vulkan GPU 加速深度视觉特征提取；若遇驱动兼容问题可关闭回退 CPU。",
            "使用 Vulkan GPU 加速深度視覺特徵提取；若遇驅動相容問題可關閉回退 CPU。",
            "Vulkan GPU を使用して視覚特徴量の抽出を高速化します。",
            "Ускорить извлечение визуальных признаков с помощью Vulkan GPU.",
            "Extraktion visueller Merkmale mit Vulkan-GPU beschleunigen.",
            "Acelerar la extracción de características visuales con GPU Vulkan.",
            "Accélérer l'extraction des caractéristiques visuelles via le GPU Vulkan."
        },
        {
            "Incrementally scan watched folders when files are added, modified, or removed.",
            "自动响应监控目录中的文件新增、修改或删除并增量更新索引。",
            "自動回應監控目錄中的檔案新增、修改或刪除並增量更新索引。",
            "監視フォルダ内のファイル追加・変更・削除を検出し差分更新します。",
            "Автоматически обновлять индекс при изменении файлов в выбранных папках.",
            "Überwachte Ordner bei Dateiänderungen inkrementell aktualisieren.",
            "Actualizar el índice automáticamente cuando cambien archivos en las carpetas.",
            "Mettre à jour l'index automatiquement lors des changements de fichiers."
        },
        {
            "Upper bound of precomputed visual links stored per image in the database.",
            "数据库中每张图最多预存的相似关联边数量，数值越大召回越宽但索引略大。",
            "資料庫中每張圖最多預存的相似關聯邊數量，數值越大召回越寬但索引略大。",
            "データベースに保存する1画像あたりの類似リンク上限数。",
            "Максимальное число сохраняемых связей схожести на одно изображение.",
            "Obergrenze gespeicherter Ähnlichkeitsverknüpfungen pro Bild.",
            "Límite superior de enlaces de similitud guardados por imagen.",
            "Nombre maximal de liens de similarité stockés par image."
        }
    };
    const size_t rawLoc = g_localeIdx.load(std::memory_order_acquire);
    const size_t loc = (rawLoc < 8u) ? rawLoc : 0u;
    static thread_local QVX_ParamDesc tl_params[5]{};
    tl_params[0] = qvx::MakeFloatParam("min_similarity", kParamNames[0][loc], kParamTips[0][loc], 0.35f, 1.00f, 0.85f, 0.01f, "%.2f");
    tl_params[1] = qvx::MakeToggleParam("allow_color_variant", kParamNames[1][loc], kParamTips[1][loc], false);
    tl_params[2] = qvx::MakeToggleParam("use_gpu", kParamNames[2][loc], kParamTips[2][loc], true);
    tl_params[3] = qvx::MakeToggleParam("watch_enabled", kParamNames[3][loc], kParamTips[3][loc], true);
    tl_params[4] = qvx::MakeIntSliderParam("max_edges_per_image", kParamNames[4][loc], kParamTips[4][loc], 8, 64, 32, 4, "%d");
    return &tl_params[index];
}

int32_t Common_SetParamNumber(const char* param_id, float value) {
    if (!param_id) return QVX_E_INVALIDARG;
    if (std::strcmp(param_id, "min_similarity") == 0) {
        g_paramMinSimilarity.store(std::clamp(value, 0.35f, 1.00f), std::memory_order_release);
        return QVX_OK;
    }
    if (std::strcmp(param_id, "allow_color_variant") == 0) {
        g_paramAllowColorVariant.store(value != 0.0f, std::memory_order_release);
        return QVX_OK;
    }
    if (std::strcmp(param_id, "use_gpu") == 0) {
        g_paramUseGpu.store(value != 0.0f, std::memory_order_release);
        return QVX_OK;
    }
    if (std::strcmp(param_id, "watch_enabled") == 0) {
        g_paramWatchEnabled.store(value != 0.0f, std::memory_order_release);
        return QVX_OK;
    }
    if (std::strcmp(param_id, "max_edges_per_image") == 0) {
        g_paramMaxEdges.store(std::clamp(static_cast<int>(value), 8, 64), std::memory_order_release);
        return QVX_OK;
    }
    return QVX_E_INVALIDARG;
}

uint32_t Common_GetAssetCount(void) {
    uint32_t cnt = 0;
    for (const auto& p : kPresets) {
        if (p.assetId && p.downloadUrl) ++cnt;
    }
    return cnt;
}

const QVX_AssetDesc* Common_GetAssetDesc(uint32_t index) {
    uint32_t cur = 0;
    for (const auto& p : kPresets) {
        if (p.assetId && p.downloadUrl) {
            if (cur == index) {
                static thread_local QVX_AssetDesc tl_desc{};
                const size_t rawLoc = g_localeIdx.load(std::memory_order_acquire);
                const size_t loc = (rawLoc < 8u) ? rawLoc : 0u;
                tl_desc = {};
                tl_desc.struct_size = sizeof(QVX_AssetDesc);
                tl_desc.asset_id = p.assetId;
                tl_desc.display_name = p.displayNames[loc];
                tl_desc.description = p.descriptions[loc];
                tl_desc.extract_subdir = "models";
                tl_desc.download_url = p.downloadUrl;
                tl_desc.sha256 = "";
                tl_desc.file_size_bytes = p.assetSizeBytes;
                tl_desc.is_installed = IsPresetModelPresent(p);
                tl_desc.is_required = false;
                return &tl_desc;
            }
            ++cur;
        }
    }
    return nullptr;
}

void Common_NotifyAssetsChanged(void) {
    // Models are checked dynamically on PresetInfo/AssetDesc/Init; nothing cached to invalidate globally.
}

constexpr QVX_Indexer_VTable g_indexerVTable = {
    sizeof(QVX_Indexer_VTable),
    QVX_INDEXER_KIND_SIMILARITY,
    QVX_INDEXER_CAP_WATCH_DIR | QVX_INDEXER_CAP_INCREMENTAL |
        QVX_INDEXER_CAP_QUERY_BY_PATH | QVX_INDEXER_CAP_QUERY_BY_IMAGE |
        QVX_INDEXER_CAP_COLOR_VARIANT | QVX_INDEXER_CAP_BACKGROUND_WORKER |
        QVX_INDEXER_CAP_GPU,
    &Indexer_GetPresetCount,
    &Indexer_GetPresetInfo,
    &Indexer_CreateContext,
    &Indexer_DestroyContext,
    &Indexer_SetWatchRoots,
    &Indexer_GetStatus,
    &Indexer_OnFileEvent,
    &Indexer_ClearIndex,
    &Indexer_Query,
    &Indexer_FreeResult,
    &Indexer_RunWorker,
    &Indexer_SetLanguage
};

const void* QvxGetInterface(uint32_t interfaceId, uint32_t interfaceVersion) noexcept {
    if (interfaceId == QVX_IFACE_INDEXER && interfaceVersion == QVX_INDEXER_INTERFACE_VERSION) {
        return &g_indexerVTable;
    }
    return nullptr;
}

constexpr QVX_PluginHeader g_pluginHeader = {
    sizeof(QVX_PluginHeader),
    QVX_ABI_VERSION,
    kPluginId,
    "Visual Similarity & Duplicate Indexer",
    "QuickView Core Team",
    QVX_PLUGIN_VERSION_STR,
    QVX_FLAG_THREAD_SAFE,
    (1u << QVX_IFACE_INDEXER),
    &QvxGetInterface,
    &Indexer_SetLanguage,
    &Common_GetParamCount,
    &Common_GetParamDesc,
    &Common_SetParamNumber,
    nullptr,
    &Common_GetAssetCount,
    &Common_GetAssetDesc,
    &Common_NotifyAssetsChanged
};

} // namespace

extern "C" QVX_API bool qvx_init(const QVX_HostServices* host, const QVX_PluginHeader** outHeader) {
    if (!outHeader) return false;
    {
        std::lock_guard<std::mutex> lock(g_globalMutex);
        if (host && host->struct_size >= sizeof(QVX_HostServices)) {
            g_host = *host;
            g_hasHost = true;
        }
    }
    *outHeader = &g_pluginHeader;
    return true;
}

extern "C" QVX_API void qvx_shutdown(void) {
    std::lock_guard<std::mutex> lock(g_globalMutex);
    if (g_liveContextCount.load(std::memory_order_acquire) == 0u && g_gpuCreated) {
        ncnn::destroy_gpu_instance();
        g_gpuCreated = false;
    }
    g_hasHost = false;
}
