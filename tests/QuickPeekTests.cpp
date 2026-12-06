#include "pch.h"
#include <gtest/gtest.h>
#include "EditState.h"
#include "PeekProtocol.h"
#include "ThumbWorkerProtocol.h"
#include "SupportedExtensions.h"
#include "Plugin/PluginHost.h"
#include "Plugin/PluginRegistry.h"

using namespace QuickView;
using namespace QuickView::PeekProto;

TEST(QuickPeekProtocol, DefaultConfigAndValidation) {
    PeekDaemonConfig cfg{};
    InitDefaultConfig(cfg);
    EXPECT_TRUE(ValidateConfig(cfg));
    EXPECT_EQ(cfg.triggerMode, kTriggerModeSpace);
    EXPECT_EQ(cfg.idleTimeoutSec, kDefaultIdleTimeoutSec);

    // Corrupt magic
    PeekDaemonConfig bad = cfg;
    bad.magic = 0x12345678u;
    EXPECT_FALSE(ValidateConfig(bad));

    // Corrupt structSize
    bad = cfg;
    bad.structSize = sizeof(PeekDaemonConfig) - 4;
    EXPECT_FALSE(ValidateConfig(bad));

    // Any mode without VK is rejected
    bad = cfg;
    bad.triggerMode = kTriggerModeSpace;
    bad.hotkeyVk = 0;
    EXPECT_FALSE(ValidateConfig(bad));

    bad = cfg;
    bad.triggerMode = kTriggerModeCustom;
    bad.hotkeyVk = 0;
    EXPECT_FALSE(ValidateConfig(bad));

    // NormalizeConfig clamps bitmasks & synchronizes triggerMode to (mods, vk)
    PeekDaemonConfig spaceReset = cfg;
    spaceReset.triggerMode = kTriggerModeCustom;
    spaceReset.hotkeyModifiers = 0xFFFF0000u;
    spaceReset.hotkeyVk = VK_SPACE;
    NormalizeConfig(spaceReset);
    EXPECT_EQ(spaceReset.triggerMode, kTriggerModeSpace);
    EXPECT_EQ(spaceReset.hotkeyModifiers, 0u);
    EXPECT_EQ(spaceReset.hotkeyVk, static_cast<uint32_t>(VK_SPACE));

    PeekDaemonConfig custom = cfg;
    custom.triggerMode = kTriggerModeSpace;
    custom.hotkeyModifiers = MOD_CONTROL | MOD_ALT;
    custom.hotkeyVk = 'P';
    NormalizeConfig(custom);
    EXPECT_EQ(custom.triggerMode, kTriggerModeCustom);
    EXPECT_EQ(custom.hotkeyModifiers, static_cast<uint32_t>(MOD_CONTROL | MOD_ALT));
    EXPECT_EQ(custom.hotkeyVk, static_cast<uint32_t>('P'));

    // Unterminated hostExePath is rejected
    bad = cfg;
    bad.hostExePath[519] = L'X';
    EXPECT_FALSE(ValidateConfig(bad));
}

