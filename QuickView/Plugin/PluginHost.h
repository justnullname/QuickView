#pragma once
// ============================================================================
// PluginHost.h - Universal Multi-Plugin Host Coordinator (QVX v3)
// ============================================================================
// Zero-bloat, data-driven host for QVX v3 plugins:
// 1. Cold boot uses static manifest.json scanning via PluginRegistry (0 LoadLibrary).
// 2. Lazy-loads plugins only upon inspection/execution, injecting QVX_HostServices.
// 3. Safe in-process DLL lifetime: never calls FreeLibrary on active GPU/AI DLLs;
//    updates/uninstalls retire locked binaries to *.pending_delete cleanly.
// 4. Generic preset, dynamic parameter, and multi-archive asset management.
// ============================================================================

#include "PluginRegistry.h"
#include "OcrTypes.h"
#include "abi/qvx_core.h"
#include "abi/qvx_decoder.h"
#include "abi/qvx_processor.h"
#include "abi/qvx_analyzer.h"
#include "abi/qvx_indexer.h"
#include "abi/qvx_shell_ext.h"
#include "abi/qvx_peek.h"
#include <windows.h>
#include <d3d11.h>
#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace QuickView {

enum class PluginInstallState {
    NotInstalled,
    UpdateAvailable,
    Installed
};

struct RemotePluginItem {
    std::string id;
    std::string name;
    std::string version;
    std::string author;
    std::string category;
    std::string abiVersion;
    std::string description;
    std::vector<std::string> extensions;
    std::string downloadUrl;
    std::string fileName;
    uint64_t fileSize = 0;
    std::string sha256;
    std::string minAppVersion;
    std::string storeProductId;
};

struct AvailablePluginUpdate {
    std::string pluginId;
    std::string displayName;
    std::string installedVersion;
    std::string remoteVersion;
    std::string minAppVersion;
    bool appVersionCompatible = true;
    std::wstring fileName;
    std::string downloadUrl;
    std::string sha256;
    uint64_t fileSize = 0;
};

struct PluginPresetEntry {
    std::string presetId;
    std::string displayName;
    std::string description;
    std::string requiredAssetId;
    float scale = 1.0f;
    bool isHdrCapable = false;
    bool outputHasAlpha = false;
    bool isInstalled = true;
    bool isDynamicAuto = false;
    bool defaultCompareMode = false;
    uint32_t preferredTileSize = 0;
    uint32_t defaultDebounceMs = 150;
    uint32_t maxInputDim = 0;
    uint64_t maxInputPixels = 0;
    uint64_t assetSizeBytes = 0;
    std::string assetDownloadUrl;
    std::string assetSha256;
};

using SrModelEntry = PluginPresetEntry;

struct PluginParamOption {
    int32_t value = 0;
    std::string label;
};

struct PluginParamEntry {
    std::string id;
    std::string label;
    std::string tooltip;
    std::string group;
    std::string visibleForPreset;
    QVX_ParamType type = QVX_PARAM_TYPE_BOOL;

    bool defaultBool = false;
    int32_t intMin = 0;
    int32_t intMax = 0;
    int32_t intStep = 1;
    int32_t intDefault = 0;
    float floatMin = 0.0f;
    float floatMax = 0.0f;
    float floatStep = 0.01f;
    float floatDefault = 0.0f;
    std::string formatStr;

    int32_t enumDefault = 0;
    std::vector<PluginParamOption> enumOptions;

    std::string stringDefault;
    uint32_t stringMaxLen = 256;

    float currentNumber = 0.0f;
    std::string currentString;
};

struct PluginAssetEntry {
    std::string assetId;
    std::string displayName;
    std::string description;
    std::string extractSubdir;
    std::string downloadUrl;
    std::string sha256;
    uint64_t fileSizeBytes = 0;
    bool isInstalled = false;
    bool isRequired = false;
};

struct IndexerHitItem {
    std::wstring filePath;
    std::string badgeText;
    float visualScore = 0.0f;
    float colorScore = 0.0f;
    uint32_t groupId = 0;
    uint32_t flags = 0;
};

struct PluginDecoderPageInfo {
    uint32_t pageCount = 1;
    uint32_t pageIndex = 0;
    float pageWidthDip = 0.0f;
    float pageHeightDip = 0.0f;
    uint32_t nativeWidth = 0;
    uint32_t nativeHeight = 0;
    std::string formatName;
    std::string formatDetails;
    uint32_t decoderCaps = 0;
};

