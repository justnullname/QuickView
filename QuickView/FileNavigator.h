#pragma once
#include "pch.h"
#include <string>
#include <string_view>
#include <vector>
#include <utility>
#include <unordered_map>
#include <unordered_set>
#include <atomic>
#include <thread>
#include <algorithm>
#include <cwctype>
#include <functional>
#include <Shlwapi.h>   // for StrCmpLogicalW
#include "EditState.h" // for g_runtime
#include "exif.h"      // for easyexif
#include "SupportedExtensions.h" // Unified supported extensions
#include "StringUtils.h"
#include "ArchiveVFS.h"

#pragma comment(lib, "Shlwapi.lib")

// [Directory Watcher] Custom window message posted when background scan completes
constexpr UINT WM_NAVIGATOR_DIR_CHANGED = WM_APP + 50;

// [ImageID Architecture] Stable content-based unique identifier
using ImageID = size_t;  // 64-bit path hash

// Helper: Zero-allocation case-insensitive 64-bit FNV-1a path hash (Windows paths)
inline ImageID ComputePathHash(std::wstring_view path) noexcept {
    uint64_t hash = 14695981039346656037ULL;
    for (wchar_t c : path) {
        const wchar_t lower = (c >= L'A' && c <= L'Z')
            ? static_cast<wchar_t>(c + (L'a' - L'A'))
            : static_cast<wchar_t>(std::towlower(c));
        hash ^= static_cast<uint64_t>(static_cast<uint16_t>(lower));
        hash *= 1099511628211ULL;
    }
    return static_cast<ImageID>(hash);
}

struct ExplorerFolderView;

class FileNavigator {
public:
    // [RAW+JPEG Pairing] A RAW hidden behind its same-name rendered sibling
    struct PairedRaw {
        std::wstring path;
        uintmax_t size = 0;
        ImageID id = 0;
    };

    // Container (subfolder/archive) anchored to its exact sorted slot before a playlist file
    struct InterleavedContainer {
        int beforeFileIndex = 0; // Slot in m_files where this container sits (0..m_files.size())
        std::wstring path;
    };

    // Background scan result (produced by watcher thread, consumed by main thread)
    struct DirectoryScanResult {
        std::vector<std::wstring> files;
        std::vector<uintmax_t> sizes;
        std::vector<ImageID> ids;
        std::unordered_map<ImageID, PairedRaw> pairedRaws;
        std::vector<InterleavedContainer> dirContainers;
    };

    // Background Explorer cursor bind result (produced by watcher thread, consumed on UI thread)
    struct ExplorerBindResult {
        bool bound = false;
        int index = -1;
        int count = 0;
        std::wstring openedPath;
        bool hasSort = false;
        GUID sortFmtid{};
        DWORD sortPid = 0;
        int sortDir = 0;
        std::vector<std::pair<int, std::wstring>> prefetchedPaths;
    };

    FileNavigator() = default;
    ~FileNavigator() { StopPairVerification(true); StopDirectoryWatcher(); }
    FileNavigator(const FileNavigator&) = delete;
    FileNavigator& operator=(const FileNavigator&) = delete;

    // deferFolderScan: seed the opened file and do not block on a folder
    // listing. Auto + a live Explorer window binds an index cursor (Next/Prev
    // are Item(i±1)). Otherwise a names-only scan runs on the watcher thread.
    // Callers that need a complete playlist before returning (sort change,
    // tests, folder gallery) leave this false.
    void Initialize(const std::wstring& currentPath, HWND hwnd = nullptr, bool deferFolderScan = false);

    // Ultra-fast single-file seed for cold boot.
    // Skips all Explorer COM bindings, directory watchers, and pairing threads
    // so the initial image can be presented on screen with zero blocking.
    // Call HydrateBootNavigator() after the first frame is displayed.
    void InitializeForBoot(const std::wstring& currentPath, HWND hwnd = nullptr);
    void HydrateBootNavigator();

    // Stop watchers & clear playlist state (used when --peek-viewer hides into warm standby)
    void Clear() {
        StopPairVerification(true);
        StopDirectoryWatcher();
        ClearExplorerCursor();
        m_files.clear();
        m_sizes.clear();
        m_ids.clear();
        m_dirContainers.clear();
        m_pairedRaws.clear();
        m_archive.reset();
        m_bookModeActive = false;
        m_bookHostPath.clear();
        m_savedFolderFiles.clear();
        m_savedFolderSizes.clear();
        m_savedFolderIds.clear();
        m_savedDirContainers.clear();
        m_savedFolderPairedRaws.clear();
        m_savedFolderIndex = -1;
        m_currentIndex = -1;
        m_hitEnd = false;
    }