TEST(QuickPeekProtocol, HexAndSessionFormattingRoundTrip) {
    wchar_t hexBuf[32]{};
    const uint64_t samples[] = { 0ull, 1ull, 0x0007071Aull, 0x123456789ABCDEF0ull };
    for (uint64_t val : samples) {
        FormatHexU64(hexBuf, 32, val);
        uint64_t parsed = 0;
        ASSERT_TRUE(ParseHexU64(hexBuf, parsed));
        EXPECT_EQ(parsed, val);
    }

    uint64_t invalid = 0;
    EXPECT_FALSE(ParseHexU64(L"", invalid));
    EXPECT_FALSE(ParseHexU64(L"0xZZZZ", invalid));

    wchar_t nameBuf[96]{};
    FormatSessionScopedName(nameBuf, 96, kDaemonMutexPrefixUnpackaged, 12);
    EXPECT_STREQ(nameBuf, L"Local\\QuickView_PeekDaemon_S12");

    EXPECT_EQ(ClampIdleTimeoutSec(1), kMinIdleTimeoutSec);
    EXPECT_EQ(ClampIdleTimeoutSec(45), 45u);
    EXPECT_EQ(ClampIdleTimeoutSec(9999), kMaxIdleTimeoutSec);

    // 12-bit trigger hotkey encoding exact float round-trip & Win32 modifier mapping
    EXPECT_EQ(kDefaultTriggerHotkeyEncoded, EncodeTriggerHotkey(0u, VK_SPACE));
    const uint32_t allWinMods = MOD_ALT | MOD_CONTROL | MOD_SHIFT | MOD_WIN;
    const uint32_t encodedAll = EncodeTriggerHotkey(allWinMods, VK_F12);
    const float floatRoundTrip = static_cast<float>(encodedAll);
    const uint32_t decodedVal = static_cast<uint32_t>(floatRoundTrip);
    EXPECT_EQ(DecodeTriggerHotkeyMods(decodedVal), allWinMods);
    EXPECT_EQ(DecodeTriggerHotkeyVk(decodedVal), static_cast<uint32_t>(VK_F12));

    // Verify KeyCombo modifiers bit layout vs Win32 MOD_* bit layout (Ctrl=1<->2, Shift=2<->4, Alt=4<->1, Win=8<->8)
    EXPECT_EQ(KeyComboModsToWin32Mods(1u), static_cast<uint32_t>(MOD_CONTROL));
    EXPECT_EQ(KeyComboModsToWin32Mods(2u), static_cast<uint32_t>(MOD_SHIFT));
    EXPECT_EQ(KeyComboModsToWin32Mods(4u), static_cast<uint32_t>(MOD_ALT));
    EXPECT_EQ(KeyComboModsToWin32Mods(8u), static_cast<uint32_t>(MOD_WIN));
    EXPECT_EQ(Win32ModsToKeyComboMods(MOD_CONTROL | MOD_ALT | MOD_WIN), static_cast<uint8_t>(1u | 4u | 8u));
    EXPECT_TRUE((KeyCombo{ VK_LWIN, 8 }.IsEmpty()));
    EXPECT_EQ(KeyComboToString(KeyCombo{ VK_SPACE, 8u | 2u }), L"Win+Shift+Space");
    EXPECT_EQ(StringToKeyCombo(L"Win+Shift+Space"), (KeyCombo{ VK_SPACE, 8u | 2u }));
}

TEST(QuickPeekPolicy, CloudPlaceholderAndExtensionSupport) {
    EXPECT_TRUE(ThumbIpc::IsCloudPlaceholderAttributes(FILE_ATTRIBUTE_OFFLINE));
    EXPECT_TRUE(ThumbIpc::IsCloudPlaceholderAttributes(0x00400000u)); // FILE_ATTRIBUTE_RECALL_ON_DATA_ACCESS
    EXPECT_TRUE(ThumbIpc::IsCloudPlaceholderAttributes(0x00040000u)); // FILE_ATTRIBUTE_RECALL_ON_OPEN
    EXPECT_FALSE(ThumbIpc::IsCloudPlaceholderAttributes(FILE_ATTRIBUTE_ARCHIVE));

    EXPECT_TRUE(IsSupportedExtension(ExtensionOf(L"C:\\Photos\\sample.JPG")));
    EXPECT_TRUE(IsRawExtension(ExtensionOf(L"C:\\Photos\\raw.CR3")));
    EXPECT_TRUE(IsDocumentExtension(ExtensionOf(L"C:\\Docs\\manual.pdf")));
    EXPECT_FALSE(IsSupportedExtension(ExtensionOf(L"C:\\Tools\\setup.exe")));
    EXPECT_FALSE(IsSupportedExtension(ExtensionOf(L"C:\\Docs\\notes.docx")));
}