// RAII owner for host-allocated buffers returned by QVX_IFACE_DECODER.
// Pixels and ICC buffers are allocated via HostSvc_AllocBuffer (_aligned_malloc)
// and may be detached zero-copy into RawImageFrame / DecodeResult.
struct PluginDecoderResult {
    uint8_t* pixels = nullptr;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t stride = 0;
    uint32_t sourceWidth = 0;
    uint32_t sourceHeight = 0;
    QVX_PixelFormat format = QVX_PIXFMT_BGRA8888;
    bool hasAlpha = false;
    bool isPremultiplied = true;
    uint32_t pageCount = 1;
    uint32_t pageIndex = 0;
    float pageWidthDip = 0.0f;
    float pageHeightDip = 0.0f;
    QVX_ColorPrimaries colorPrimaries = QVX_PRIMARIES_SRGB;
    QVX_TransferFn transferFn = QVX_TRANSFER_SRGB;
    uint32_t nominalBitDepth = 8;
    uint8_t* iccData = nullptr;
    uint32_t iccSize = 0;
    uint8_t* gainmapPixels = nullptr;
    uint32_t gainmapWidth = 0;
    uint32_t gainmapHeight = 0;
    uint32_t gainmapStride = 0;
    float gainmapHeadroom = 0.0f;
    std::string formatName;
    std::string formatDetails;
    std::string loaderName;
    std::string pluginId;
    uint32_t decoderCaps = 0;

    PluginDecoderResult() = default;
    ~PluginDecoderResult() { Reset(); }
    PluginDecoderResult(const PluginDecoderResult&) = delete;
    PluginDecoderResult& operator=(const PluginDecoderResult&) = delete;
    PluginDecoderResult(PluginDecoderResult&& other) noexcept { *this = std::move(other); }
    PluginDecoderResult& operator=(PluginDecoderResult&& other) noexcept {
        if (this != &other) {
            Reset();
            pixels = std::exchange(other.pixels, nullptr);
            width = other.width;
            height = other.height;
            stride = other.stride;
            sourceWidth = other.sourceWidth;
            sourceHeight = other.sourceHeight;
            format = other.format;
            hasAlpha = other.hasAlpha;
            isPremultiplied = other.isPremultiplied;
            pageCount = other.pageCount;
            pageIndex = other.pageIndex;
            pageWidthDip = other.pageWidthDip;
            pageHeightDip = other.pageHeightDip;
            colorPrimaries = other.colorPrimaries;
            transferFn = other.transferFn;
            nominalBitDepth = other.nominalBitDepth;
            iccData = std::exchange(other.iccData, nullptr);
            iccSize = std::exchange(other.iccSize, 0);
            gainmapPixels = std::exchange(other.gainmapPixels, nullptr);
            gainmapWidth = std::exchange(other.gainmapWidth, 0);
            gainmapHeight = std::exchange(other.gainmapHeight, 0);
            gainmapStride = std::exchange(other.gainmapStride, 0);
            gainmapHeadroom = std::exchange(other.gainmapHeadroom, 0.0f);
            formatName = std::move(other.formatName);
            formatDetails = std::move(other.formatDetails);
            loaderName = std::move(other.loaderName);
            pluginId = std::move(other.pluginId);
            decoderCaps = other.decoderCaps;
        }
        return *this;
    }

    uint8_t* DetachPixels() noexcept { return std::exchange(pixels, nullptr); }
    uint8_t* DetachGainmapPixels() noexcept { return std::exchange(gainmapPixels, nullptr); }

    void Reset() noexcept {
        if (pixels) {
            _aligned_free(pixels);
            pixels = nullptr;
        }
        if (iccData) {
            _aligned_free(iccData);
            iccData = nullptr;
        }
        if (gainmapPixels) {
            _aligned_free(gainmapPixels);
            gainmapPixels = nullptr;
        }
        iccSize = 0;
        gainmapWidth = 0;
        gainmapHeight = 0;
        gainmapStride = 0;
        gainmapHeadroom = 0.0f;
        width = 0;
        height = 0;
        stride = 0;
        sourceWidth = 0;
        sourceHeight = 0;
    }
};

using DecoderConfigChangedCallback = void (*)(const char* pluginId, const char* paramId, void* userData);

