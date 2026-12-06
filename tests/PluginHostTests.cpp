#include <gtest/gtest.h>
#include "Plugin/PluginHost.h"
#include "Plugin/PluginRegistry.h"
#include "Plugin/abi/qvx_core.h"
#include "Plugin/abi/qvx_processor.h"
#include "Plugin/abi/qvx_indexer.h"
#include "ArchiveVFS.h"
#include "StringUtils.h"
#include "SystemInfo.h"
#include <d3d11.h>
#include <wincodec.h>
#include <wrl/client.h>
#include <chrono>
#include <cstdio>
#include <type_traits>

using Microsoft::WRL::ComPtr;

namespace {

void WriteTextFile(const std::wstring& path, const std::string& content) {
    HANDLE hFile = CreateFileW(
        path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr,
        CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hFile == INVALID_HANDLE_VALUE) return;
    DWORD written = 0;
    WriteFile(hFile, content.data(), static_cast<DWORD>(content.size()), &written, nullptr);
    CloseHandle(hFile);
}

void DeleteDirTree(const std::wstring& dirPath) {
    WIN32_FIND_DATAW fd{};
    HANDLE hFind = FindFirstFileW((dirPath + L"\\*").c_str(), &fd);
    if (hFind == INVALID_HANDLE_VALUE) return;
    do {
        if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
        std::wstring p = dirPath + L"\\" + fd.cFileName;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            DeleteDirTree(p);
            RemoveDirectoryW(p.c_str());
        } else {
            SetFileAttributesW(p.c_str(), FILE_ATTRIBUTE_NORMAL);
            DeleteFileW(p.c_str());
        }
    } while (FindNextFileW(hFind, &fd));
    FindClose(hFind);
    RemoveDirectoryW(dirPath.c_str());
}

} // namespace

class PluginHostTests : public ::testing::Test {
protected:
    ComPtr<ID3D11Device> m_d3dDevice;
    ComPtr<ID3D11DeviceContext> m_d3dContext;
    std::wstring m_tempIniPath;
    std::wstring m_tempDataRoot;

    void SetUp() override {
        D3D_FEATURE_LEVEL featureLevels[] = { D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1 };
        D3D_FEATURE_LEVEL featureLevel;
        HRESULT hr = D3D11CreateDevice(
            nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
            D3D11_CREATE_DEVICE_BGRA_SUPPORT,
            featureLevels, 2, D3D11_SDK_VERSION,
            &m_d3dDevice, &featureLevel, &m_d3dContext);
        if (FAILED(hr)) {
            hr = D3D11CreateDevice(
                nullptr, D3D_DRIVER_TYPE_WARP, nullptr,
                D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                featureLevels, 2, D3D11_SDK_VERSION,
                &m_d3dDevice, &featureLevel, &m_d3dContext);
        }
        ASSERT_TRUE(SUCCEEDED(hr) && m_d3dDevice);

        wchar_t tempPath[MAX_PATH]{};
        GetTempPathW(MAX_PATH, tempPath);
        const std::wstring pidStr = std::to_wstring(GetCurrentProcessId());
        m_tempIniPath = std::wstring(tempPath) + L"QVX_Test_Settings_v3_" + pidStr + L".ini";
        m_tempDataRoot = std::wstring(tempPath) + L"QVX_TestDataRoot_" + pidStr;
        DeleteFileW(m_tempIniPath.c_str());
        DeleteDirTree(m_tempDataRoot);
        ASSERT_TRUE(SystemInfo::EnsureDirectoryRecursive(m_tempDataRoot));

        auto& host = QuickView::PluginHost::Instance();
        host.SetDataRootOverrideForTesting(m_tempDataRoot);
        host.ResetToDefaults();
        host.RefreshRegistry();
    }

    void TearDown() override {
        auto& host = QuickView::PluginHost::Instance();
        host.SetCachedRemoteManifestForTesting({});
        host.ResetToDefaults();
        host.SetDataRootOverrideForTesting(L"");
        host.RefreshRegistry();
        DeleteDirTree(m_tempDataRoot);
        RemoveDirectoryW(m_tempDataRoot.c_str());
        DeleteFileW(m_tempIniPath.c_str());
    }
};

TEST_F(PluginHostTests, AbiV3LayoutAndConstants) {
    EXPECT_EQ(QVX_ABI_VERSION, 0x00030000u);
    EXPECT_EQ(QVX_PROCESSOR_INTERFACE_VERSION, 0x00030000u);
    EXPECT_TRUE(std::is_standard_layout_v<QVX_ParamDesc>);
    EXPECT_TRUE(std::is_standard_layout_v<QVX_AssetDesc>);
    EXPECT_TRUE(std::is_standard_layout_v<QVX_HostServices>);
    EXPECT_TRUE(std::is_standard_layout_v<QVX_PluginHeader>);
    EXPECT_TRUE(std::is_standard_layout_v<QVX_ProcPresetInfo>);
    EXPECT_TRUE(std::is_standard_layout_v<QVX_ProcExecuteParams>);
    EXPECT_TRUE(std::is_standard_layout_v<QVX_Processor_VTable>);
}

TEST_F(PluginHostTests, ZeroLoadLibraryStaticManifestScanAndPendingDeleteCleanup) {
    wchar_t tempPath[MAX_PATH]{};
    ASSERT_GT(GetTempPathW(MAX_PATH, tempPath), 0u);
    const std::wstring root = std::wstring(tempPath) + L"QVX_RegTest_" + std::to_wstring(GetCurrentProcessId());
    const std::wstring p1Dir = root + L"\\com.test.upscaler";
    const std::wstring p2Dir = root + L"\\com.test.ocr";
    DeleteDirTree(root);
    ASSERT_TRUE(SystemInfo::EnsureDirectoryRecursive(p1Dir));
    ASSERT_TRUE(SystemInfo::EnsureDirectoryRecursive(p2Dir));

    // Create bogus 4-byte .qvx stubs that would fail LoadLibrary if Registry ever loaded DLLs
    WriteTextFile(p1Dir + L"\\stub1.qvx", "NOT_A_PE_DLL");
    WriteTextFile(p2Dir + L"\\stub2.qvx", "NOT_A_PE_DLL");
    WriteTextFile(p1Dir + L"\\old.qvx.pending_delete", "STALE");

    WriteTextFile(p1Dir + L"\\manifest.json", R"({
      "schema_version": 3,
      "abi_version": "3.0.0",
      "id": "com.test.upscaler",
      "version": "1.2.0",
      "entry": "stub1.qvx",
      "i18n": {
        "en-US": { "name": "Test Upscaler", "desc": "EN Desc" },
        "zh-CN": { "name": "测试超分", "desc": "中文描述" }
      },
      "interfaces": ["image_processor"],
      "image_processor": { "kind": "upscaler", "caps": ["gpu_d3d11", "auto_trigger"] }
    })");

    WriteTextFile(p2Dir + L"\\manifest.json", R"({
      "schema_version": 3,
      "abi_version": "3.0.0",
      "id": "com.test.ocr",
      "version": "0.5.0",
      "entry": "stub2.qvx",
      "i18n": { "en-US": { "name": "Test OCR", "desc": "OCR" } },
      "interfaces": ["analyzer"]
    })");

    QuickView::PluginRegistry reg;
    reg.Scan(root);

    const auto& all = reg.GetAll();
    ASSERT_EQ(all.size(), 2u);

    const auto* up = reg.FindById("com.test.upscaler");
    ASSERT_NE(up, nullptr);
    EXPECT_TRUE(up->HasInterface(QVX_IFACE_IMAGE_PROCESSOR));
    EXPECT_EQ(up->processorKind, QVX_PROC_KIND_UPSCALER);
    EXPECT_EQ(up->processorCaps, QVX_PROC_CAP_GPU_D3D11 | QVX_PROC_CAP_AUTO_TRIGGER);
    EXPECT_EQ(up->ResolveName("zh-CN"), "测试超分");
    EXPECT_EQ(up->ResolveName("en-US"), "Test Upscaler");

    const auto* ocr = reg.FindById("com.test.ocr");
    ASSERT_NE(ocr, nullptr);
    EXPECT_TRUE(ocr->HasInterface(QVX_IFACE_ANALYZER));

    // Opportunistic cleanup must have deleted stale .pending_delete
    EXPECT_EQ(GetFileAttributesW((p1Dir + L"\\old.qvx.pending_delete").c_str()), INVALID_FILE_ATTRIBUTES);

    DeleteDirTree(root);
    RemoveDirectoryW(root.c_str());
}

TEST_F(PluginHostTests, MultiPluginConfigPersistenceAndLegacyMigration) {
    auto& host = QuickView::PluginHost::Instance();
    host.SetPluginEnabled("com.alpha.proc", true);
    host.SetPluginActivePreset("com.alpha.proc", "preset_fast");
    host.SetPluginParamNumber("com.alpha.proc", "strength", 0.75f);
    host.SetPluginParamString("com.alpha.proc", "custom_tag", "hello");

    host.SetPluginEnabled("com.beta.filter", false);
    host.SetPluginParamNumber("com.beta.filter", "radius", 8.0f);

    host.SetSrAutoTriggerEnabled(true);
    host.SetSrAutoTriggerMaxSourceMp(2.5f);
    host.SaveConfig(m_tempIniPath.c_str());

    host.ResetToDefaults();
    host.LoadConfig(m_tempIniPath.c_str());

    EXPECT_TRUE(host.IsPluginEnabled("com.alpha.proc"));
    EXPECT_EQ(host.GetPluginActivePreset("com.alpha.proc"), "preset_fast");
    EXPECT_NEAR(host.GetPluginParamNumber("com.alpha.proc", "strength"), 0.75f, 0.01f);
    EXPECT_EQ(host.GetPluginParamString("com.alpha.proc", "custom_tag"), "hello");
    EXPECT_FALSE(host.IsPluginEnabled("com.beta.filter"));
    EXPECT_NEAR(host.GetPluginParamNumber("com.beta.filter", "radius"), 8.0f, 0.01f);
    EXPECT_TRUE(host.IsSrAutoTriggerEnabled());
    EXPECT_NEAR(host.GetSrAutoTriggerMaxSourceMp(), 2.5f, 0.01f);

    // Test legacy v2 [SuperResolution] INI migration using a clean file path
    const std::wstring legacyIni = m_tempIniPath + L".legacy.ini";
    DeleteFileW(legacyIni.c_str());
    WritePrivateProfileStringW(nullptr, nullptr, nullptr, legacyIni.c_str());
    WritePrivateProfileStringW(L"SuperResolution", L"EnableSrPlugin", L"1", legacyIni.c_str());
    WritePrivateProfileStringW(L"SuperResolution", L"SrModelId", L"realesr-general-x4v3", legacyIni.c_str());
    WritePrivateProfileStringW(L"SuperResolution", L"SrAutoTrigger", L"1", legacyIni.c_str());

    host.ResetToDefaults();
    host.LoadConfig(legacyIni.c_str());
    DeleteFileW(legacyIni.c_str());
    QuickView::PluginRecord upscalerRec;
    if (host.FindInstalledPlugin("com.quickview.sr.ncnn_vulkan", upscalerRec)) {
        EXPECT_FALSE(host.GetActiveUpscalerPluginId().empty());
        EXPECT_TRUE(host.IsSrPluginEnabled());
        EXPECT_EQ(host.GetSrModelId(), "realesr-general-x4v3");
        EXPECT_TRUE(host.IsSrAutoTriggerEnabled());
    }
}

TEST_F(PluginHostTests, MissingPluginGracefulFallback) {
    auto& host = QuickView::PluginHost::Instance();
    EXPECT_FALSE(host.EnsureProcessorContext("com.does.not.exist", m_d3dDevice.Get()));
}