TEST(QuickPeekPlugin, StaticManifestDiscoveryAndMultiLangParamSync) {
    wchar_t exePath[MAX_PATH * 2]{};
    ASSERT_GT(GetModuleFileNameW(nullptr, exePath, static_cast<DWORD>(_countof(exePath))), 0u);
    std::wstring exeDir(exePath);
    const size_t slash = exeDir.find_last_of(L"\\/");
    ASSERT_NE(slash, std::wstring::npos);
    exeDir.resize(slash);

    const std::wstring pluginsRoot = exeDir + L"\\plugins";
    PluginRegistry reg;
    reg.Scan(pluginsRoot);

    const PluginRecord* rec = reg.FindById("com.quickview.shell.quick_peek");
    ASSERT_NE(rec, nullptr);
    EXPECT_TRUE(rec->HasInterface(QVX_IFACE_PEEK));

    const char* langs[] = { "en-US", "zh-CN", "zh-TW", "ja-JP", "ru-RU", "de-DE", "es-ES", "fr-FR" };
    for (const char* lang : langs) {
        EXPECT_FALSE(rec->ResolveName(lang).empty());
        EXPECT_FALSE(rec->ResolveDesc(lang).empty());
    }

    // Verify renamed QuickViewPeek.exe is deployed alongside qv_quick_peek.qvx
    const std::wstring daemonPath = rec->pluginDir + L"\\QuickViewPeek.exe";
    EXPECT_NE(GetFileAttributesW(daemonPath.c_str()), INVALID_FILE_ATTRIBUTES);

    wchar_t tempPath[MAX_PATH]{};
    ASSERT_GT(GetTempPathW(MAX_PATH, tempPath), 0u);
    const std::wstring testDataRoot = std::wstring(tempPath) + L"QVX_QuickPeekTestData_" + std::to_wstring(GetCurrentProcessId());

    auto& host = PluginHost::Instance();
    host.SetDataRootOverrideForTesting(testDataRoot);
    host.RefreshRegistry(pluginsRoot);
    for (const char* lang : langs) {
        host.SetLanguage(lang);
        const auto params = host.GetPluginParams("com.quickview.shell.quick_peek");
        ASSERT_EQ(params.size(), 3u);
        for (const auto& p : params) {
            EXPECT_FALSE(p.label.empty());
        }
        EXPECT_EQ(params[0].id, "trigger_hotkey");
        EXPECT_EQ(params[1].id, "auto_start");
        EXPECT_EQ(params[2].id, "idle_timeout_sec");
    }

    const uint32_t encodedCtrlShiftP = EncodeTriggerHotkey(MOD_CONTROL | MOD_SHIFT, 'P');
    host.SetPluginParamNumber("com.quickview.shell.quick_peek", "trigger_hotkey", static_cast<float>(encodedCtrlShiftP));
    host.SetPluginParamNumber("com.quickview.shell.quick_peek", "idle_timeout_sec", 60.0f);

    uint32_t mode = 0, mods = 0, vk = 0, idleSec = 0;
    ASSERT_TRUE(host.GetPeekTriggerConfig(mode, mods, vk, idleSec));
    EXPECT_EQ(mode, kTriggerModeCustom);
    EXPECT_EQ(mods, static_cast<uint32_t>(MOD_CONTROL | MOD_SHIFT));
    EXPECT_EQ(vk, static_cast<uint32_t>('P'));
    EXPECT_EQ(idleSec, 60u);

    // Unknown parameter ID must not alter active trigger configuration
    host.SetPluginParamNumber("com.quickview.shell.quick_peek", "unknown_param", 99.0f);
    ASSERT_TRUE(host.GetPeekTriggerConfig(mode, mods, vk, idleSec));
    EXPECT_EQ(mode, kTriggerModeCustom);
    EXPECT_EQ(mods, static_cast<uint32_t>(MOD_CONTROL | MOD_SHIFT));
    EXPECT_EQ(vk, static_cast<uint32_t>('P'));

    // Invalid vk == 0 probe must reject
    EXPECT_FALSE(host.ProbePeekHotkey("com.quickview.shell.quick_peek", MOD_CONTROL, 0u));
    // Unlikely combo probe executes clean ABI path
    EXPECT_TRUE(host.ProbePeekHotkey("com.quickview.shell.quick_peek", MOD_CONTROL | MOD_ALT | MOD_SHIFT, VK_F11));

    host.SetPluginParamNumber("com.quickview.shell.quick_peek", "trigger_hotkey", static_cast<float>(kDefaultTriggerHotkeyEncoded));
    host.SetDataRootOverrideForTesting(L"");
    host.SetLanguage("zh-CN");
}

TEST(QuickPeekProtocol, FindDaemonWindowAndTimeoutBounds) {
    EXPECT_EQ(kMinIdleTimeoutSec, 10u);
    EXPECT_EQ(kMaxIdleTimeoutSec, 300u);
    EXPECT_EQ(ClampIdleTimeoutSec(0u), 10u);
    EXPECT_EQ(ClampIdleTimeoutSec(9u), 10u);
    EXPECT_EQ(ClampIdleTimeoutSec(120u), 120u);
    EXPECT_EQ(ClampIdleTimeoutSec(999u), 300u);

    // Must never crash when querying unpackaged / packaged daemon message windows safely
    const HWND hUnpkg = FindDaemonWindow(false);
    const HWND hPkg = FindDaemonWindow(true);
    EXPECT_TRUE(hUnpkg == nullptr || IsWindow(hUnpkg));
    EXPECT_TRUE(hPkg == nullptr || IsWindow(hPkg));
}