using HostThumbDecodeFn = int32_t (*)(
    void* userData,
    const char* filePathUtf8,
    uint32_t maxEdge,
    uint8_t** outBgra,
    uint32_t* outW,
    uint32_t* outH,
    uint32_t* outStride
);

class PluginHost {
public:
    static PluginHost& Instance() noexcept {
        // Immortal singleton avoids static-destruction UAF while detached background threads wind down;
        // atexit triggers idempotent Shutdown() before CRT/DLL teardown cleanly releases GPU/AI runtimes.
        static PluginHost* s_instance = []() {
            auto* inst = new PluginHost();
            std::atexit([]() noexcept { PluginHost::Instance().Shutdown(); });
            return inst;
        }();
        return *s_instance;
    }

    using DownloadProgressCallback = void (*)(float progress, bool finished, bool success, void* userData);
    using ManifestCallback = void (*)(const std::vector<RemotePluginItem>& items, void* userData);
    using UINotifyCallback = void (*)(void* userData);

    // --- Static Registry Discovery (0 LoadLibrary) ---
    void RefreshRegistry(const std::wstring& customRoot = L"");
    std::vector<PluginRecord> GetInstalledPlugins() const;
    bool FindInstalledPlugin(std::string_view pluginId, PluginRecord& outRecord) const;

    // --- Configuration & INI Persistence ---
    void LoadConfig(const wchar_t* iniPath);
    void SaveConfig(const wchar_t* iniPath) const;
    void ResetToDefaults();

    // --- Universal Multi-Plugin State & Reflection ---
    bool IsPluginEnabled(std::string_view pluginId) const;
    void SetPluginEnabled(const std::string& pluginId, bool enable);

    std::string GetPluginActivePreset(std::string_view pluginId) const;
    void SetPluginActivePreset(const std::string& pluginId, const std::string& presetId);

    std::vector<PluginPresetEntry> GetPluginPresets(const std::string& pluginId);
    std::vector<PluginParamEntry> GetPluginParams(const std::string& pluginId);
    std::vector<PluginAssetEntry> GetPluginAssets(const std::string& pluginId);

    float GetPluginParamNumber(std::string_view pluginId, std::string_view paramId, float defaultVal = 0.0f) const;
    void SetPluginParamNumber(const std::string& pluginId, const std::string& paramId, float val);

    std::string GetPluginParamString(std::string_view pluginId, std::string_view paramId, std::string_view defaultVal = {}) const;
    void SetPluginParamString(const std::string& pluginId, const std::string& paramId, const std::string& val);

    void SetLanguage(const std::string& langCode);
    std::string GetLanguage() const;

    // --- Universal Package & Asset Management ---
    void SetDataRootOverrideForTesting(const std::wstring& rootDir);
    std::wstring GetWritablePluginsDirectory() const;
    std::wstring GetWritablePluginDataDirectory(std::string_view pluginId) const;
    void OpenPluginDataDirectory(std::string_view pluginId) const;

    bool DownloadPluginPackage(
        const std::string& pluginId,
        const std::wstring& fileName,
        const std::string& downloadUrl,
        const std::string& expectedSha256,
        DownloadProgressCallback onProgress,
        void* userData = nullptr
    );
    bool DownloadPluginAsset(
        const std::string& pluginId,
        const std::string& assetId,
        DownloadProgressCallback onProgress,
        void* userData = nullptr
    );
    bool UninstallPlugin(const std::string& pluginId);

    static std::string CalculateSHA256(const std::wstring& filePath);
    static int ComparePluginVersions(std::string_view a, std::string_view b) noexcept {
        return PluginRegistry::CompareVersions(a, b);
    }
    static bool IsAppVersionCompatible(std::string_view currentAppVer, std::string_view minAppVer) noexcept {
        if (minAppVer.empty() || currentAppVer.empty()) return true;
        return PluginRegistry::CompareVersions(currentAppVer, minAppVer) >= 0;
    }

    // --- Generic Image Processor Execution ---
    bool EnsureProcessorContext(const std::string& pluginId, ID3D11Device* pDevice);
    int32_t ExecuteImageProcessorGpu(
        const std::string& pluginId,
        ID3D11Device* pDevice,
        ID3D11Texture2D* inTexture,
        uint32_t inWidth, uint32_t inHeight,
        ID3D11Texture2D* outTexture,
        uint32_t outWidth, uint32_t outHeight,
        QVX_CancelPredicate checkCancel = nullptr,
        void* cancelUserData = nullptr,
        QVX_ProgressCallback onProgress = nullptr,
        void* progressUserData = nullptr
    );
    void ReleasePluginContext(std::string_view pluginId);