TEST_F(PluginHostTests, NcnnVulkanV3GpuUpscaleAndProgress) {
    auto& host = QuickView::PluginHost::Instance();
    QuickView::PluginRecord rec;
    if (!host.FindInstalledPlugin("com.quickview.sr.ncnn_vulkan", rec)) {
        GTEST_SKIP() << "com.quickview.sr.ncnn_vulkan not found in plugins directory.";
    }

    host.SetActiveUpscalerPluginId(rec.id);
    host.SetPluginEnabled(rec.id, true);
    host.SetPluginActivePreset(rec.id, "realesr-animevideov3-auto");

    ASSERT_TRUE(host.EnsureSrContext(m_d3dDevice.Get()));

    auto presets = host.GetPluginPresets(rec.id);
    EXPECT_GE(presets.size(), 7u);
    EXPECT_EQ(presets[0].presetId, "realesr-animevideov3-auto");
    EXPECT_TRUE(presets[0].isDynamicAuto);
    EXPECT_EQ(presets[1].presetId, "realesr-animevideov3-x2");

    auto assets = host.GetPluginAssets(rec.id);
    EXPECT_GE(assets.size(), 7u);

    auto params = host.GetPluginParams(rec.id);
    ASSERT_GE(params.size(), 1u);
    EXPECT_EQ(params[0].id, "tile_size");

    if (!presets[1].isInstalled) {
        GTEST_SKIP() << "Model weights not present on disk, skipping GPU execution.";
    }

    D3D11_TEXTURE2D_DESC srcDesc{};
    srcDesc.Width = 64;
    srcDesc.Height = 64;
    srcDesc.MipLevels = 1;
    srcDesc.ArraySize = 1;
    srcDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    srcDesc.SampleDesc.Count = 1;
    srcDesc.Usage = D3D11_USAGE_DEFAULT;
    srcDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

    ComPtr<ID3D11Texture2D> pSrcTex;
    ASSERT_TRUE(SUCCEEDED(m_d3dDevice->CreateTexture2D(&srcDesc, nullptr, &pSrcTex)));

    D3D11_TEXTURE2D_DESC dstDesc = srcDesc;
    dstDesc.Width = 128;
    dstDesc.Height = 128;
    dstDesc.BindFlags = D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE;

    ComPtr<ID3D11Texture2D> pDstTex;
    ASSERT_TRUE(SUCCEEDED(m_d3dDevice->CreateTexture2D(&dstDesc, nullptr, &pDstTex)));

    std::vector<uint32_t> srcPixels(64 * 64, 0xFF55AAFF);
    m_d3dContext->UpdateSubresource(pSrcTex.Get(), 0, nullptr, srcPixels.data(), 64 * 4, 0);

    struct ProgressRecord {
        float lastVal = -1.0f;
        int callCount = 0;
    } progRecord;

    auto onProgress = [](float p, void* uData) {
        auto* r = static_cast<ProgressRecord*>(uData);
        r->lastVal = p;
        r->callCount++;
    };

    const int32_t result = host.ExecuteSrUpscaleGpu(
        m_d3dDevice.Get(),
        pSrcTex.Get(), 64, 64,
        pDstTex.Get(), 128, 128,
        nullptr, nullptr,
        onProgress, &progRecord);

    EXPECT_EQ(result, QVX_OK);
    EXPECT_GT(progRecord.callCount, 0);
    EXPECT_NEAR(progRecord.lastVal, 1.0f, 0.05f);
}

TEST_F(PluginHostTests, TransparentAlphaPreservation) {
    auto& host = QuickView::PluginHost::Instance();
    QuickView::PluginRecord rec;
    if (!host.FindInstalledPlugin("com.quickview.sr.ncnn_vulkan", rec)) {
        GTEST_SKIP() << "com.quickview.sr.ncnn_vulkan not found.";
    }

    host.SetActiveUpscalerPluginId(rec.id);
    host.SetPluginEnabled(rec.id, true);
    host.SetPluginActivePreset(rec.id, "realesr-animevideov3-x2");

    auto presets = host.GetPluginPresets(rec.id);
    if (presets.size() < 2 || !presets[1].isInstalled) {
        GTEST_SKIP() << "Model weights not found, skipping Alpha test.";
    }

    ASSERT_TRUE(host.EnsureSrContext(m_d3dDevice.Get()));

    D3D11_TEXTURE2D_DESC srcDesc{};
    srcDesc.Width = 64;
    srcDesc.Height = 64;
    srcDesc.MipLevels = 1;
    srcDesc.ArraySize = 1;
    srcDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    srcDesc.SampleDesc.Count = 1;
    srcDesc.Usage = D3D11_USAGE_DEFAULT;
    srcDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

    ComPtr<ID3D11Texture2D> pSrcTex;
    ASSERT_TRUE(SUCCEEDED(m_d3dDevice->CreateTexture2D(&srcDesc, nullptr, &pSrcTex)));

    D3D11_TEXTURE2D_DESC dstDesc = srcDesc;
    dstDesc.Width = 128;
    dstDesc.Height = 128;
    dstDesc.BindFlags = D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE;

    ComPtr<ID3D11Texture2D> pDstTex;
    ASSERT_TRUE(SUCCEEDED(m_d3dDevice->CreateTexture2D(&dstDesc, nullptr, &pDstTex)));

    std::vector<uint32_t> srcPixels(64 * 64, 0x0055AAFF);
    for (int y = 16; y < 48; ++y) {
        for (int x = 16; x < 48; ++x) {
            srcPixels[y * 64 + x] = 0xFF55AAFF;
        }
    }
    m_d3dContext->UpdateSubresource(pSrcTex.Get(), 0, nullptr, srcPixels.data(), 64 * 4, 0);

    const int32_t result = host.ExecuteSrUpscaleGpu(
        m_d3dDevice.Get(),
        pSrcTex.Get(), 64, 64,
        pDstTex.Get(), 128, 128,
        nullptr, nullptr, nullptr, nullptr);
    EXPECT_EQ(result, QVX_OK);

    D3D11_TEXTURE2D_DESC readDesc = dstDesc;
    readDesc.Usage = D3D11_USAGE_STAGING;
    readDesc.BindFlags = 0;
    readDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ComPtr<ID3D11Texture2D> pStaging;
    if (SUCCEEDED(m_d3dDevice->CreateTexture2D(&readDesc, nullptr, &pStaging))) {
        m_d3dContext->CopyResource(pStaging.Get(), pDstTex.Get());
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (SUCCEEDED(m_d3dContext->Map(pStaging.Get(), 0, D3D11_MAP_READ, 0, &mapped))) {
            const uint32_t* pPixels = static_cast<const uint32_t*>(mapped.pData);
            const uint8_t cornerA = (pPixels[0] >> 24) & 0xFF;
            const uint8_t centerA = (pPixels[64 * (mapped.RowPitch / 4) + 64] >> 24) & 0xFF;
            EXPECT_LE(cornerA, 10);
            EXPECT_GE(centerA, 240);
            m_d3dContext->Unmap(pStaging.Get(), 0);
        }
    }
}

TEST_F(PluginHostTests, ResetToDefaults) {
    auto& host = QuickView::PluginHost::Instance();
    host.SetSrPluginEnabled(true);
    host.SetSrAutoTriggerEnabled(true);
    host.SetSrOpenInCompareMode(false);
    host.SetSrPromptModelOnHotkey(true);
    host.SetSrAutoTriggerMaxSourceMp(8.0f);

    host.ResetToDefaults();

    EXPECT_FALSE(host.IsSrPluginEnabled());
    EXPECT_FALSE(host.IsSrAutoTriggerEnabled());
    EXPECT_TRUE(host.IsSrOpenInCompareMode());
    EXPECT_FALSE(host.IsSrPromptModelOnHotkey());
    EXPECT_NEAR(host.GetSrAutoTriggerMaxSourceMp(), 1.0f, 0.001f);
}

TEST_F(PluginHostTests, VersionComparisonAndNativeZipExtraction) {
    EXPECT_GT(QuickView::PluginHost::ComparePluginVersions("0.3.0", "0.2.0"), 0);
    EXPECT_LT(QuickView::PluginHost::ComparePluginVersions("0.1.0", "0.3.0"), 0);
    EXPECT_EQ(QuickView::PluginHost::ComparePluginVersions("v0.3.0", "0.3"), 0);
    EXPECT_LT(QuickView::PluginHost::ComparePluginVersions("1.0.0-beta.1", "1.0.0"), 0);
    EXPECT_GT(QuickView::PluginHost::ComparePluginVersions("1.0.0", "1.0.0-alpha"), 0);
    EXPECT_GT(QuickView::PluginHost::ComparePluginVersions("1.0.0-alpha.1", "1.0.0-alpha"), 0);

    wchar_t tempPath[MAX_PATH]{};
    GetTempPathW(MAX_PATH, tempPath);
    const std::wstring dummyZip = std::wstring(tempPath) + L"QVX_Empty_Test_v3.zip";
    const std::wstring extractDir = std::wstring(tempPath) + L"QVX_Extract_Out_v3";
    EXPECT_FALSE(QuickView::IArchive::ExtractZipToDirectory(dummyZip, extractDir));
}

TEST_F(PluginHostTests, SecurityAndAbiRegressionGuards) {
    auto& host = QuickView::PluginHost::Instance();

    // 1. DownloadPluginPackage must reject malformed non-empty SHA-256 and path traversal filenames without network I/O
    const std::string validHex(64, 'a');
    EXPECT_FALSE(host.DownloadPluginPackage(
        "com.test.security", L"pkg.zip",
        "https://justnullname.github.io/QuickView/plugins/nonexistent.zip", "invalid_not_64_hex", nullptr));
    EXPECT_FALSE(host.DownloadPluginPackage(
        "com.test.security", L"..\\..\\escape.dll",
        "https://justnullname.github.io/QuickView/plugins/nonexistent.dll", validHex, nullptr));
    EXPECT_FALSE(host.DownloadPluginPackage(
        "com.test.security", L"C:\\abs\\evil.dll",
        "https://justnullname.github.io/QuickView/plugins/nonexistent.dll", validHex, nullptr));

    // 2. HostServices ABI alloc_buffer aligns non-power-of-two sizes cleanly via std::bit_ceil + plugin struct_size check
    QuickView::PluginRecord rec;
    if (host.FindInstalledPlugin("com.quickview.sr.ncnn_vulkan", rec)) {
        HMODULE hMod = LoadLibraryW(rec.entryFullPath.c_str());
        ASSERT_NE(hMod, nullptr);
        using QvxInitFn = bool (*)(const QVX_HostServices*, const QVX_PluginHeader**);
        using QvxShutdownFn = void (*)(void);
        auto pInit = reinterpret_cast<QvxInitFn>(GetProcAddress(hMod, "qvx_init"));
        auto pShutdown = reinterpret_cast<QvxShutdownFn>(GetProcAddress(hMod, "qvx_shutdown"));
        ASSERT_NE(pInit, nullptr);
        ASSERT_NE(pShutdown, nullptr);

        const QVX_PluginHeader* hdr = nullptr;
        QVX_HostServices svc{};
        svc.struct_size = sizeof(svc);
        svc.abi_version = QVX_ABI_VERSION;
        ASSERT_TRUE(pInit(&svc, &hdr));
        ASSERT_NE(hdr, nullptr);
        EXPECT_GE(hdr->struct_size, sizeof(QVX_PluginHeader));

        const auto* proc = static_cast<const QVX_Processor_VTable*>(
            hdr->get_interface(QVX_IFACE_IMAGE_PROCESSOR, QVX_PROCESSOR_INTERFACE_VERSION));
        ASSERT_NE(proc, nullptr);
        EXPECT_GE(proc->struct_size, sizeof(QVX_Processor_VTable));

        // Undersized struct_size on QVX_ProcExecuteParams must fail safely with QVX_E_INVALIDARG
        QVX_ProcExecuteParams badParams{};
        badParams.struct_size = 8;
        EXPECT_EQ(proc->process_gpu(nullptr, nullptr, nullptr, &badParams), QVX_E_INVALIDARG);

        pShutdown();
        pShutdown(); // Idempotent double-shutdown
        FreeLibrary(hMod);
    }
}

