#pragma once
// ============================================================================
// PluginRegistry.h - Zero-LoadLibrary Static Manifest Discovery for QVX v3
// ============================================================================
// Scans plugin directories for manifest.json using yyjson without loading any
// plugin binaries (.qvx/.dll). Guarantees < 1ms cold-boot overhead.
// ============================================================================

#include "abi/qvx_core.h"
#include "abi/qvx_decoder.h"
#include "abi/qvx_processor.h"
#include "abi/qvx_analyzer.h"
#include "abi/qvx_indexer.h"
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace QuickView {

enum class PluginSourceKind : uint8_t {
    LocalAppDir = 0,
    LocalUserDir,
    MsixBundled
};

struct PluginLocalizedText {
    std::string lang;
    std::string name;
    std::string desc;
};

struct PluginManifestAsset {
    std::string id;
    std::string displayName;
    std::string extractSubdir;
    std::string downloadUrl;
    std::string sha256;
    uint64_t sizeBytes = 0;
    bool required = false;
};

struct PluginRecord {
    std::string id;
    std::string version;
    std::string abiVersion;
    std::string author;
    std::string entryFileName;
    std::string arch;
    std::string sandboxPref;

    std::wstring pluginDir;
    std::wstring entryFullPath;
    std::wstring manifestPath;

    PluginSourceKind sourceKind = PluginSourceKind::LocalAppDir;
    uint32_t interfaceMask = 0; // Bitmask of (1u << QVX_InterfaceID)

    // Decoder metadata declared statically in manifest.json
    QVX_DecoderRole decoderRole = QVX_DECODER_ROLE_UNKNOWN;
    QVX_DecoderPriority decoderPriority = QVX_DECODER_PRIORITY_FALLBACK;
    uint32_t decoderCaps = 0;
    std::vector<std::wstring> decoderExtensions; // Normalized lowercase with leading dot, e.g. L".epub"

    // ImageProcessor metadata declared statically in manifest.json
    QVX_ProcKind processorKind = QVX_PROC_KIND_UNKNOWN;
    uint32_t processorCaps = 0;

    // Analyzer metadata declared statically in manifest.json
    QVX_AnalyzerKind analyzerKind = QVX_ANALYZER_KIND_UNKNOWN;
    uint32_t analyzerCaps = 0;

    // Indexer metadata declared statically in manifest.json
    QVX_IndexerKind indexerKind = QVX_INDEXER_KIND_UNKNOWN;
    uint32_t indexerCaps = 0;

    std::vector<PluginLocalizedText> i18n;
    std::vector<PluginManifestAsset> manifestAssets;

    [[nodiscard]] bool HasInterface(QVX_InterfaceID iface) const noexcept {
        return (interfaceMask & (1u << static_cast<uint32_t>(iface))) != 0;
    }

    [[nodiscard]] bool SupportsDecoderExtension(std::wstring_view ext) const noexcept;

    [[nodiscard]] std::string ResolveName(std::string_view lang) const;
    [[nodiscard]] std::string ResolveDesc(std::string_view lang) const;
};

class PluginRegistry {
public:
    // Scan plugins directory (or customRoot for tests) without calling LoadLibrary.
    void Scan(const std::wstring& customRoot = L"");

    [[nodiscard]] const std::vector<PluginRecord>& GetAll() const noexcept { return m_records; }
    [[nodiscard]] const PluginRecord* FindById(std::string_view pluginId) const noexcept;
    [[nodiscard]] std::vector<const PluginRecord*> GetByInterface(QVX_InterfaceID iface) const;
    [[nodiscard]] bool HasOverrideDecoders() const noexcept { return m_hasOverrideDecoders; }
    [[nodiscard]] bool HasAnyDecoders() const noexcept { return m_hasAnyDecoders; }

    static int CompareVersions(std::string_view a, std::string_view b) noexcept;
    static bool IsSupportedAbiVersion(std::string_view abi) noexcept;

private:
    std::vector<PluginRecord> m_records;
    bool m_hasOverrideDecoders = false;
    bool m_hasAnyDecoders = false;
};

} // namespace QuickView