    // --- Generic Analyzer Services (QVX_IFACE_ANALYZER / OCR) ---
    std::string GetActiveOcrPluginId() const;
    void SetActiveOcrPluginId(const std::string& pluginId);
    std::vector<PluginRecord> GetInstalledOcrPlugins() const;
    int32_t ExecuteOcrAnalyze(
        const std::string& pluginId,
        const QVX_AnalyzerInput& input,
        QuickView::Ocr::OcrDocument& outDoc,
        std::string* outError = nullptr
    );
    void ReleaseIdleAnalyzerContexts(uint64_t idleTimeoutMs = 60000);
    void ReleaseAnalyzerContextNow(std::string_view pluginId = {});

    // --- Generic Indexer Services (QVX_IFACE_INDEXER) ---
    void SetHostThumbDecodeCallback(HostThumbDecodeFn fn, void* userData);
    std::string GetActiveIndexerPluginId() const;
    void SetActiveIndexerPluginId(const std::string& pluginId);
    std::vector<PluginRecord> GetInstalledIndexerPlugins() const;

    std::vector<std::wstring> GetIndexerWatchRoots(std::string_view pluginId) const;
    void SetIndexerWatchRoots(const std::string& pluginId, const std::vector<std::wstring>& roots);
    bool GetIndexerContinueInBackground(std::string_view pluginId) const;
    void SetIndexerContinueInBackground(const std::string& pluginId, bool enable);

    int32_t QueryIndexerRelatedByPath(
        const std::string& pluginId,
        const std::wstring& filePath,
        float minScore,
        bool allowColorVariant,
        uint32_t maxResults,
        std::vector<IndexerHitItem>& outHits
    );
    int32_t QueryIndexerAllGroups(
        const std::string& pluginId,
        float minScore,
        bool allowColorVariant,
        uint32_t maxResults,
        std::vector<IndexerHitItem>& outHits
    );
    void NotifyIndexerFileEvent(const std::wstring& filePath, uint32_t eventKind);
    bool GetIndexerStatus(const std::string& pluginId, QVX_IndexerStatus& outStatus);
    bool ClearIndexerData(const std::string& pluginId);
    bool LaunchIndexerWorker(const std::string& pluginId, bool fullRescan);
    int RunIndexerWorkerProcess(const std::string& pluginId, bool fullRescan, bool skipCloudPlaceholders = true);

    // --- Generic Decoder Services (QVX_IFACE_DECODER) ---
    bool HasAnyDecoderPlugins() const noexcept { return m_hasAnyDecoders.load(std::memory_order_acquire); }
    bool HasOverrideDecoderPlugins() const noexcept { return m_hasOverrideDecoders.load(std::memory_order_acquire); }
    bool IsPluginDocumentExtension(std::wstring_view ext) const;
    bool IsPluginImageExtension(std::wstring_view ext) const;
    std::vector<std::wstring> GetPluginDecoderExtensions(QVX_DecoderRole roleFilter = QVX_DECODER_ROLE_UNKNOWN) const;
    std::string FindDecoderPluginForPath(
        std::wstring_view filePath,
        QVX_DecoderPriority priorityFilter,
        uint32_t* outCaps = nullptr
    ) const;
    // Zero-LoadLibrary capability query for any enabled decoder matching filePath
    // (checks OVERRIDE first, then FALLBACK when includeFallback is true).
    uint32_t GetDecoderCapsForPath(std::wstring_view filePath, bool includeFallback = true) const;
    int32_t QueryPluginPageInfo(
        const std::string& pluginId,
        const std::wstring& filePath,
        uint32_t pageIndex,
        PluginDecoderPageInfo& outInfo,
        const uint8_t* memBuf = nullptr,
        size_t memLen = 0
    );
    int32_t QueryPluginDocumentPageCount(
        const std::string& pluginId,
        const std::wstring& filePath,
        uint32_t& outPageCount,
        const uint8_t* memBuf = nullptr,
        size_t memLen = 0
    );
    int32_t DecodePluginPage(
        const std::string& pluginId,
        const std::wstring& filePath,
        uint32_t pageIndex,
        uint32_t targetMaxEdge,
        bool isThumbnail,
        bool preferHdrFp16,
        QVX_CancelPredicate checkCancel,
        void* cancelUserData,
        PluginDecoderResult& outResult,
        const uint8_t* memBuf = nullptr,
        size_t memLen = 0
    );
    int32_t DecodePluginRegion(
        const std::string& pluginId,
        const std::wstring& filePath,
        uint32_t pageIndex,
        const float normRect[4],
        uint32_t dstWidth,
        uint32_t dstHeight,
        QVX_CancelPredicate checkCancel,
        void* cancelUserData,
        PluginDecoderResult& outResult
    );
    int32_t ExtractPluginPageText(
        const std::string& pluginId,
        const std::wstring& filePath,
        uint32_t pageIndex,
        QVX_CancelPredicate checkCancel,
        void* cancelUserData,
        QuickView::Ocr::OcrDocument& outDoc,
        const uint8_t* memBuf = nullptr,
        size_t memLen = 0
    );
    void ClearDecoderCache(std::string_view pluginId = {});
    void SetDecoderConfigChangedCallback(DecoderConfigChangedCallback cb, void* userData = nullptr);