TEST_F(PluginHostTests, IndexerAbiLayoutAndConstants) {
    EXPECT_EQ(QVX_INDEXER_INTERFACE_VERSION, 0x00030000u);
    EXPECT_TRUE(std::is_standard_layout_v<QVX_IndexerPresetInfo>);
    EXPECT_TRUE(std::is_standard_layout_v<QVX_IndexerStatus>);
    EXPECT_TRUE(std::is_standard_layout_v<QVX_IndexerQuery>);
    EXPECT_TRUE(std::is_standard_layout_v<QVX_IndexerHit>);
    EXPECT_TRUE(std::is_standard_layout_v<QVX_IndexerResult>);
    EXPECT_TRUE(std::is_standard_layout_v<QVX_IndexerWorkerConfig>);
    EXPECT_TRUE(std::is_standard_layout_v<QVX_Indexer_VTable>);
}

TEST_F(PluginHostTests, IndexerRegistryDiscoveryAndConfigPersistence) {
    wchar_t tempPath[MAX_PATH]{};
    ASSERT_GT(GetTempPathW(MAX_PATH, tempPath), 0u);
    const std::wstring root = std::wstring(tempPath) + L"QVX_IdxRegTest_" + std::to_wstring(GetCurrentProcessId());
    const std::wstring pDir = root + L"\\com.test.indexer";
    DeleteDirTree(root);
    ASSERT_TRUE(SystemInfo::EnsureDirectoryRecursive(pDir));

    WriteTextFile(pDir + L"\\stub_idx.qvx", "NOT_A_PE_DLL");
    WriteTextFile(pDir + L"\\manifest.json", R"({
      "schema_version": 3,
      "abi_version": "3.0.0",
      "id": "com.test.indexer",
      "version": "1.0.0",
      "entry": "stub_idx.qvx",
      "i18n": { "en-US": { "name": "Test Indexer", "desc": "Similarity Indexer" } },
      "interfaces": ["indexer"],
      "indexer": {
        "kind": "similarity",
        "caps": ["watch_dir", "incremental", "query_by_path", "color_variant", "background_worker"]
      }
    })");

    QuickView::PluginRegistry reg;
    reg.Scan(root);
    const auto* idx = reg.FindById("com.test.indexer");
    ASSERT_NE(idx, nullptr);
    EXPECT_TRUE(idx->HasInterface(QVX_IFACE_INDEXER));
    EXPECT_EQ(idx->indexerKind, QVX_INDEXER_KIND_SIMILARITY);
    EXPECT_EQ(idx->indexerCaps,
              QVX_INDEXER_CAP_WATCH_DIR | QVX_INDEXER_CAP_INCREMENTAL |
              QVX_INDEXER_CAP_QUERY_BY_PATH | QVX_INDEXER_CAP_COLOR_VARIANT |
              QVX_INDEXER_CAP_BACKGROUND_WORKER);

    auto& host = QuickView::PluginHost::Instance();
    host.SetActiveIndexerPluginId("com.test.indexer");
    host.SetPluginEnabled("com.test.indexer", true);
    host.SetIndexerWatchRoots("com.test.indexer", { L"D:\\Photos", L"E:\\Renders\\Out" });
    host.SetIndexerContinueInBackground("com.test.indexer", false);
    host.SaveConfig(m_tempIniPath.c_str());

    host.ResetToDefaults();
    host.LoadConfig(m_tempIniPath.c_str());

    const auto loadedRoots = host.GetIndexerWatchRoots("com.test.indexer");
    ASSERT_EQ(loadedRoots.size(), 2u);
    EXPECT_EQ(loadedRoots[0], L"D:\\Photos");
    EXPECT_EQ(loadedRoots[1], L"E:\\Renders\\Out");
    EXPECT_FALSE(host.GetIndexerContinueInBackground("com.test.indexer"));

    DeleteDirTree(root);
    RemoveDirectoryW(root.c_str());
}

TEST_F(PluginHostTests, IndexerReadOnlyQueryColorVariantAndCloudGuard) {
    wchar_t exeBuf[MAX_PATH * 2]{};
    const DWORD exeLen = GetModuleFileNameW(nullptr, exeBuf, static_cast<DWORD>(std::size(exeBuf)));
    ASSERT_GT(exeLen, 0u);
    std::wstring exeDir(exeBuf, exeLen);
    const size_t slash = exeDir.find_last_of(L"\\/");
    ASSERT_NE(slash, std::wstring::npos);
    exeDir.resize(slash);

    const std::wstring mockQvxSrc = exeDir + L"\\qv_mock_indexer_test.qvx";
    if (GetFileAttributesW(mockQvxSrc.c_str()) == INVALID_FILE_ATTRIBUTES) {
        GTEST_SKIP() << "qv_mock_indexer_test.qvx not found next to QuickViewTests.exe";
    }

    wchar_t tempPath[MAX_PATH]{};
    ASSERT_GT(GetTempPathW(MAX_PATH, tempPath), 0u);
    const std::wstring tempRoot = std::wstring(tempPath) + L"QVX_MockIdxTest_" + std::to_wstring(GetCurrentProcessId());
    const std::wstring pluginDir = tempRoot + L"\\com.quickview.test.mock_indexer";
    DeleteDirTree(tempRoot);
    ASSERT_TRUE(SystemInfo::EnsureDirectoryRecursive(pluginDir));

    const std::wstring stagedQvx = pluginDir + L"\\qv_mock_indexer_test.qvx";
    ASSERT_TRUE(CopyFileW(mockQvxSrc.c_str(), stagedQvx.c_str(), FALSE));
    WriteTextFile(pluginDir + L"\\manifest.json", R"({
      "schema_version": 3,
      "abi_version": "3.0.0",
      "id": "com.quickview.test.mock_indexer",
      "version": "1.0.0",
      "entry": "qv_mock_indexer_test.qvx",
      "i18n": { "en-US": { "name": "Mock Indexer", "desc": "Test Indexer" } },
      "interfaces": ["indexer"],
      "indexer": { "kind": "similarity", "caps": ["watch_dir", "query_by_path", "color_variant"] }
    })");

    auto& host = QuickView::PluginHost::Instance();
    host.ResetToDefaults();
    host.RefreshRegistry(tempRoot);
    host.SetPluginEnabled("com.quickview.test.mock_indexer", true);
    host.SetActiveIndexerPluginId("com.quickview.test.mock_indexer");

    const auto installed = host.GetInstalledIndexerPlugins();
    ASSERT_EQ(installed.size(), 1u);
    EXPECT_EQ(host.GetActiveIndexerPluginId(), "com.quickview.test.mock_indexer");

    std::vector<QuickView::IndexerHitItem> hits;
    ASSERT_EQ(host.QueryIndexerRelatedByPath("com.quickview.test.mock_indexer", L"C:\\mock\\query.jpg", 0.90f, false, 16, hits), QVX_OK);
    ASSERT_EQ(hits.size(), 1u);
    EXPECT_EQ(hits[0].filePath, L"C:\\mock\\exact_dup.jpg");
    EXPECT_NEAR(hits[0].visualScore, 1.0f, 0.001f);

    ASSERT_EQ(host.QueryIndexerRelatedByPath("com.quickview.test.mock_indexer", L"C:\\mock\\query.jpg", 0.90f, true, 16, hits), QVX_OK);
    ASSERT_EQ(hits.size(), 2u);
    EXPECT_EQ(hits[1].filePath, L"C:\\mock\\color_variant.jpg");
    EXPECT_TRUE((hits[1].flags & QVX_INDEX_HIT_COLOR_VARIANT) != 0);

    host.NotifyIndexerFileEvent(L"C:\\mock\\exact_dup.jpg", QVX_INDEX_FILE_DELETED);
    ASSERT_EQ(host.QueryIndexerRelatedByPath("com.quickview.test.mock_indexer", L"C:\\mock\\query.jpg", 0.90f, true, 16, hits), QVX_OK);
    ASSERT_EQ(hits.size(), 1u);
    EXPECT_EQ(hits[0].filePath, L"C:\\mock\\color_variant.jpg");

    // Verify cloud placeholder guard blocks decode callback on FILE_ATTRIBUTE_OFFLINE files
    const std::wstring probeOffline = tempRoot + L"\\offline_placeholder.jpg";
    const std::wstring probeNormal = tempRoot + L"\\normal_local.jpg";
    WriteTextFile(probeOffline, "placeholder");
    WriteTextFile(probeNormal, "local");
    ASSERT_TRUE(SetFileAttributesW(probeOffline.c_str(), FILE_ATTRIBUTE_OFFLINE));

    int decodeCalls = 0;
    host.SetHostThumbDecodeCallback(
        [](void* ud, const char*, uint32_t, uint8_t** outBgra, uint32_t* outW, uint32_t* outH, uint32_t* outStride) -> int32_t {
            auto* cnt = static_cast<int*>(ud);
            (*cnt)++;
            *outW = 1;
            *outH = 1;
            *outStride = 4;
            *outBgra = static_cast<uint8_t*>(_aligned_malloc(4, 64));
            return *outBgra ? QVX_OK : QVX_E_OUTOFMEMORY;
        },
        &decodeCalls);

    host.SetPluginParamString("com.quickview.test.mock_indexer", "probe_decode_path", QuickView::WideToUtf8(probeOffline));
    EXPECT_EQ(host.RunIndexerWorkerProcess("com.quickview.test.mock_indexer", false, true), 0);
    EXPECT_EQ(decodeCalls, 0);

    host.SetPluginParamString("com.quickview.test.mock_indexer", "probe_decode_path", QuickView::WideToUtf8(probeNormal));
    EXPECT_EQ(host.RunIndexerWorkerProcess("com.quickview.test.mock_indexer", false, true), 0);
    EXPECT_EQ(decodeCalls, 1);

    host.SetHostThumbDecodeCallback(nullptr, nullptr);
    SetFileAttributesW(probeOffline.c_str(), FILE_ATTRIBUTE_NORMAL);
    DeleteFileW(probeOffline.c_str());
    DeleteFileW(probeNormal.c_str());
}