    // If `path` is already in the current playlist (or is a RAW folded
    // behind a rendered sibling), retarget the index and return true.
    // Used to open another file in the same folder without re-listing.
    bool TrySelectExisting(const std::wstring& path);

    // Build the compact on-disk playlist (names-only directory pass).
    // No-op when the list is already materialized or this is an archive,
    // unless forceEvenIfExplorerBound is true (e.g. Gallery needs a full list
    // sorted with Explorer's column).
    void EnsureMaterialized(bool forceEvenIfExplorerBound = false);
    bool UsingExplorerCursor() const { return m_explorerBound && !m_playlistReady && !m_archive; }
    // Re-read the live Explorer view (sort column + current-file index).
    // Auto mode calls this before Next/Prev and when the window is activated.
    void SyncWithExplorer();

    std::wstring Next(bool loop = true);
    std::wstring Previous(bool loop = true);
    std::wstring First();
    std::wstring Last();
    std::wstring FindAdjacentSiblingFolder(bool next);
    std::wstring FindAdjacentSiblingFolderWithEdge(bool next, bool wantLastImage);
    
    inline bool HitEnd() const { return m_hitEnd; }

    std::wstring GetCrossFolderMessage();
    std::wstring PeekNext() const;
    std::wstring PeekPrevious() const;
    void Refresh();
    
    // Status info
    size_t Count() const;
    int Index() const;
    void SetIndex(int index);
    bool RemoveAt(int index);
    const std::wstring& GetWatchedDir() const { return m_watchedDir; }

    // Random Access (For Gallery Virtualization)
    const std::wstring& GetFile(int index) const;
    // Pure in-memory lookup: returns cached/materialized path or empty string without COM/IO.
    const std::wstring& TryGetCachedFile(int index) const;
    std::wstring GetResolvedPath(const std::wstring& requestedPath) const;
    int FindIndex(const std::wstring& path) const;
    uintmax_t GetFileSize(int index) const;
    ImageID GetImageID(int index) const;

    // Virtual file system accessors
    inline bool IsVirtualPath(const std::wstring& path) const {
        return path.find(L"|") != std::wstring::npos;
    }

    // Parse virtual path avoiding exceptions
    static bool ParseVirtualPath(const std::wstring& path, std::wstring& outArchivePath, size_t& outIndex);
    static std::wstring MakeMultiPagePath(const std::wstring& hostPath, uint32_t pageIndex, uint32_t totalPages);
    static std::wstring MakeIcoFramePath(const std::wstring& hostPath, uint32_t frameIndex, uint16_t w, uint16_t h, uint16_t bpp);
    static bool IsMultiPageVirtualPath(const std::wstring& path);
    static std::wstring GetPhysicalPath(const std::wstring& path);

    // Book Mode (switch navigator/gallery between inner pages and parent folder)
    bool IsBookModeActive() const { return m_bookModeActive || (m_archive != nullptr); }
    bool IsArchiveParentBrowse() const { return m_savedFromArchive; }
    bool IsDocumentOnlyScan() const { return m_documentOnlyScan; }
    bool CanToggleBookMode() const { return m_bookModeActive || (m_archive != nullptr) || m_savedFromArchive; }
    const std::wstring& GetBookHostPath() const { return m_bookHostPath; }
    bool EnterBookModeWithPages(const std::wstring& hostPath, std::vector<std::wstring> pagePaths, uint32_t startPage, bool allowSinglePage = false);
    bool EnterMultiPageBookMode(const std::wstring& hostPath, uint32_t pageCount, uint32_t startPage, bool allowSinglePage = false);
    bool ExitBookMode(std::wstring& outTargetPath);
    bool ReenterArchiveBookMode();

    inline QuickView::IArchive* GetArchive() const { return m_archive.get(); }
    inline const std::vector<std::wstring>& GetAllFiles() const { return m_files; }

    // [ImageID] Get hash ID for current image
    inline ImageID GetCurrentImageID() const {
        return GetImageID(Index());
    }
    
    // [ImageID] Compute hash from path (for external use)
    static ImageID PathToImageID(const std::wstring& path) {
        return ComputePathHash(path);
    }