    // --- Generic Shell Extension Services (QVX_IFACE_SHELL_EXT) ---
    void SetInProcThumbLookupCallback(QVX_InProcThumbLookupFn fn, void* userData);
    QVX_ShellRegState GetShellExtRegistrationState(const std::string& pluginId);
    bool SyncShellExtRegistration(const std::string& pluginId);
    bool RefreshShellExtCache(const std::string& pluginId);
    bool ShouldWarmupSystemThumbCache(std::wstring_view filePath);

    // --- Quick Peek Service (QVX_IFACE_PEEK) ---
    QVX_PeekDaemonState GetPeekDaemonState(const std::string& pluginId);
    QVX_PeekAutoStartState GetPeekAutoStartDetail(const std::string& pluginId);
    bool SyncPeekDaemon(const std::string& pluginId);
    bool StopPeekDaemon(const std::string& pluginId, bool removeAutostart = false);
    int32_t ResolvePeekSelectedPath(uint64_t targetTopHwnd, uint64_t targetTabHwnd, std::wstring& outPath);
    bool GetPeekTriggerConfig(uint32_t& outMode, uint32_t& outModifiers, uint32_t& outVk, uint32_t& outIdleTimeoutSec);
    bool ProbePeekHotkey(const std::string& pluginId, uint32_t win32Mods, uint32_t vk);

    // --- Remote Marketplace & Update Engine ---
    using ManifestFetchedCallback = void (*)(bool success, void* userData);
    void FetchRemoteManifestAsync(ManifestCallback callback, void* userData = nullptr);
    std::vector<RemotePluginItem> GetCachedRemoteManifest() const;
    bool IsFetchingManifest() const;
    bool HasFetchedLiveManifest() const noexcept { return m_hasLiveManifest.load(std::memory_order_acquire); }
    uint64_t GetLastManifestAttemptTickMs() const noexcept { return m_lastManifestAttemptTickMs.load(std::memory_order_acquire); }
    uint64_t GetRegistryGeneration() const noexcept { return m_registryGeneration.load(std::memory_order_acquire); }
    bool IsAnyPackageDownloading() const noexcept { return m_activePackageDownloads.load(std::memory_order_acquire) > 0; }
    void TriggerManifestFetch();
    bool HasAnyUpdatableInstalledPlugins() const;
    std::vector<AvailablePluginUpdate> GetAvailablePluginUpdates(std::string_view currentAppVersion) const;
    size_t GetCompatiblePluginUpdateCount(std::string_view currentAppVersion) const;
    void SetManifestFetchedCallback(ManifestFetchedCallback cb, void* userData = nullptr);
    void SetCachedRemoteManifestForTesting(std::vector<RemotePluginItem> items);
    void SetUINotifyCallback(UINotifyCallback cb, void* userData = nullptr);
    void NotifyUI() const;

    // --- Thin Upscaler Facade (Delegates Generically to Active QVX_PROC_KIND_UPSCALER) ---
    std::string GetActiveUpscalerPluginId() const;
    void SetActiveUpscalerPluginId(const std::string& pluginId);

    PluginInstallState GetSrPluginInstallState() const;
    bool IsSrPluginEnabled() const;
    void SetSrPluginEnabled(bool enable);