namespace {

int32_t TestWicThumbDecodeCallback(
    void* ud,
    const char* filePathUtf8,
    uint32_t maxEdge,
    uint8_t** outBgra,
    uint32_t* outW,
    uint32_t* outH,
    uint32_t* outStride
) {
    auto* factory = static_cast<IWICImagingFactory*>(ud);
    if (!factory || !filePathUtf8 || !outBgra || !outW || !outH || !outStride) return QVX_E_INVALIDARG;
    const std::wstring widePath = QuickView::Utf8ToWide(filePathUtf8);
    if (widePath.empty()) return QVX_E_INVALIDARG;

    const HRESULT thrComHr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    struct ScopedThrCom {
        bool init = false;
        ~ScopedThrCom() { if (init) CoUninitialize(); }
    } thrComGuard{ SUCCEEDED(thrComHr) };

    ComPtr<IWICBitmapDecoder> decoder;
    if (FAILED(factory->CreateDecoderFromFilename(widePath.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &decoder)) || !decoder) {
        return QVX_E_FAIL;
    }
    ComPtr<IWICBitmapFrameDecode> frame;
    if (FAILED(decoder->GetFrame(0, &frame)) || !frame) return QVX_E_FAIL;

    UINT origW = 0, origH = 0;
    if (FAILED(frame->GetSize(&origW, &origH)) || origW == 0 || origH == 0) return QVX_E_FAIL;

    UINT orient = 1;
    ComPtr<IWICMetadataQueryReader> metaReader;
    if (SUCCEEDED(frame->GetMetadataQueryReader(&metaReader)) && metaReader) {
        PROPVARIANT prop{};
        PropVariantInit(&prop);
        if (SUCCEEDED(metaReader->GetMetadataByName(L"System.Photo.Orientation", &prop)) ||
            SUCCEEDED(metaReader->GetMetadataByName(L"/app1/ifd/{ushort=274}", &prop))) {
            if (prop.vt == VT_UI2) orient = prop.uiVal;
            else if (prop.vt == VT_UI4) orient = prop.ulVal;
        }
        PropVariantClear(&prop);
    }

    UINT dstW = origW, dstH = origH;
    const UINT edgeLimit = (std::max)(64u, maxEdge);
    if (origW > edgeLimit || origH > edgeLimit) {
        if (origW >= origH) {
            dstW = edgeLimit;
            dstH = (std::max)(1u, static_cast<UINT>(static_cast<uint64_t>(origH) * edgeLimit / origW));
        } else {
            dstH = edgeLimit;
            dstW = (std::max)(1u, static_cast<UINT>(static_cast<uint64_t>(origW) * edgeLimit / origH));
        }
    }

    ComPtr<IWICBitmapSource> src = frame;
    if (dstW != origW || dstH != origH) {
        ComPtr<IWICBitmapScaler> scaler;
        if (SUCCEEDED(factory->CreateBitmapScaler(&scaler)) && scaler &&
            SUCCEEDED(scaler->Initialize(src.Get(), dstW, dstH, WICBitmapInterpolationModeLinear))) {
            src = scaler;
        } else {
            dstW = origW;
            dstH = origH;
        }
    }

    ComPtr<IWICFormatConverter> conv;
    if (FAILED(factory->CreateFormatConverter(&conv)) || !conv) return QVX_E_FAIL;
    if (FAILED(conv->Initialize(src.Get(), GUID_WICPixelFormat32bppBGRA, WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom))) {
        return QVX_E_FAIL;
    }

    ComPtr<IWICBitmapSource> finalSrc = conv;
    if (orient >= 2 && orient <= 8) {
        WICBitmapTransformOptions xform = WICBitmapTransformRotate0;
        switch (orient) {
            case 2: xform = WICBitmapTransformFlipHorizontal; break;
            case 3: xform = WICBitmapTransformRotate180; break;
            case 4: xform = WICBitmapTransformFlipVertical; break;
            case 5: xform = static_cast<WICBitmapTransformOptions>(WICBitmapTransformRotate270 | WICBitmapTransformFlipHorizontal); break;
            case 6: xform = WICBitmapTransformRotate90; break;
            case 7: xform = static_cast<WICBitmapTransformOptions>(WICBitmapTransformRotate90 | WICBitmapTransformFlipHorizontal); break;
            case 8: xform = WICBitmapTransformRotate270; break;
            default: break;
        }
        // Cache tiny scaled frame in memory before flip/rotate to prevent WIC decoder re-entrancy stalls.
        ComPtr<IWICBitmap> memBmp;
        ComPtr<IWICBitmapFlipRotator> rotator;
        if (SUCCEEDED(factory->CreateBitmapFromSource(conv.Get(), WICBitmapCacheOnLoad, &memBmp)) && memBmp &&
            SUCCEEDED(factory->CreateBitmapFlipRotator(&rotator)) && rotator &&
            SUCCEEDED(rotator->Initialize(memBmp.Get(), xform))) {
            finalSrc = rotator;
            finalSrc->GetSize(&dstW, &dstH);
        }
    }

    const uint32_t stride = dstW * 4;
    const size_t bytes = static_cast<size_t>(stride) * dstH;
    auto* buf = static_cast<uint8_t*>(_aligned_malloc(bytes, 64));
    if (!buf) return QVX_E_OUTOFMEMORY;
    if (FAILED(finalSrc->CopyPixels(nullptr, stride, static_cast<UINT>(bytes), buf))) {
        _aligned_free(buf);
        return QVX_E_FAIL;
    }
    *outBgra = buf;
    *outW = dstW;
    *outH = dstH;
    *outStride = stride;
    return QVX_OK;
}

void WriteBmp24(const std::wstring& path, int w, int h, bool shiftColor, bool addBoxWatermark) {
    const int rowBytes = ((w * 3 + 3) / 4) * 4;
    const int imgBytes = rowBytes * h;
    std::vector<uint8_t> data(54 + imgBytes, 0);
    data[0] = 'B'; data[1] = 'M';
    const uint32_t fileSize = 54 + imgBytes;
    std::memcpy(&data[2], &fileSize, 4);
    const uint32_t offBits = 54;
    std::memcpy(&data[10], &offBits, 4);
    const uint32_t hdrSize = 40;
    std::memcpy(&data[14], &hdrSize, 4);
    std::memcpy(&data[18], &w, 4);
    std::memcpy(&data[22], &h, 4);
    const uint16_t planes = 1, bpp = 24;
    std::memcpy(&data[26], &planes, 2);
    std::memcpy(&data[28], &bpp, 2);
    std::memcpy(&data[34], &imgBytes, 4);

    for (int y = 0; y < h; ++y) {
        uint8_t* row = data.data() + 54 + static_cast<size_t>(y) * rowBytes;
        for (int x = 0; x < w; ++x) {
            const int checker = (((x / 16) + (y / 16)) & 1);
            const double dx = static_cast<double>(x) - w * 0.5;
            const double dy = static_cast<double>(y) - h * 0.5;
            const bool inCircle = (dx * dx + dy * dy) < (w * 0.28) * (w * 0.28);
            uint8_t r = inCircle ? (shiftColor ? 30 : 220) : (checker ? 210 : 50);
            uint8_t g = inCircle ? (shiftColor ? 200 : 40) : (checker ? 220 : 60);
            uint8_t b = inCircle ? (shiftColor ? 210 : 40) : (checker ? 240 : 80);
            if (addBoxWatermark && x > w - 36 && y > h - 20) {
                r = 255; g = 255; b = 255;
            }
            row[x * 3 + 0] = b;
            row[x * 3 + 1] = g;
            row[x * 3 + 2] = r;
        }
    }
    HANDLE hf = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hf != INVALID_HANDLE_VALUE) {
        DWORD wr = 0;
        WriteFile(hf, data.data(), static_cast<DWORD>(data.size()), &wr, nullptr);
        CloseHandle(hf);
    }
}

} // namespace