    // [RAW+JPEG Pairing] "+CR3"-style label for a hidden RAW (its uppercase
    // extension) — shared by the gallery badge, window title and info panel.
    static std::wstring PairedRawLabel(const PairedRaw& raw) {
        std::wstring_view ext = QuickView::ExtensionOf(raw.path);
        if (!ext.empty()) ext.remove_prefix(1); // drop the dot
        std::wstring label = L"+";
        for (wchar_t c : ext) label += (wchar_t)std::towupper(c);
        return label;
    }

    // [RAW+JPEG Pairing] Query the RAW hidden behind a rendered file (by the
    // rendered file's ImageID); nullptr if that file has no hidden RAW.
    inline const PairedRaw* GetPairedRaw(ImageID renderedId) const {
        auto it = m_pairedRaws.find(renderedId);
        return it == m_pairedRaws.end() ? nullptr : &it->second;
    }
    inline bool HasPairedRaw(ImageID renderedId) const {
        return m_pairedRaws.find(renderedId) != m_pairedRaws.end();
    }
    inline size_t PairedRawCount() const { return m_pairedRaws.size(); }


    // [Directory Watcher] Apply pending scan result from background thread (main thread only)
    void ApplyPendingScanResult();
    // Refresh IFolderView::ItemCount after a directory change (Explorer cursor).
    void RefreshExplorerCount();

    // [RAW+JPEG Pairing] Re-list the watched directory synchronously and apply
    // the result (main thread only) -- used when the pairing setting toggles,
    // so the open folder folds/unfolds without waiting for a watcher event.
    // No-op for archives and when no folder is open.
    void RescanDirectory();

    // Shared sort comparator for Entry vectors (used by Initialize and PerformDirectoryScan).
    // sortOrder 0 (Auto) maps the live Explorer window's sort column; it does
    // not walk Explorer's item list.
    struct SortEntry {
        std::wstring p;
        uintmax_t s = 0;
        uint64_t m = 0; // Win32 FILETIME last-write 100ns ticks
        std::wstring t; // type (extension)
        std::string exifDate; // EXIF DateTaken
    };

    static void SortEntries(std::vector<SortEntry>& entries, int sortOrder, bool sortDesc, const std::wstring& dirPath = L"");
    // Map the live Explorer window's sort column onto QuickView's SortOrder.
    // Does not enumerate folder items (O(open Explorer windows), not O(files)).
    static bool ResolveExplorerSortColumn(const std::wstring& targetDir, int& sortOrder, bool& sortDesc);

    // [RAW+JPEG Pairing] Capture-time verification mode for folded pairs.
    enum class PairVerifyMode : int {
        Strict = 0,    // Both sides must have readable EXIF capture time and match
        Relaxed = 1,   // Split only when both sides have capture times and disagree
        NameOnly = 2,  // Skip capture-time verification completely
    };

    // [RAW+JPEG Pairing] Conflict resolution when multiple rendered siblings
    // share the same stem as a single RAW file.
    enum class PairMultiMatchMode : int {
        StrictSingle = 0,   // Strict 1:1 only; leave ambiguous groups unfolded
        PickByPriority = 1, // Pair the highest-priority rendered sibling, keep others visible
    };

    // [RAW+JPEG Pairing] Compiled pairing policy (pure value type, safe to
    // snapshot across background threads and directly unit-testable).
    struct RawPairPolicy {
        std::vector<std::wstring> extensions; // Lowercase extensions with leading '.', in priority order
        bool matchAnyImage = false;           // True when '*' wildcard is enabled
        PairVerifyMode verifyMode = PairVerifyMode::Strict;
        PairMultiMatchMode multiMatchMode = PairMultiMatchMode::StrictSingle;

        static RawPairPolicy Default();
        static RawPairPolicy FromConfig(std::wstring_view csv,
                                        int verifyMode = 0,
                                        int multiMatchMode = 0);
        static std::wstring NormalizeExtensionsCsv(std::wstring_view csv);

        bool Empty() const noexcept { return !matchAnyImage && extensions.empty(); }
        bool MatchesRendered(std::wstring_view ext) const;
        int PriorityOf(std::wstring_view ext) const;
    };

    // [RAW+JPEG Pairing] Fold same-name RAW + rendered pairs according to
    // policy. The RAW entry is removed and recorded in outPairedRaws keyed by
    // the rendered file's ImageID. Pairs whose rendered ImageID is in
    // skipRendered (capture times verified as mismatching) are left unfolded.
    // Shared by Initialize and PerformDirectoryScan; pure on its inputs so it
    // is unit-testable.
    static void ApplyRawJpegPairing(std::vector<SortEntry>& entries,
                                    std::unordered_map<ImageID, PairedRaw>& outPairedRaws,
                                    const std::unordered_set<ImageID>* skipRendered = nullptr,
                                    const RawPairPolicy& policy = RawPairPolicy::Default());