    std::string GetSrModelId() const;
    void SetSrModelId(const std::string& modelId);

    std::vector<PluginPresetEntry> GetCurrentSrModels();
    float GetCurrentSrModelScale();
    bool IsCurrentSrPresetDynamicAuto();
    std::wstring GetModelDisplayName(const std::string& modelId);

    bool IsSrAutoTriggerEnabled() const;
    void SetSrAutoTriggerEnabled(bool enable);
    bool IsSrOpenInCompareMode() const;
    void SetSrOpenInCompareMode(bool enable);
    bool IsSrPromptModelOnHotkey() const;
    void SetSrPromptModelOnHotkey(bool prompt);
    int GetSrDebounceDelayMs() const;
    void SetSrDebounceDelayMs(int delayMs);
    float GetSrAutoTriggerMaxSourceMp() const;
    void SetSrAutoTriggerMaxSourceMp(float maxMp);
    uint32_t GetSrAutoTriggerMaxWidth() const;
    void SetSrAutoTriggerMaxWidth(uint32_t maxW);
    uint32_t GetSrAutoTriggerMaxHeight() const;
    void SetSrAutoTriggerMaxHeight(uint32_t maxH);

    static constexpr uint32_t MAX_SR_INPUT_DIMENSION = 4096;
    static constexpr uint64_t MAX_SR_INPUT_PIXELS = 16777216;
    bool CanExecuteSrOnDimensions(uint32_t inW, uint32_t inH, std::wstring* outReason = nullptr);
    bool EnsureSrContext(ID3D11Device* pDevice);
    int32_t ExecuteSrUpscaleGpu(
        ID3D11Device* pDevice,
        ID3D11Texture2D* inTexture,
        uint32_t inWidth, uint32_t inHeight,
        ID3D11Texture2D* outTexture,
        uint32_t outWidth, uint32_t outHeight,
        QVX_CancelPredicate checkCancel = nullptr,
        void* cancelUserData = nullptr,
        QVX_ProgressCallback onProgress = nullptr,
        void* progressUserData = nullptr
    );

    void InvalidateModelCache();
    std::string GetLastExecutionLog() const;
    double GetLastDurationMs() const;
    [[nodiscard]] bool IsShuttingDown() const noexcept {
        return m_shuttingDown.load(std::memory_order_acquire);
    }
    void Shutdown();

private:
    PluginHost() = default;
    ~PluginHost() { Shutdown(); }

    PluginHost(const PluginHost&) = delete;
    PluginHost& operator=(const PluginHost&) = delete;

    int32_t ExecuteIndexerQuery(
        const std::string& pluginId,
        QVX_IndexQueryKind kind,
        const std::wstring& filePath,
        float minScore,
        bool allowColorVariant,
        uint32_t maxResults,
        std::vector<IndexerHitItem>& outHits
    );

    struct PluginConfigState {
        std::string pluginId;
        bool enabled = false;
        std::string activePresetId;
        std::vector<std::pair<std::string, float>> numParams;
        std::vector<std::pair<std::string, std::string>> strParams;
        std::vector<std::wstring> watchRoots;
        bool continueInBackground = true;
    };

    struct HostServiceContext {
        std::atomic<const char*> pluginDirPtr{ "" };
        std::atomic<const char*> dataDirPtr{ "" };
        std::mutex storageMutex;
        std::vector<std::unique_ptr<std::string>> dirStorage;

        void SetDirs(std::string pluginDir, std::string dataDir) {
            std::lock_guard<std::mutex> lock(storageMutex);
            auto p = std::make_unique<std::string>(std::move(pluginDir));
            auto d = std::make_unique<std::string>(std::move(dataDir));
            const char* pPtr = p->c_str();
            const char* dPtr = d->c_str();
            dirStorage.push_back(std::move(p));
            dirStorage.push_back(std::move(d));
            pluginDirPtr.store(pPtr, std::memory_order_release);
            dataDirPtr.store(dPtr, std::memory_order_release);
        }
    };