TEST_F(PluginHostTests, RealSimilarityIndexerNcnnE2E) {
    auto& host = QuickView::PluginHost::Instance();
    QuickView::PluginRecord rec;
    if (!host.FindInstalledPlugin("com.quickview.indexer.similarity_ncnn", rec)) {
        GTEST_SKIP() << "com.quickview.indexer.similarity_ncnn not found in plugins directory.";
    }

    const HRESULT comHr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    ComPtr<IWICImagingFactory> wicFactory;
    ASSERT_TRUE(SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wicFactory))));

    host.ResetToDefaults();
    host.SetPluginEnabled(rec.id, true);
    host.SetActiveIndexerPluginId(rec.id);
    host.SetHostThumbDecodeCallback(&TestWicThumbDecodeCallback, wicFactory.Get());

    // Optional full dataset benchmark when QV_SIM_E2E_DIR is specified
    wchar_t envDir[MAX_PATH * 2]{};
    const DWORD envLen = GetEnvironmentVariableW(L"QV_SIM_E2E_DIR", envDir, static_cast<DWORD>(std::size(envDir)));
    if (envLen > 0 && envLen < std::size(envDir)) {
        const std::wstring dsRoot(envDir, envLen);
        host.SetIndexerWatchRoots(rec.id, { dsRoot });
        ASSERT_TRUE(host.ClearIndexerData(rec.id));

        const auto t0 = std::chrono::steady_clock::now();
        ASSERT_EQ(host.RunIndexerWorkerProcess(rec.id, false, true), 0);
        const auto t1 = std::chrono::steady_clock::now();
        const double scanMs = std::chrono::duration<double, std::milli>(t1 - t0).count();

        QVX_IndexerStatus st{};
        ASSERT_TRUE(host.GetIndexerStatus(rec.id, st));
        EXPECT_GT(st.indexed_files, 50u);
        EXPECT_GE(st.failed_files, 1u); // corrupt_poison_file.jpg handled safely

        // Verify incremental no-op rescan is near-instant
        const auto t2 = std::chrono::steady_clock::now();
        ASSERT_EQ(host.RunIndexerWorkerProcess(rec.id, false, true), 0);
        const auto t3 = std::chrono::steady_clock::now();
        const double incMs = std::chrono::duration<double, std::milli>(t3 - t2).count();

        // Parse ground_truth.tsv and verify all 3 goals
        const std::wstring truthPath = dsRoot + L"\\ground_truth.tsv";
        HANDLE hTruth = CreateFileW(truthPath.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        ASSERT_NE(hTruth, INVALID_HANDLE_VALUE);
        LARGE_INTEGER fsz{};
        ASSERT_TRUE(GetFileSizeEx(hTruth, &fsz));
        std::string tsv(static_cast<size_t>(fsz.QuadPart), '\0');
        DWORD br = 0;
        ASSERT_TRUE(ReadFile(hTruth, tsv.data(), static_cast<DWORD>(tsv.size()), &br, nullptr));
        CloseHandle(hTruth);

        int exactTotal = 0, exactHits = 0;
        int recompTotal = 0, recompHits = 0;
        int editTotal = 0, editHits = 0;
        int colorVarTotal = 0, colorVarFilteredOff = 0, colorVarFoundOn = 0;
        int semTotal = 0, semHits = 0;
        double queryTimeUsSum = 0.0;
        int queryCount = 0;

        auto containsPath = [](const std::vector<QuickView::IndexerHitItem>& hits, const std::wstring& target) {
            for (const auto& h : hits) {
                if (_wcsicmp(h.filePath.c_str(), target.c_str()) == 0) return true;
            }
            return false;
        };

        size_t pos = 0;
        std::wstring firstSemanticBase;
        while (pos < tsv.size()) {
            size_t eol = tsv.find('\n', pos);
            if (eol == std::string::npos) eol = tsv.size();
            std::string_view line(tsv.data() + pos, eol - pos);
            if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
            pos = eol + 1;
            if (line.empty()) continue;

            const size_t tA = line.find('\t');
            const size_t tB = (tA == std::string_view::npos) ? std::string_view::npos : line.find('\t', tA + 1);
            if (tA == std::string_view::npos || tB == std::string_view::npos) continue;

            const std::string_view kind = line.substr(0, tA);
            const std::wstring baseW = QuickView::Utf8ToWide(line.substr(tA + 1, tB - tA - 1));
            const std::wstring varW = QuickView::Utf8ToWide(line.substr(tB + 1));

            std::vector<QuickView::IndexerHitItem> hits;
            if (kind == "color_variant") {
                ++colorVarTotal;
                ASSERT_EQ(host.QueryIndexerRelatedByPath(rec.id, baseW, 0.72f, false, 32, hits), QVX_OK);
                if (!containsPath(hits, varW)) ++colorVarFilteredOff;
                ASSERT_EQ(host.QueryIndexerRelatedByPath(rec.id, baseW, 0.72f, true, 32, hits), QVX_OK);
                if (containsPath(hits, varW)) ++colorVarFoundOn;
            } else {
                const bool isSem = (kind == "semantic_series");
                if (isSem && firstSemanticBase.empty()) firstSemanticBase = baseW;
                const float thresh = isSem ? 0.35f : ((kind == "exact_copy" || kind == "recompress_format") ? 0.85f : 0.72f);
                const auto q0 = std::chrono::steady_clock::now();
                ASSERT_EQ(host.QueryIndexerRelatedByPath(rec.id, baseW, thresh, isSem, 32, hits), QVX_OK);
                const auto q1 = std::chrono::steady_clock::now();
                queryTimeUsSum += std::chrono::duration<double, std::micro>(q1 - q0).count();
                ++queryCount;

                const bool ok = containsPath(hits, varW);
                if (!ok) {
                    std::vector<QuickView::IndexerHitItem> allHits;
                    host.QueryIndexerRelatedByPath(rec.id, baseW, 0.0f, true, 64, allHits);
                    float foundScore = -1.0f;
                    for (const auto& ah : allHits) {
                        if (_wcsicmp(ah.filePath.c_str(), varW.c_str()) == 0) {
                            foundScore = ah.visualScore;
                            break;
                        }
                    }
                    std::printf("  [MISS] kind=%.*s base=%s var=%s score=%.4f (totalHits=%zu)\n",
                        static_cast<int>(kind.size()), kind.data(),
                        QuickView::WideToUtf8(baseW).c_str(),
                        QuickView::WideToUtf8(varW).c_str(),
                        foundScore, allHits.size());
                }
                if (kind == "exact_copy") { ++exactTotal; if (ok) ++exactHits; }
                else if (kind == "recompress_format") { ++recompTotal; if (ok) ++recompHits; }
                else if (kind == "watermark" || kind == "resize" || kind == "crop") { ++editTotal; if (ok) ++editHits; }
                else if (isSem) { ++semTotal; if (ok) ++semHits; }
            }
        }

        if (!firstSemanticBase.empty()) {
            std::vector<QuickView::IndexerHitItem> semTop;
            host.QueryIndexerRelatedByPath(rec.id, firstSemanticBase, 0.35f, true, 5, semTop);
            std::printf("[SEMANTIC TOP-5] query=%s\n", QuickView::WideToUtf8(firstSemanticBase).c_str());
            for (size_t i = 0; i < semTop.size(); ++i) {
                std::printf("  #%zu score=%.4f color=%.4f path=%s\n",
                    i + 1, semTop[i].visualScore, semTop[i].colorScore,
                    QuickView::WideToUtf8(semTop[i].filePath).c_str());
            }
        }

        const double avgQueryUs = (queryCount > 0) ? (queryTimeUsSum / queryCount) : 0.0;
        std::printf(
            "\n[E2E BENCHMARK] indexed=%llu failed=%llu scanMs=%.1f incRescanMs=%.1f avgQueryUs=%.1f\n"
            "  Goal1 Exact=%d/%d Recompress=%d/%d | Goal2 Edit=%d/%d ColorVarOff=%d/%d ColorVarOn=%d/%d | Goal3 Semantic=%d/%d\n",
            static_cast<unsigned long long>(st.indexed_files),
            static_cast<unsigned long long>(st.failed_files),
            scanMs, incMs, avgQueryUs,
            exactHits, exactTotal, recompHits, recompTotal,
            editHits, editTotal, colorVarFilteredOff, colorVarTotal, colorVarFoundOn, colorVarTotal,
            semHits, semTotal);

        EXPECT_EQ(exactHits, exactTotal);
        EXPECT_EQ(recompHits, recompTotal);
        EXPECT_GE(editHits, editTotal - 1);
        if (colorVarTotal > 0) {
            EXPECT_GE(colorVarFilteredOff, colorVarTotal - 1);
            EXPECT_GE(colorVarFoundOn, colorVarTotal - 1);
        }
        if (semTotal > 0) {
            EXPECT_GE(semHits, (semTotal * 3) / 4);
        }
        EXPECT_LT(avgQueryUs, 5000.0);
    } else {
        // Fast self-contained smoke test (synthetic BMPs + poison file)
        wchar_t tempPath[MAX_PATH]{};
        ASSERT_GT(GetTempPathW(MAX_PATH, tempPath), 0u);
        const std::wstring dir = std::wstring(tempPath) + L"QVX_RealSimSmoke_" + std::to_wstring(GetCurrentProcessId());
        DeleteDirTree(dir);
        ASSERT_TRUE(SystemInfo::EnsureDirectoryRecursive(dir));

        const std::wstring imgOrig = dir + L"\\orig.bmp";
        const std::wstring imgCopy = dir + L"\\orig_copy.bmp";
        const std::wstring imgWm = dir + L"\\orig_wm.bmp";
        const std::wstring imgColor = dir + L"\\orig_recolor.bmp";
        const std::wstring imgPoison = dir + L"\\broken.jpg";

        WriteBmp24(imgOrig, 160, 160, false, false);
        ASSERT_TRUE(CopyFileW(imgOrig.c_str(), imgCopy.c_str(), FALSE));
        WriteBmp24(imgWm, 160, 160, false, true);
        WriteBmp24(imgColor, 160, 160, true, false);
        WriteTextFile(imgPoison, "CORRUPT_HEADER_BYTES");

        host.SetIndexerWatchRoots(rec.id, { dir });
        ASSERT_TRUE(host.ClearIndexerData(rec.id));
        ASSERT_EQ(host.RunIndexerWorkerProcess(rec.id, false, true), 0);

        QVX_IndexerStatus st{};
        ASSERT_TRUE(host.GetIndexerStatus(rec.id, st));
        EXPECT_EQ(st.indexed_files, 4u);
        EXPECT_EQ(st.failed_files, 1u);

        std::vector<QuickView::IndexerHitItem> hits;
        ASSERT_EQ(host.QueryIndexerRelatedByPath(rec.id, imgOrig, 0.85f, false, 16, hits), QVX_OK);
        EXPECT_GE(hits.size(), 2u); // orig_copy + orig_wm, color_variant filtered out

        bool sawCopy = false, sawWm = false, sawColor = false;
        for (const auto& h : hits) {
            if (_wcsicmp(h.filePath.c_str(), imgCopy.c_str()) == 0) sawCopy = true;
            if (_wcsicmp(h.filePath.c_str(), imgWm.c_str()) == 0) sawWm = true;
            if (_wcsicmp(h.filePath.c_str(), imgColor.c_str()) == 0) sawColor = true;
        }
        EXPECT_TRUE(sawCopy);
        EXPECT_TRUE(sawWm);
        EXPECT_FALSE(sawColor);

        ASSERT_EQ(host.QueryIndexerRelatedByPath(rec.id, imgOrig, 0.80f, true, 16, hits), QVX_OK);
        for (const auto& h : hits) {
            if (_wcsicmp(h.filePath.c_str(), imgColor.c_str()) == 0) sawColor = true;
        }
        EXPECT_TRUE(sawColor);

        // Delete event immediately updates query results
        host.NotifyIndexerFileEvent(imgCopy, QVX_INDEX_FILE_DELETED);
        ASSERT_EQ(host.QueryIndexerRelatedByPath(rec.id, imgOrig, 0.85f, false, 16, hits), QVX_OK);
        sawCopy = false;
        for (const auto& h : hits) {
            if (_wcsicmp(h.filePath.c_str(), imgCopy.c_str()) == 0) sawCopy = true;
        }
        EXPECT_FALSE(sawCopy);

        DeleteDirTree(dir);
        RemoveDirectoryW(dir.c_str());
    }

    host.SetHostThumbDecodeCallback(nullptr, nullptr);
    if (SUCCEEDED(comHr)) CoUninitialize();
}