    // [RAW+JPEG Pairing] Parse an EXIF "YYYY:MM:DD HH:MM:SS" timestamp to a
    // local-time epoch value (the same convention LibRaw uses); 0 = unparsable.
    static int64_t ParseExifDateTime(const std::string& exifDateTime);

    // [RAW+JPEG Pairing] Pure in-memory capture-time extractor for rendered
    // containers (JPEG, WebP, PNG, HEIF/HEIC/HIF/AVIF, JXL, TIFF) without WIC
    // or pixel decode. Returns 0 when unavailable. Directly unit-testable.
    static int64_t ExtractCaptureTimeFromBytes(std::wstring_view ext,
                                               std::span<const uint8_t> bytes);

    // [RAW+JPEG Pairing] Evaluate whether a pair fails capture-time verification
    // under the selected verification mode.
    static bool PairVerificationFails(int64_t rendered,
                                      int64_t raw,
                                      PairVerifyMode mode = PairVerifyMode::Strict) {
        switch (mode) {
            case PairVerifyMode::NameOnly:
                return false;
            case PairVerifyMode::Relaxed:
                return rendered != 0 && raw != 0 && rendered != raw;
            case PairVerifyMode::Strict:
            default:
                return rendered == 0 || raw == 0 || rendered != raw;
        }
    }

    // [RAW+JPEG Pairing] Clear cached verification results and cancel any
    // in-flight verification thread (call after changing pairing settings).
    void ResetPairVerificationCache();

    // [RAW+JPEG Pairing] Publish the current g_config pairing policy into a
    // thread-safe snapshot so background scan threads never read g_config.PairRawExtensions unsafely.
    static void SyncPairPolicyFromConfig();

    // [RAW+JPEG Pairing] Capture-time reader for everything easyexif (JPEG
    // only) cannot parse: RAW via LibRaw, HEIF etc. via WIC. Injected at
    // startup because the unit-test binary links FileNavigator without
    // LibRaw/WIC. Returns 0 when unavailable.
    // [Ratings] Injected predicate: true when QuickView itself wrote a file
    // in the watched folder a moment ago, so a directory-change notification
    // is its own echo and rescanning would be waste. Injected rather than
    // called directly to keep the navigator (and the test binary) free of the
    // rating subsystem.
    using SelfWriteProbe = bool (*)();
    static void SetSelfWriteProbe(SelfWriteProbe probe) {
        s_selfWriteProbe.store(probe, std::memory_order_release);
    }

    using CaptureTimeFallbackReader = int64_t (*)(const wchar_t* path);
    static void SetCaptureTimeFallbackReader(CaptureTimeFallbackReader reader) {
        s_captureTimeFallback.store(reader, std::memory_order_release);
    }

private:
    static std::wstring_view GetPhysicalHostPath(std::wstring_view vfsPath);
    static std::wstring FormatCrossFolderMessage(bool next, std::wstring_view targetPath);
    void ResolveSortParamsGuarded(const std::wstring& dirPath, int& sortOrder, bool& sortDesc) const;
    static std::wstring PickEdgeImageInFolder(const std::wstring& dirPath, bool wantLast, int sortOrder, bool sortDesc);
    static std::wstring PickEdgeImageInArchive(const std::wstring& archivePath, bool wantLast);
    std::wstring FindAdjacentEntryInDir(
        std::wstring_view parentDir,
        std::wstring_view currentEntryName,
        bool includeImages,
        bool next,
        bool wantLastImage,
        bool allowLoop) const;
    static std::vector<InterleavedContainer> BuildInterleavedContainers(
        const std::vector<SortEntry>& sortedFiles,
        const std::vector<SortEntry>& sortedContainers,
        int sortOrder,
        bool sortDesc);
    std::wstring FindContainerBetweenFiles(int fromIndex, int toIndex, bool next) const;
    std::wstring FindAdjacentFolderImage(bool next);