    struct LoadedPlugin {
        std::string pluginId;
        std::wstring entryFullPath;
        HMODULE hModule = nullptr;
        std::unique_ptr<HostServiceContext> serviceCtx;
        QVX_HostServices services{};
        const QVX_PluginHeader* header = nullptr;
        const QVX_Decoder_VTable* decoderVTable = nullptr;
        const QVX_Processor_VTable* procVTable = nullptr;
        const QVX_Analyzer_VTable* analyzerVTable = nullptr;
        const QVX_Indexer_VTable* indexerVTable = nullptr;
        const QVX_ShellExt_VTable* shellExtVTable = nullptr;
        const QVX_Peek_VTable* peekVTable = nullptr;
        QVX_ProcContext procContext = nullptr;
        QVX_AnalyzerContext analyzerContext = nullptr;
        QVX_IndexerContext indexerReaderCtx = nullptr;
        std::string contextPresetId;
        std::string analyzerContextPresetId;
        std::string indexerContextPresetId;
        std::atomic<uint64_t> analyzerLastUsedTickMs{0};
        std::atomic<uint32_t> analyzerInFlight{0};
        std::atomic<int32_t> activeDecoderDocs{0};
        ID3D11Device* cachedDevice = nullptr;
        bool retired = false;
        bool shutdownCalled = false;
    };

    static const char* QvxHost_GetPluginDir(void* ctx) noexcept;
    static const char* QvxHost_GetDataDir(void* ctx) noexcept;
    static int32_t QvxHost_DecodeThumbnail(
        void* ctx,
        const char* filePathUtf8,
        uint32_t maxEdge,
        uint8_t** outBgra,
        uint32_t* outW,
        uint32_t* outH,
        uint32_t* outStride
    ) noexcept;

    void EnsureRegistryScannedLocked() const;
    PluginConfigState* FindConfigStateLocked(std::string_view pluginId);
    const PluginConfigState* FindConfigStateLocked(std::string_view pluginId) const;
    PluginConfigState& GetOrCreateConfigStateLocked(std::string_view pluginId);

    LoadedPlugin* FindLoadedLocked(std::string_view pluginId, bool includeRetired = false) const;
    LoadedPlugin* EnsurePluginLoadedLocked(std::string_view pluginId);
    void SyncConfigToHeaderAndContextLocked(LoadedPlugin& lp);
    void ReleasePluginContextLocked(LoadedPlugin& lp);
    void RetirePluginLocked(std::string_view pluginId);
    void WaitForAllInFlight();
    void WaitForAllBgTasks();
    std::string ResolveActiveUpscalerIdLocked() const;
    std::string ResolveActiveOcrIdLocked() const;
    std::vector<PluginAssetEntry> CollectAssetsLocked(const PluginRecord& rec, LoadedPlugin* lp);

    mutable std::recursive_mutex m_mutex;
    std::mutex m_analyzerExecMutex;
    std::mutex m_inFlightMutex;
    std::condition_variable m_inFlightCv;
    uint32_t m_inFlightCount = 0;
    std::mutex m_bgMutex;
    std::condition_variable m_bgCv;
    uint32_t m_bgTaskCount = 0;
    std::mutex m_downloadMutex;
    std::vector<std::string> m_activeDownloads;
    std::atomic<bool> m_shuttingDown{false};
    std::atomic<bool> m_shutdownDone{false};

    mutable PluginRegistry m_registry;
    mutable bool m_registryScanned = false;
    std::wstring m_customRegistryRoot;
    std::wstring m_testDataRootOverride;

    std::vector<std::unique_ptr<LoadedPlugin>> m_loadedPlugins;
    std::vector<PluginConfigState> m_configStates;

    // Active Upscaler, OCR & Indexer behavioral configuration (atomic fast reads)
    std::string m_activeUpscalerPluginId;
    std::string m_activeOcrPluginId;
    std::string m_activeIndexerPluginId;
    std::atomic<bool> m_upscalerFallbackEnabled{false};
    std::string m_upscalerFallbackPreset;
    std::atomic<bool> m_srAutoTrigger{false};
    std::atomic<bool> m_srOpenInCompareMode{true};
    std::atomic<bool> m_srPromptModelOnHotkey{false};
    std::atomic<int> m_srDebounceDelayMs{150};
    std::atomic<float> m_srAutoTriggerMaxSourceMp{1.0f};
    std::atomic<uint32_t> m_srAutoTriggerMaxWidth{1080};
    std::atomic<uint32_t> m_srAutoTriggerMaxHeight{1080};
    std::string m_currentLanguage = "zh-CN";

    std::string m_lastLog;
    std::atomic<double> m_lastDurationMs{0.0};