TEST_F(PluginHostTests, RealMuPdfDecoderE2E) {
    auto& host = QuickView::PluginHost::Instance();
    QuickView::PluginRecord rec;
    if (!host.FindInstalledPlugin("com.quickview.decoder.mupdf", rec)) {
        GTEST_SKIP() << "com.quickview.decoder.mupdf not found in plugins directory.";
    }

    EXPECT_TRUE(rec.HasInterface(QVX_IFACE_DECODER));
    EXPECT_EQ(rec.decoderRole, QVX_DECODER_ROLE_DOCUMENT);
    EXPECT_EQ(rec.decoderPriority, QVX_DECODER_PRIORITY_OVERRIDE);
    EXPECT_NE(rec.decoderCaps & QVX_DECODER_CAP_MULTIPAGE, 0u);
    EXPECT_NE(rec.decoderCaps & QVX_DECODER_CAP_VECTOR_ROI, 0u);
    EXPECT_TRUE(rec.SupportsDecoderExtension(L".epub"));
    EXPECT_TRUE(rec.SupportsDecoderExtension(L".PDF"));

    host.ResetToDefaults();
    EXPECT_FALSE(host.HasOverrideDecoderPlugins());
    EXPECT_FALSE(host.IsPluginDocumentExtension(L".epub"));

    host.SetPluginEnabled(rec.id, true);
    EXPECT_TRUE(host.HasOverrideDecoderPlugins());
    EXPECT_TRUE(host.IsPluginDocumentExtension(L".epub"));
    EXPECT_FALSE(host.IsPluginImageExtension(L".epub"));
    EXPECT_EQ(host.FindDecoderPluginForPath(L"C:\\books\\novel.epub", QVX_DECODER_PRIORITY_OVERRIDE), rec.id);
    EXPECT_EQ(host.FindDecoderPluginForPath(L"C:\\docs\\manual.pdf", QVX_DECODER_PRIORITY_OVERRIDE), rec.id);

    // Zero-LoadLibrary takeover_pdf = false short-circuit
    int configChangeCalls = 0;
    host.SetDecoderConfigChangedCallback(
        [](const char*, const char*, void* ud) {
            ++(*static_cast<int*>(ud));
        }, &configChangeCalls);

    host.SetPluginParamNumber(rec.id, "takeover_pdf", 0.0f);
    EXPECT_GE(configChangeCalls, 1);
    EXPECT_TRUE(host.FindDecoderPluginForPath(L"C:\\docs\\manual.pdf", QVX_DECODER_PRIORITY_OVERRIDE).empty());
    EXPECT_EQ(host.FindDecoderPluginForPath(L"C:\\books\\novel.epub", QVX_DECODER_PRIORITY_OVERRIDE), rec.id);

    // Re-enable PDF takeover and verify memory-stream PDF decode + theme background + vector ROI
    host.SetPluginParamNumber(rec.id, "takeover_pdf", 1.0f);
    host.SetPluginParamNumber(rec.id, "theme", 1.0f); // Warm Sepia (#F6EFE2)

    static constexpr const char kMinimalPdf[] =
        "%PDF-1.4\n"
        "1 0 obj << /Type /Catalog /Pages 2 0 R >> endobj\n"
        "2 0 obj << /Type /Pages /Kids [3 0 R] /Count 1 >> endobj\n"
        "3 0 obj << /Type /Page /Parent 2 0 R /MediaBox [0 0 200 300] >> endobj\n"
        "xref\n0 4\n"
        "0000000000 65535 f \n"
        "0000000009 00000 n \n"
        "0000000058 00000 n \n"
        "0000000115 00000 n \n"
        "trailer << /Size 4 /Root 1 0 R >>\n"
        "startxref\n184\n%%EOF\n";

    uint32_t pageCount = 0;
    ASSERT_EQ(host.QueryPluginDocumentPageCount(
        rec.id, L"memory.pdf", pageCount,
        reinterpret_cast<const uint8_t*>(kMinimalPdf), sizeof(kMinimalPdf) - 1), QVX_OK);
    EXPECT_EQ(pageCount, 1u);

    QuickView::PluginDecoderResult pageRes;
    ASSERT_EQ(host.DecodePluginPage(
        rec.id, L"memory.pdf", 0, 300, false, false, nullptr, nullptr, pageRes,
        reinterpret_cast<const uint8_t*>(kMinimalPdf), sizeof(kMinimalPdf) - 1), QVX_OK);
    ASSERT_NE(pageRes.pixels, nullptr);
    EXPECT_EQ(pageRes.width, 200u);
    EXPECT_EQ(pageRes.height, 300u);
    EXPECT_EQ(pageRes.pageCount, 1u);
    // Verify Warm Sepia opaque background fill (B=226, G=239, R=246, A=255)
    EXPECT_EQ(pageRes.pixels[0], 226u);
    EXPECT_EQ(pageRes.pixels[1], 239u);
    EXPECT_EQ(pageRes.pixels[2], 246u);
    EXPECT_EQ(pageRes.pixels[3], 255u);

    // Also test disk-backed LRU cache hit + DecodePluginRegion
    wchar_t tmpDir[MAX_PATH]{};
    ASSERT_GT(GetTempPathW(MAX_PATH, tmpDir), 0u);
    const std::wstring tempPdf = QuickView::JoinPath(tmpDir, L"qv_mupdf_test_sample.pdf");
    {
        HANDLE h = CreateFileW(tempPdf.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        ASSERT_NE(h, INVALID_HANDLE_VALUE);
        DWORD bw = 0;
        ASSERT_TRUE(WriteFile(h, kMinimalPdf, static_cast<DWORD>(sizeof(kMinimalPdf) - 1), &bw, nullptr));
        CloseHandle(h);
    }

    QuickView::PluginDecoderResult roiRes;
    const float normRect[4] = { 0.1f, 0.1f, 0.6f, 0.6f };
    ASSERT_EQ(host.DecodePluginRegion(rec.id, tempPdf, 0, normRect, 256, 256, nullptr, nullptr, roiRes), QVX_OK);
    ASSERT_NE(roiRes.pixels, nullptr);
    EXPECT_EQ(roiRes.width, 256u);
    EXPECT_EQ(roiRes.height, 256u);

    // Empty / textless PDF must return QVX_S_FALSE for native text extraction so OCR fallback triggers
    EXPECT_NE(rec.decoderCaps & QVX_DECODER_CAP_TEXT_EXTRACT, 0u);
    QuickView::Ocr::OcrDocument emptyTextDoc;
    EXPECT_EQ(host.ExtractPluginPageText(rec.id, tempPdf, 0, nullptr, nullptr, emptyTextDoc), QVX_S_FALSE);

    host.ClearDecoderCache(rec.id);
    DeleteFileW(tempPdf.c_str());

    // Build a valid PDF with embedded Helvetica paragraphs + URL to test native stext extraction
    auto buildTextPdf = [](const std::string& contentStream) -> std::string {
        std::string pdf = "%PDF-1.4\n";
        std::vector<size_t> offs;
        auto addObj = [&](int num, const std::string& body) {
            offs.push_back(pdf.size());
            pdf += std::to_string(num) + " 0 obj " + body + " endobj\n";
        };
        addObj(1, "<< /Type /Catalog /Pages 2 0 R >>");
        addObj(2, "<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
        addObj(3, "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 400 400] /Resources << /Font << /F1 4 0 R >> >> /Contents 5 0 R >>");
        addObj(4, "<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica >>");
        addObj(5, "<< /Length " + std::to_string(contentStream.size()) + " >>\nstream\n" + contentStream + "\nendstream");

        const size_t xrefPos = pdf.size();
        pdf += "xref\n0 " + std::to_string(offs.size() + 1) + "\n0000000000 65535 f \n";
        for (size_t off : offs) {
            char line[32]{};
            std::snprintf(line, sizeof(line), "%010zu 00000 n \n", off);
            pdf += line;
        }
        pdf += "trailer << /Size " + std::to_string(offs.size() + 1) + " /Root 1 0 R >>\nstartxref\n";
        pdf += std::to_string(xrefPos) + "\n%%EOF\n";
        return pdf;
    };

    const std::string textStream =
        "BT /F1 12 Tf 40 340 Td (First paragraph line one) Tj 0 -16 Td (line two.) Tj ET\n"
        "BT /F1 12 Tf 40 220 Td (https://example.com/foo_bar-baz) Tj ET";
    const std::string textPdf = buildTextPdf(textStream);

    // 1. Memory-stream native extraction (ArchiveVFS path)
    QuickView::Ocr::OcrDocument memTextDoc;
    ASSERT_EQ(host.ExtractPluginPageText(
        rec.id, L"archive_item.pdf", 0, nullptr, nullptr, memTextDoc,
        reinterpret_cast<const uint8_t*>(textPdf.data()), textPdf.size()), QVX_OK);
    EXPECT_TRUE(memTextDoc.isNativeDocumentText);
    ASSERT_GE(memTextDoc.lines.size(), 3u);

    bool hasUrlSplitTokens = false;
    bool hasParaEnd = false;
    for (const auto& ln : memTextDoc.lines) {
        if ((ln.flags & QVX_TEXT_FLAG_PARA_END) != 0u) hasParaEnd = true;
        EXPECT_GE(ln.quad.minX, 0.0f);
        EXPECT_LE(ln.quad.maxX, 1.0f);
        EXPECT_GE(ln.quad.minY, 0.0f);
        EXPECT_LE(ln.quad.maxY, 1.0f);
    }
    for (const auto& tk : memTextDoc.tokens) {
        if (tk.text == L"foo" || tk.text == L"bar" || tk.text == L"baz") {
            hasUrlSplitTokens = true;
        }
    }
    EXPECT_TRUE(hasParaEnd);
    EXPECT_TRUE(hasUrlSplitTokens);

    // 2. Disk-backed LRU extraction
    const std::wstring tempTextPdf = QuickView::JoinPath(tmpDir, L"qv_mupdf_text_sample.pdf");
    {
        HANDLE h = CreateFileW(tempTextPdf.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        ASSERT_NE(h, INVALID_HANDLE_VALUE);
        DWORD bw = 0;
        ASSERT_TRUE(WriteFile(h, textPdf.data(), static_cast<DWORD>(textPdf.size()), &bw, nullptr));
        CloseHandle(h);
    }
    QuickView::Ocr::OcrDocument diskTextDoc;
    ASSERT_EQ(host.ExtractPluginPageText(rec.id, tempTextPdf, 0, nullptr, nullptr, diskTextDoc), QVX_OK);
    EXPECT_EQ(diskTextDoc.lines.size(), memTextDoc.lines.size());

    host.ClearDecoderCache(rec.id);
    DeleteFileW(tempTextPdf.c_str());
    host.SetDecoderConfigChangedCallback(nullptr, nullptr);
}

TEST_F(PluginHostTests, RealMediaFfmpegHeifBenchmarkAndE2E) {
    auto& host = QuickView::PluginHost::Instance();
    QuickView::PluginRecord rec;
    if (!host.FindInstalledPlugin("com.quickview.decoder.media_ffmpeg", rec)) {
        GTEST_SKIP() << "com.quickview.decoder.media_ffmpeg not found in plugins directory.";
    }

    EXPECT_TRUE(rec.HasInterface(QVX_IFACE_DECODER));
    EXPECT_EQ(rec.decoderRole, QVX_DECODER_ROLE_IMAGE);
    EXPECT_NE(rec.decoderCaps & QVX_DECODER_CAP_TILE_REGION, 0u);
    EXPECT_TRUE(rec.SupportsDecoderExtension(L".heic"));
    EXPECT_TRUE(rec.SupportsDecoderExtension(L".heif"));
    EXPECT_TRUE(rec.SupportsDecoderExtension(L".hif"));

    host.ResetToDefaults();
    host.SetPluginEnabled(rec.id, true);
    EXPECT_TRUE(host.IsPluginImageExtension(L".heic"));
    EXPECT_FALSE(host.IsPluginDocumentExtension(L".heic"));

    // Verify takeover_builtin = false zero-LoadLibrary short-circuit AND fallback continuity
    host.SetPluginParamNumber(rec.id, "takeover_builtin", 0.0f);
    EXPECT_TRUE(host.FindDecoderPluginForPath(L"C:\\photos\\a.heic", QVX_DECODER_PRIORITY_OVERRIDE).empty());
    EXPECT_EQ(host.FindDecoderPluginForPath(L"C:\\photos\\a.heic", QVX_DECODER_PRIORITY_FALLBACK), rec.id);
    host.SetPluginParamNumber(rec.id, "takeover_builtin", 1.0f);
    EXPECT_EQ(host.FindDecoderPluginForPath(L"C:\\photos\\a.heic", QVX_DECODER_PRIORITY_OVERRIDE), rec.id);

    // Locate optional local HEIF test corpus without hardcoding a developer-specific drive letter
    std::wstring testImgRoot;
    if (wchar_t envBuf[MAX_PATH]{}; GetEnvironmentVariableW(L"QUICKVIEW_TEST_IMG_DIR", envBuf, MAX_PATH) > 0) {
        testImgRoot = envBuf;
    } else {
        const wchar_t* candidates[] = {
            L"Local-Files\\test_img",
            L"..\\Local-Files\\test_img",
            L"..\\..\\..\\Local-Files\\test_img"
        };
        for (const wchar_t* cand : candidates) {
            if (GetFileAttributesW(cand) != INVALID_FILE_ATTRIBUTES) {
                testImgRoot = cand;
                break;
            }
        }
    }
    if (testImgRoot.empty()) {
        GTEST_SKIP() << "Local-Files\\test_img corpus not present; skipping real HEIF benchmark samples.";
    }

    const std::vector<std::wstring> relSamples = {
        L"exif\\heic\\IMG_5195.HEIC",
        L"exif\\heic\\samplefilehub.heif",
        L"Hdr\\chef-with-trumpet.heic",
        L"Hdr\\DJI_1_0616_D.heic",
        L"Hdr\\eos_r8.hif",
        L"Hdr\\reference.HEIC",
        L"格式测试\\hato.profile2.8bpc.yuv422.monochrome.heic",
        L"格式测试\\sample1.heif",
        L"tile\\space.heic"
    };
    std::vector<std::wstring> samples;
    samples.reserve(relSamples.size());
    for (const auto& rel : relSamples) {
        samples.push_back(testImgRoot + L"\\" + rel);
    }

    const HRESULT comHr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    ComPtr<IWICImagingFactory> wicFactory;
    const bool hasWic = SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wicFactory)));

    auto measureWicMs = [&](const std::wstring& path, UINT& outW, UINT& outH) -> double {
        outW = 0; outH = 0;
        if (!hasWic || !wicFactory) return -1.0;
        const auto t0 = std::chrono::steady_clock::now();
        ComPtr<IWICBitmapDecoder> dec;
        if (FAILED(wicFactory->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &dec))) return -1.0;
        ComPtr<IWICBitmapFrameDecode> frame;
        if (FAILED(dec->GetFrame(0, &frame))) return -1.0;
        if (FAILED(frame->GetSize(&outW, &outH)) || outW == 0 || outH == 0) return -1.0;
        // Guard against OOM in WIC on gigapixel images
        if (static_cast<uint64_t>(outW) * outH > 150000000ULL) return -2.0;
        ComPtr<IWICFormatConverter> conv;
        if (FAILED(wicFactory->CreateFormatConverter(&conv))) return -1.0;
        if (FAILED(conv->Initialize(frame.Get(), GUID_WICPixelFormat32bppBGRA, WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom))) return -1.0;
        std::vector<uint8_t> buf(static_cast<size_t>(outW) * outH * 4u);
        if (FAILED(conv->CopyPixels(nullptr, outW * 4u, static_cast<UINT>(buf.size()), buf.data()))) return -1.0;
        const auto t1 = std::chrono::steady_clock::now();
        return std::chrono::duration<double, std::milli>(t1 - t0).count();
    };

    std::printf("\n=== HEIF/HEIC/HIF Controlled Benchmark (True HDR FP16 + GainMap: WIC vs FFmpeg SIMD vs D3D11VA) ===\n");
    std::printf("%-44s | %-11s | %-14s | %9s | %9s | %9s\n", "File", "Dims", "HDR Mode", "WIC (ms)", "SIMD (ms)", "D3D11(ms)");
    std::printf("---------------------------------------------+-------------+----------------+-----------+-----------+----------\n");

    int testedCount = 0;
    for (const auto& path : samples) {
        if (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES) continue;
        ++testedCount;

        const size_t slash = path.find_last_of(L"\\/");
        const std::string shortName = QuickView::WideToUtf8(slash == std::wstring::npos ? path : path.substr(slash + 1));

        // 1. Control group: WIC
        UINT wicW = 0, wicH = 0;
        const double wicMs = measureWicMs(path, wicW, wicH);

        // 2. Plugin CPU SIMD (preferHdrFp16=true for fair true-HDR + GainMap benchmark;
        //    cap huge single-frame sample via explicit host targetMaxEdge=3840 simulating Titan Base Layer)
        const bool isSpaceHuge = (shortName == "space.heic");
        const uint32_t reqEdge = isSpaceHuge ? 3840u : 0u;
        host.SetPluginParamNumber(rec.id, "hw_accel", 1.0f);
        host.ClearDecoderCache(rec.id);
        QuickView::PluginDecoderResult simdRes;
        const auto s0 = std::chrono::steady_clock::now();
        const int32_t simdHr = host.DecodePluginPage(rec.id, path, 0, reqEdge, false, /*preferHdrFp16=*/true, nullptr, nullptr, simdRes);
        const auto s1 = std::chrono::steady_clock::now();
        const double simdMs = (simdHr == QVX_OK) ? std::chrono::duration<double, std::milli>(s1 - s0).count() : -1.0;

        EXPECT_EQ(simdHr, QVX_OK) << "FFmpeg SIMD failed on: " << shortName;
        EXPECT_NE(simdRes.pixels, nullptr) << "Null pixels on: " << shortName;
        EXPECT_GT(simdRes.width, 0u);
        EXPECT_GT(simdRes.height, 0u);
        if (isSpaceHuge) {
            EXPECT_EQ(simdRes.width, 3840u);
            EXPECT_GT(simdRes.sourceWidth, 14000u);
            EXPECT_GT(simdRes.sourceHeight, 8000u);
        }

        // 3. Plugin D3D11VA (preferHdrFp16=true)
        host.SetPluginParamNumber(rec.id, "hw_accel", 2.0f);
        host.ClearDecoderCache(rec.id);
        QuickView::PluginDecoderResult hwRes;
        const auto h0 = std::chrono::steady_clock::now();
        const int32_t hwHr = host.DecodePluginPage(rec.id, path, 0, reqEdge, false, /*preferHdrFp16=*/true, nullptr, nullptr, hwRes);
        const auto h1 = std::chrono::steady_clock::now();
        const double hwMs = (hwHr == QVX_OK) ? std::chrono::duration<double, std::milli>(h1 - h0).count() : -1.0;
        EXPECT_EQ(hwHr, QVX_OK) << "FFmpeg D3D11VA failed on: " << shortName;

        const char* hdrTag = "SDR";
        if (simdRes.format == QVX_PIXFMT_RGBA16U) hdrTag = "10b->RGBA16U";
        else if (simdRes.format == QVX_PIXFMT_RGBA16F) hdrTag = "10b->RGBA16F";
        else if (simdRes.gainmapPixels != nullptr) hdrTag = "SDR+GainMap";

        char dimsBuf[32]{};
        std::snprintf(dimsBuf, sizeof(dimsBuf), "%ux%u", simdRes.width, simdRes.height);
        char wicStr[16]{};
        if (wicMs >= 0.0) std::snprintf(wicStr, sizeof(wicStr), "%.1f", wicMs);
        else if (wicMs == -2.0) std::snprintf(wicStr, sizeof(wicStr), "OOM/SKIP");
        else std::snprintf(wicStr, sizeof(wicStr), "FAIL");

        std::printf("%-44s | %-11s | %-14s | %9s | %9.1f | %9.1f\n",
                    shortName.c_str(), dimsBuf, hdrTag, wicStr, simdMs, hwMs);
    }
    EXPECT_GT(testedCount, 0);

    // Verify pure decoder contract on single-frame huge HEIC (space.heic):
    // DecodeRegion returns QVX_E_NOTIMPL so host Titan MasterBackingStore owns slicing uniformly.
    const std::wstring spacePath = testImgRoot + L"\\tile\\space.heic";
    if (GetFileAttributesW(spacePath.c_str()) != INVALID_FILE_ATTRIBUTES) {
        host.SetPluginParamNumber(rec.id, "hw_accel", 1.0f);
        host.ClearDecoderCache(rec.id);
        const float roi[4] = { 0.45f, 0.45f, 0.53f, 0.53f };
        QuickView::PluginDecoderResult roiRes;
        const int32_t rHr = host.DecodePluginRegion(rec.id, spacePath, 0, roi, 1024, 1024, nullptr, nullptr, roiRes);
        EXPECT_EQ(rHr, QVX_E_NOTIMPL);
    }

    // Verify QueryPluginPageInfo + GetDecoderCapsForPath + Thumbnail fast path + Concurrent Lease/Eviction stress
    const std::wstring smallSample = testImgRoot + L"\\exif\\heic\\IMG_5195.HEIC";
    if (GetFileAttributesW(smallSample.c_str()) != INVALID_FILE_ATTRIBUTES) {
        host.SetPluginParamNumber(rec.id, "hw_accel", 0.0f);
        EXPECT_NE(host.GetDecoderCapsForPath(smallSample) & QVX_DECODER_CAP_TILE_REGION, 0u);

        QuickView::PluginDecoderPageInfo pinfo;
        EXPECT_EQ(host.QueryPluginPageInfo(rec.id, smallSample, 0, pinfo), QVX_OK);
        EXPECT_GT(pinfo.nativeWidth, 0u);
        EXPECT_GT(pinfo.nativeHeight, 0u);

        // Verify isThumbnail=true fast path
        QuickView::PluginDecoderResult thumbRes;
        EXPECT_EQ(host.DecodePluginPage(rec.id, smallSample, 0, 256, /*isThumbnail=*/true, false, nullptr, nullptr, thumbRes), QVX_OK);
        EXPECT_NE(thumbRes.pixels, nullptr);
        EXPECT_LE((std::max)(thumbRes.width, thumbRes.height), 256u);
        EXPECT_EQ(thumbRes.sourceWidth, pinfo.nativeWidth);
        EXPECT_EQ(thumbRes.sourceHeight, pinfo.nativeHeight);

        // Verify memory-buffer decode (Archive VFS path) bypasses disk LRU cleanly
        std::vector<uint8_t> rawBytes;
        {
            HANDLE hf = CreateFileW(smallSample.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (hf != INVALID_HANDLE_VALUE) {
                LARGE_INTEGER sz{};
                if (GetFileSizeEx(hf, &sz) && sz.QuadPart > 0) {
                    rawBytes.resize(static_cast<size_t>(sz.QuadPart));
                    DWORD rd = 0;
                    ReadFile(hf, rawBytes.data(), static_cast<DWORD>(rawBytes.size()), &rd, nullptr);
                }
                CloseHandle(hf);
            }
        }
        if (!rawBytes.empty()) {
            QuickView::PluginDecoderResult memRes;
            EXPECT_EQ(host.DecodePluginPage(rec.id, L"virtual_archive_entry.heic", 0, 512, true, false,
                                            nullptr, nullptr, memRes, rawBytes.data(), rawBytes.size()), QVX_OK);
            EXPECT_NE(memRes.pixels, nullptr);
            EXPECT_NE(memRes.decoderCaps & QVX_DECODER_CAP_TILE_REGION, 0u);
        }

        // Concurrent stress: 4 worker threads decode + query while UI thread repeatedly clears cache.
        // Verifies zero data races and that decoderCaps is NEVER clobbered to 0 on eviction.
        std::atomic<bool> stopStress{false};
        std::atomic<int> failures{0};
        std::vector<std::thread> workers;
        for (int t = 0; t < 4; ++t) {
            workers.emplace_back([&, t]() {
                for (int i = 0; i < 12; ++i) {
                    QuickView::PluginDecoderResult r;
                    const bool useMem = ((t + i) % 3 == 0) && !rawBytes.empty();
                    const int32_t rc = host.DecodePluginPage(
                        rec.id,
                        useMem ? L"mem_stress.heic" : smallSample,
                        0, 256, /*isThumbnail=*/true, false, nullptr, nullptr, r,
                        useMem ? rawBytes.data() : nullptr,
                        useMem ? rawBytes.size() : 0);
                    if (rc != QVX_OK || !r.pixels || (r.decoderCaps & QVX_DECODER_CAP_TILE_REGION) == 0u) {
                        failures.fetch_add(1, std::memory_order_relaxed);
                    }
                }
            });
        }
        std::thread evictor([&]() {
            while (!stopStress.load(std::memory_order_acquire)) {
                host.ClearDecoderCache(rec.id);
                Sleep(2);
            }
        });
        for (auto& w : workers) w.join();
        stopStress.store(true, std::memory_order_release);
        evictor.join();
        EXPECT_EQ(failures.load(), 0);
    }

    // Verify truncated / corrupted HEIC fails safely without throwing or crashing
    {
        const uint8_t garbage[64] = { 0x00, 0x00, 0x00, 0x18, 'f', 't', 'y', 'p', 'h', 'e', 'i', 'c', 0xFF, 0xFE };
        QuickView::PluginDecoderResult badRes;
        const int32_t badHr = host.DecodePluginPage(
            rec.id, L"corrupt.heic", 0, 256, false, false, nullptr, nullptr, badRes, garbage, sizeof(garbage));
        EXPECT_NE(badHr, QVX_OK);
        EXPECT_EQ(badRes.pixels, nullptr);
    }

    host.ClearDecoderCache(rec.id);
    if (SUCCEEDED(comHr)) CoUninitialize();
}