    // [Directory Watcher] Background directory monitoring
    DirectoryScanResult PerformDirectoryScan();
    void WatcherThreadProc();
    void StartDirectoryWatcher(const std::wstring& dirPath);
    void StopDirectoryWatcher();
    void SeedOpenedFile(const std::wstring& path);
    bool CollectFolderEntries(const std::wstring& dir, std::vector<SortEntry>& entries, std::vector<SortEntry>* outContainers = nullptr) const;
    bool ScanCancelled() const;
    bool TryBindExplorer(const std::wstring& dir, const std::wstring& openedPath);
    void ApplyExplorerBindResult(ExplorerBindResult&& res);
    bool SyncExplorerCursor(bool allowDematerialize);
    bool SyncExplorerCursorWithView(const ExplorerFolderView& view, bool allowDematerialize);
    void ClearExplorerCursor();
    std::wstring CurrentVisiblePath() const;
    void AdoptCurrentFile(const std::wstring& path);
    int FindExplorerNeighbor(int dir) const;
    int FindExplorerNeighborWithView(const ExplorerFolderView& view, int dir) const;
    void PrefetchExplorerWindowAround(const ExplorerFolderView& view, int centerIndex) const;
    bool IsExplorerVisibleImage(const std::wstring& path) const;
    std::wstring ExplorerStep(int dir);
    std::wstring ExplorerStepWithView(const ExplorerFolderView& view, int dir);
    const std::wstring& CacheExplorerPath(int index, std::wstring path) const;

    // [RAW+JPEG Pairing] Asynchronous capture-time verification of the folded
    // pairs. Confirmed mismatches go into m_verifyUnpaired and a rescan is
    // handed to the main thread through the directory-watcher channel.
    void StartPairVerification();
    void StopPairVerification(bool forceSync = false);

    // Data Members
    std::vector<std::wstring> m_files;
    std::vector<uintmax_t> m_sizes;
    std::vector<ImageID> m_ids;  // [ImageID] Precomputed path hashes
    std::vector<InterleavedContainer> m_dirContainers; // Subfolders/archives mapped to exact sorted slots in m_files
    // [RAW+JPEG Pairing] Hidden RAWs keyed by their rendered sibling's ImageID
    std::unordered_map<ImageID, PairedRaw> m_pairedRaws;

    // [RAW+JPEG Pairing] Capture-time verification state. Sets are keyed by
    // the rendered file's ImageID and guarded by m_verifyMutex; they belong to
    // m_verifyDir and reset when the browsed folder changes.
    std::thread m_verifyThread;
    mutable std::mutex m_verifyMutex;
    std::unordered_set<ImageID> m_verifyDone;      // checked (match or mismatch)
    std::unordered_set<ImageID> m_verifyUnpaired;  // confirmed mismatch: never fold
    std::wstring m_verifyDir;
    std::atomic<uint32_t> m_verifyGeneration{ 0 }; // cancels superseded runs
    inline static std::atomic<CaptureTimeFallbackReader> s_captureTimeFallback{ nullptr };
    inline static std::atomic<SelfWriteProbe> s_selfWriteProbe{ nullptr };
    int m_currentIndex = -1;
    bool m_hitEnd = false;
    std::wstring m_crossFolderMessage;

    // VFS & Book Mode Support
    std::unique_ptr<QuickView::IArchive> m_archive;
    bool m_bookModeActive = false;
    bool m_savedFromArchive = false;
    std::wstring m_bookHostPath;
    std::vector<std::wstring> m_savedFolderFiles;
    std::vector<uintmax_t> m_savedFolderSizes;
    std::vector<ImageID> m_savedFolderIds;
    std::vector<InterleavedContainer> m_savedDirContainers;
    std::unordered_map<ImageID, PairedRaw> m_savedFolderPairedRaws;
    int m_savedFolderIndex = -1;
    std::wstring m_savedWatchedDir;
    bool m_documentOnlyScan = false;

    // [Directory Watcher] Background monitoring state
    HWND m_hwnd = nullptr;
    std::wstring m_watchedDir;
    std::atomic<bool> m_playlistReady{ false };
    std::atomic<bool> m_needInitialScan{ false };
    bool m_explorerBound = false;
    int m_explorerIndex = -1;
    mutable int m_explorerCount = 0;
    mutable std::unordered_map<int, std::wstring> m_explorerPathCache;
    mutable GUID m_explorerSortFmtid{};
    mutable DWORD m_explorerSortPid = 0;
    mutable int m_explorerSortDir = 0;
    mutable bool m_hasExplorerSort = false;
    mutable bool m_inExplorerComCall = false;
    HANDLE m_hCancelEvent = nullptr;
    std::thread m_watcherThread;
    std::mutex m_scanResultMutex;
    std::optional<DirectoryScanResult> m_pendingScanResult;
    std::atomic<bool> m_needExplorerBind{ false };
    std::wstring m_initialBindPath;
    std::optional<ExplorerBindResult> m_pendingExplorerBind;
    bool m_bootDeferredHydration = false;

public:
    std::wstring m_archivePath;
};