    std::vector<RemotePluginItem> m_cachedManifest;
    std::atomic<bool> m_isFetchingManifest{false};
    std::atomic<bool> m_hasLiveManifest{false};
    std::atomic<uint64_t> m_lastManifestAttemptTickMs{0};
    mutable std::atomic<uint64_t> m_registryGeneration{0};
    std::atomic<uint32_t> m_activePackageDownloads{0};
    ManifestFetchedCallback m_manifestFetchedCb = nullptr;
    void* m_manifestFetchedUserData = nullptr;
    UINotifyCallback m_uiNotifyCb = nullptr;
    void* m_uiNotifyUserData = nullptr;

    QVX_InProcThumbLookupFn m_inProcThumbLookup = nullptr;
    void* m_inProcThumbUserData = nullptr;
    std::mutex m_thumbDecodeMutex;
    HostThumbDecodeFn m_hostThumbDecode = nullptr;
    void* m_hostThumbDecodeUserData = nullptr;

    // Zero-overhead decoder short-circuit flags (updated on registry scan / enable toggle)
    mutable std::atomic<bool> m_hasAnyDecoders{false};
    mutable std::atomic<bool> m_hasOverrideDecoders{false};

    // Immutable intrusive-refcounted decoder document entry.
    // Metadata fields are strictly immutable after construction -> zero data races across threads.
    // ClearDecoderCache detaches slots in O(1) without blocking the UI thread; in-flight leases
    // release and close_document() cleanly when their decode completes.
    struct CachedDecoderDoc {
        std::atomic<uint32_t> refCount{1};
        std::mutex docMutex; // Acquired only when !isThreadSafe
        std::string pluginId;
        std::wstring filePath;
        uint64_t fileSize = 0;
        uint64_t lastWriteTime = 0;
        uint32_t decoderCaps = 0;
        bool isThreadSafe = false;
        const QVX_Decoder_VTable* vtable = nullptr;
        QVX_DecoderDoc doc = nullptr;
        std::atomic<int32_t>* pluginActiveDocs = nullptr;

        void AddRef() noexcept { refCount.fetch_add(1, std::memory_order_relaxed); }
        void Release() noexcept;
    };

    class DecoderDocLease {
    public:
        DecoderDocLease() = default;
        explicit DecoderDocLease(CachedDecoderDoc* p) noexcept : m_ptr(p) {}
        ~DecoderDocLease() { Reset(); }
        DecoderDocLease(const DecoderDocLease&) = delete;
        DecoderDocLease& operator=(const DecoderDocLease&) = delete;
        DecoderDocLease(DecoderDocLease&& o) noexcept : m_ptr(std::exchange(o.m_ptr, nullptr)) {}
        DecoderDocLease& operator=(DecoderDocLease&& o) noexcept {
            if (this != &o) {
                Reset();
                m_ptr = std::exchange(o.m_ptr, nullptr);
            }
            return *this;
        }
        void Reset(CachedDecoderDoc* p = nullptr) noexcept {
            if (m_ptr) m_ptr->Release();
            m_ptr = p;
        }
        CachedDecoderDoc* Get() const noexcept { return m_ptr; }
        CachedDecoderDoc* operator->() const noexcept { return m_ptr; }
        explicit operator bool() const noexcept { return m_ptr != nullptr; }
    private:
        CachedDecoderDoc* m_ptr = nullptr;
    };

    struct DecoderCacheEntry {
        DecoderDocLease doc;
        uint64_t lastUsedSeq = 0;
    };
    mutable std::mutex m_decoderCacheMutex;
    std::array<DecoderCacheEntry, 2> m_decoderCache;
    uint64_t m_decoderCacheSeq = 0;
    std::atomic<uint64_t> m_decoderCacheEpoch{0};
    DecoderConfigChangedCallback m_decoderConfigChangedCb = nullptr;
    void* m_decoderConfigChangedUserData = nullptr;

    void RefreshDecoderShortCircuitFlagsLocked() const;
    bool ShouldSkipDecoderByConfigLocked(const PluginRecord& rec, std::wstring_view ext) const;
    DecoderDocLease AcquireDecoderDoc(
        const std::string& pluginId,
        const std::wstring& filePath,
        const uint8_t* memBuf,
        size_t memLen,
        int32_t& outHr
    );
};

using PluginManager = PluginHost;

} // namespace QuickView