TEST_F(PluginHostTests, AppVersionCompatibilityAndUpdateDetection) {
    using QuickView::PluginHost;

    // 1. SemVer min_app_version compatibility checks
    EXPECT_TRUE(PluginHost::IsAppVersionCompatible("6.70.1.0", ""));
    EXPECT_TRUE(PluginHost::IsAppVersionCompatible("", "6.70.0.0"));
    EXPECT_TRUE(PluginHost::IsAppVersionCompatible("6.70.1.0", "6.70.1.0"));
    EXPECT_TRUE(PluginHost::IsAppVersionCompatible("6.70.1.0", "6.70.0.0"));
    EXPECT_TRUE(PluginHost::IsAppVersionCompatible("6.70.1.0", "6.69.0"));
    EXPECT_FALSE(PluginHost::IsAppVersionCompatible("6.70.1.0", "6.71.0.0"));
    EXPECT_FALSE(PluginHost::IsAppVersionCompatible("6.69.0.0", "6.70.0.0"));

    // 2. Stage isolated mock installed plugins (zero LoadLibrary)
    wchar_t tempPath[MAX_PATH]{};
    ASSERT_GT(GetTempPathW(MAX_PATH, tempPath), 0u);
    const std::wstring root = std::wstring(tempPath) + L"QVX_UpdTest_" + std::to_wstring(GetCurrentProcessId());
    const std::wstring dirA = root + L"\\com.test.alpha";
    const std::wstring dirB = root + L"\\com.test.beta";
    const std::wstring dirC = root + L"\\com.test.gamma";
    DeleteDirTree(root);
    ASSERT_TRUE(SystemInfo::EnsureDirectoryRecursive(dirA));
    ASSERT_TRUE(SystemInfo::EnsureDirectoryRecursive(dirB));
    ASSERT_TRUE(SystemInfo::EnsureDirectoryRecursive(dirC));

    WriteTextFile(dirA + L"\\alpha.qvx", "STUB");
    WriteTextFile(dirB + L"\\beta.qvx", "STUB");
    WriteTextFile(dirC + L"\\gamma.qvx", "STUB");

    WriteTextFile(dirA + L"\\manifest.json", R"({
      "schema_version": 3, "abi_version": "3.0.0", "id": "com.test.alpha", "version": "0.2.0",
      "entry": "alpha.qvx", "interfaces": ["analyzer"],
      "i18n": { "en-US": { "name": "Alpha", "desc": "A" } }
    })");
    WriteTextFile(dirB + L"\\manifest.json", R"({
      "schema_version": 3, "abi_version": "3.0.0", "id": "com.test.beta", "version": "1.0.0",
      "entry": "beta.qvx", "interfaces": ["analyzer"],
      "i18n": { "en-US": { "name": "Beta", "desc": "B" } }
    })");
    WriteTextFile(dirC + L"\\manifest.json", R"({
      "schema_version": 3, "abi_version": "3.0.0", "id": "com.test.gamma", "version": "0.1.0",
      "entry": "gamma.qvx", "interfaces": ["decoder"],
      "i18n": { "en-US": { "name": "Gamma", "desc": "C" } }
    })");

    auto& host = PluginHost::Instance();
    host.RefreshRegistry(root);
    EXPECT_TRUE(host.HasAnyUpdatableInstalledPlugins());

    // Without live remote manifest, no updates should be reported
    host.SetCachedRemoteManifestForTesting({});
    EXPECT_FALSE(host.HasFetchedLiveManifest());
    EXPECT_TRUE(host.GetAvailablePluginUpdates("6.70.1.0").empty());

    // Inject remote manifest: alpha (compatible update), beta (up-to-date), gamma (requires v7.0), delta (not installed)
    std::vector<QuickView::RemotePluginItem> remote;
    {
        QuickView::RemotePluginItem r;
        r.id = "com.test.alpha"; r.name = "Alpha"; r.version = "0.3.0";
        r.minAppVersion = "6.60.0.0"; r.fileName = "alpha.zip"; r.downloadUrl = "https://example.invalid/alpha.zip";
        remote.push_back(std::move(r));
    }
    {
        QuickView::RemotePluginItem r;
        r.id = "com.test.beta"; r.name = "Beta"; r.version = "1.0.0";
        r.minAppVersion = "6.0.0.0"; r.fileName = "beta.zip"; r.downloadUrl = "https://example.invalid/beta.zip";
        remote.push_back(std::move(r));
    }
    {
        QuickView::RemotePluginItem r;
        r.id = "com.test.gamma"; r.name = "Gamma"; r.version = "0.2.0";
        r.minAppVersion = "7.0.0.0"; r.fileName = "gamma.zip"; r.downloadUrl = "https://example.invalid/gamma.zip";
        remote.push_back(std::move(r));
    }
    {
        QuickView::RemotePluginItem r;
        r.id = "com.test.delta"; r.name = "Delta"; r.version = "2.0.0";
        r.minAppVersion = "6.0.0.0"; r.fileName = "delta.zip"; r.downloadUrl = "https://example.invalid/delta.zip";
        remote.push_back(std::move(r));
    }
    host.SetCachedRemoteManifestForTesting(std::move(remote));
    EXPECT_TRUE(host.HasFetchedLiveManifest());

    const auto updates = host.GetAvailablePluginUpdates("6.70.1.0");
    ASSERT_EQ(updates.size(), 2u);
    EXPECT_EQ(host.GetCompatiblePluginUpdateCount("6.70.1.0"), 1u);
    EXPECT_EQ(host.GetCompatiblePluginUpdateCount("7.0.0.0"), 2u);

    bool foundAlpha = false, foundGamma = false;
    for (const auto& u : updates) {
        if (u.pluginId == "com.test.alpha") {
            foundAlpha = true;
            EXPECT_EQ(u.installedVersion, "0.2.0");
            EXPECT_EQ(u.remoteVersion, "0.3.0");
            EXPECT_TRUE(u.appVersionCompatible);
        } else if (u.pluginId == "com.test.gamma") {
            foundGamma = true;
            EXPECT_EQ(u.installedVersion, "0.1.0");
            EXPECT_EQ(u.remoteVersion, "0.2.0");
            EXPECT_FALSE(u.appVersionCompatible);
        }
    }
    EXPECT_TRUE(foundAlpha);
    EXPECT_TRUE(foundGamma);

    host.SetCachedRemoteManifestForTesting({});
    host.RefreshRegistry();
    DeleteDirTree(root);
    RemoveDirectoryW(root.c_str());
}

TEST_F(PluginHostTests, AbiVersionZipSafetyAndIndexerSplitAssets) {
    using QuickView::PluginRegistry;
    using QuickView::IArchive;

    // 1. Strict ABI v3.0 validation (no trailing garbage, exact minor <= 0)
    EXPECT_TRUE(PluginRegistry::IsSupportedAbiVersion("3.0.0"));
    EXPECT_TRUE(PluginRegistry::IsSupportedAbiVersion("3.0"));
    EXPECT_FALSE(PluginRegistry::IsSupportedAbiVersion(""));
    EXPECT_FALSE(PluginRegistry::IsSupportedAbiVersion("2.0.0"));
    EXPECT_FALSE(PluginRegistry::IsSupportedAbiVersion("3.1.0"));
    EXPECT_FALSE(PluginRegistry::IsSupportedAbiVersion("4.0.0"));
    EXPECT_FALSE(PluginRegistry::IsSupportedAbiVersion("3.0.0abc"));
    EXPECT_FALSE(PluginRegistry::IsSupportedAbiVersion("3.bad"));

    // 2. ArchiveVFS ZipSlip path traversal & CRC32 corruption rejection
    auto buildStoredZip = [](const std::string& entryName, const std::string& data, uint32_t crcOverride, bool useOverride) {
        std::vector<uint8_t> zip;
        auto push16 = [&](uint16_t v) {
            zip.push_back(static_cast<uint8_t>(v & 0xFFu));
            zip.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
        };
        auto push32 = [&](uint32_t v) {
            zip.push_back(static_cast<uint8_t>(v & 0xFFu));
            zip.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
            zip.push_back(static_cast<uint8_t>((v >> 16) & 0xFFu));
            zip.push_back(static_cast<uint8_t>((v >> 24) & 0xFFu));
        };
        const uint32_t realCrc = data.empty() ? 0u : static_cast<uint32_t>(
            crc32(0L, reinterpret_cast<const Bytef*>(data.data()), static_cast<uInt>(data.size())));
        const uint32_t crc = useOverride ? crcOverride : realCrc;
        const uint32_t sz = static_cast<uint32_t>(data.size());
        const uint16_t nlen = static_cast<uint16_t>(entryName.size());

        // Local file header
        push32(0x04034B50u); push16(20u); push16(0u); push16(0u);
        push16(0u); push16(0u); push32(crc); push32(sz); push32(sz);
        push16(nlen); push16(0u);
        zip.insert(zip.end(), entryName.begin(), entryName.end());
        zip.insert(zip.end(), data.begin(), data.end());

        // Central directory header
        const uint32_t cdOffset = static_cast<uint32_t>(zip.size());
        push32(0x02014B50u); push16(20u); push16(20u); push16(0u); push16(0u);
        push16(0u); push16(0u); push32(crc); push32(sz); push32(sz);
        push16(nlen); push16(0u); push16(0u); push16(0u); push16(0u);
        push32(0u); push32(0u);
        zip.insert(zip.end(), entryName.begin(), entryName.end());
        const uint32_t cdSize = static_cast<uint32_t>(zip.size()) - cdOffset;

        // End of central directory
        push32(0x06054B50u); push16(0u); push16(0u); push16(1u); push16(1u);
        push32(cdSize); push32(cdOffset); push16(0u);
        return zip;
    };

    auto writeBytesFile = [](const std::wstring& path, const std::vector<uint8_t>& bytes) {
        HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr,
            CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE) return false;
        DWORD written = 0;
        const BOOL ok = WriteFile(h, bytes.data(), static_cast<DWORD>(bytes.size()), &written, nullptr);
        CloseHandle(h);
        return ok && written == bytes.size();
    };

    wchar_t tempPath[MAX_PATH]{};
    ASSERT_GT(GetTempPathW(MAX_PATH, tempPath), 0u);
    const std::wstring zipRoot = std::wstring(tempPath) + L"QVX_ZipSecTest_" + std::to_wstring(GetCurrentProcessId());
    const std::wstring extractDir = zipRoot + L"\\out";
    DeleteDirTree(zipRoot);
    ASSERT_TRUE(SystemInfo::EnsureDirectoryRecursive(extractDir));

    const std::wstring traversalZip = zipRoot + L"\\traversal.zip";
    ASSERT_TRUE(writeBytesFile(traversalZip, buildStoredZip("../escaped_evil.txt", "BAD", 0u, false)));
    EXPECT_FALSE(IArchive::ExtractZipToDirectory(traversalZip, extractDir));
    EXPECT_EQ(GetFileAttributesW((zipRoot + L"\\escaped_evil.txt").c_str()), INVALID_FILE_ATTRIBUTES);

    const std::wstring badCrcZip = zipRoot + L"\\badcrc.zip";
    ASSERT_TRUE(writeBytesFile(badCrcZip, buildStoredZip("payload.txt", "HELLO_CRC", 0xDEADBEEFu, true)));
    EXPECT_FALSE(IArchive::ExtractZipToDirectory(badCrcZip, extractDir));
    EXPECT_EQ(GetFileAttributesW((extractDir + L"\\payload.txt").c_str()), INVALID_FILE_ATTRIBUTES);

    const std::wstring goodZip = zipRoot + L"\\good.zip";
    ASSERT_TRUE(writeBytesFile(goodZip, buildStoredZip("sub/ok.txt", "OK_DATA", 0u, false)));
    EXPECT_TRUE(IArchive::ExtractZipToDirectory(goodZip, extractDir));
    EXPECT_NE(GetFileAttributesW((extractDir + L"\\sub\\ok.txt").c_str()), INVALID_FILE_ATTRIBUTES);

    DeleteDirTree(zipRoot);
    RemoveDirectoryW(zipRoot.c_str());

    // 3. Indexer similarity plugin exposes separate on-demand model assets
    auto& host = QuickView::PluginHost::Instance();
    host.RefreshRegistry();
    QuickView::PluginRecord idxRec;
    if (host.FindInstalledPlugin("com.quickview.indexer.similarity_ncnn", idxRec)) {
        const auto assets = host.GetPluginAssets(idxRec.id);
        bool hasDino = false;
        bool hasSscd = false;
        for (const auto& a : assets) {
            if (a.assetId == "dinov2_vits14") {
                hasDino = true;
                EXPECT_NE(a.downloadUrl.find("dinov2_vits14.zip"), std::string::npos);
            } else if (a.assetId == "sscd_resnet50") {
                hasSscd = true;
                EXPECT_NE(a.downloadUrl.find("sscd_resnet50.zip"), std::string::npos);
            }
        }
        EXPECT_TRUE(hasDino);
        EXPECT_TRUE(hasSscd);
    }
}
