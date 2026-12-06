#include "pch.h"
#include "FileNavigator.h"
#include "RatingMetadata.h"
#include "Plugin/PluginHost.h"
#include "ThumbWorkerProtocol.h"
#include <shlobj.h>
#include <exdisp.h>
#include <shobjidl.h>
#include <propkey.h>
#include <wrl/client.h>

extern AppConfig g_config;

// [Directory Watcher] Custom window message posted when background scan completes
// defined in header: constexpr UINT WM_NAVIGATOR_DIR_CHANGED = WM_APP + 50;
constexpr WPARAM NAVIGATOR_EXPLORER_REFRESH = 1;

static bool PathsEqualCi(const std::wstring& a, const std::wstring& b) {
    return !a.empty() && !b.empty() && _wcsicmp(a.c_str(), b.c_str()) == 0;
}

static std::wstring CanonicalFolderPath(const std::wstring& dir) {
    if (dir.empty()) return {};
    std::wstring s;
    wchar_t stackBuf[MAX_PATH];
    const DWORD len = GetFullPathNameW(dir.c_str(), MAX_PATH, stackBuf, nullptr);
    if (len > 0 && len < MAX_PATH) {
        s.assign(stackBuf, len);
    } else if (len >= MAX_PATH) {
        s.resize(len);
        const DWORD len2 = GetFullPathNameW(dir.c_str(), len, s.data(), nullptr);
        s.resize(len2 < len ? len2 : 0);
    } else {
        s = dir;
        std::replace(s.begin(), s.end(), L'/', L'\\');
    }
    while (!s.empty() && (s.back() == L'\\' || s.back() == L'/')) s.pop_back();
    std::transform(s.begin(), s.end(), s.begin(), ::towlower);
    return s;
}

static std::wstring ShellItemFilePath(IShellItem* item) {
    if (!item) return {};
    PWSTR psz = nullptr;
    if (FAILED(item->GetDisplayName(SIGDN_FILESYSPATH, &psz)) || !psz) return {};
    std::wstring path = psz;
    CoTaskMemFree(psz);
    return path;
}

static std::wstring PidlsToPath(PCIDLIST_ABSOLUTE folderPidl, PCUITEMID_CHILD itemPidl) {
    if (!folderPidl || !itemPidl) return {};
    PIDLIST_ABSOLUTE full = ILCombine(folderPidl, itemPidl);
    if (!full) return {};
    Microsoft::WRL::ComPtr<IShellItem> item;
    std::wstring path;
    if (SUCCEEDED(SHCreateItemFromIDList(full, IID_PPV_ARGS(&item))) && item) {
        path = ShellItemFilePath(item.Get());
    }
    ILFree(full);
    return path;
}

struct ScopedExplorerComGuard {
    bool& flag;
    bool acquired = false;
    explicit ScopedExplorerComGuard(bool& f) : flag(f) {
        if (!flag) {
            flag = true;
            acquired = true;
        }
    }
    ~ScopedExplorerComGuard() {
        if (acquired) flag = false;
    }
    ScopedExplorerComGuard(const ScopedExplorerComGuard&) = delete;
    ScopedExplorerComGuard& operator=(const ScopedExplorerComGuard&) = delete;
};

// Live IFolderView for one Explorer window showing `dir`. UI-thread / STA only.
// One Item() call is cheap; never walk the whole view.
struct ExplorerFolderView {
    Microsoft::WRL::ComPtr<IFolderView> view;
    Microsoft::WRL::ComPtr<IShellFolder> shellFolder;
    PIDLIST_ABSOLUTE folderPidl = nullptr;
    int itemCount = 0;

    ExplorerFolderView() = default;
    ~ExplorerFolderView() {
        if (folderPidl) CoTaskMemFree(folderPidl);
    }
    ExplorerFolderView(const ExplorerFolderView&) = delete;
    ExplorerFolderView& operator=(const ExplorerFolderView&) = delete;

    bool Open(const std::wstring& dir) {
        if (dir.empty()) return false;
        const std::wstring target = CanonicalFolderPath(dir);

        Microsoft::WRL::ComPtr<IShellWindows> pShellWindows;
        if (FAILED(CoCreateInstance(CLSID_ShellWindows, nullptr, CLSCTX_ALL,
                                    IID_IShellWindows, (void**)&pShellWindows)) || !pShellWindows) {
            return false;
        }

        long windows = 0;
        pShellWindows->get_Count(&windows);
        for (long i = 0; i < windows; ++i) {
            VARIANT vIndex;
            vIndex.vt = VT_I4;
            vIndex.lVal = i;

            Microsoft::WRL::ComPtr<IDispatch> pDisp;
            if (FAILED(pShellWindows->Item(vIndex, &pDisp)) || !pDisp) continue;

            Microsoft::WRL::ComPtr<IWebBrowser2> pWebBrowser;
            if (FAILED(pDisp.As(&pWebBrowser)) || !pWebBrowser) continue;

            Microsoft::WRL::ComPtr<IServiceProvider> pServiceProvider;
            if (FAILED(pWebBrowser.As(&pServiceProvider)) || !pServiceProvider) continue;

            Microsoft::WRL::ComPtr<IShellBrowser> pShellBrowser;
            if (FAILED(pServiceProvider->QueryService(SID_STopLevelBrowser, IID_PPV_ARGS(&pShellBrowser))) || !pShellBrowser) continue;

            Microsoft::WRL::ComPtr<IShellView> pShellView;
            if (FAILED(pShellBrowser->QueryActiveShellView(&pShellView)) || !pShellView) continue;

            Microsoft::WRL::ComPtr<IFolderView> pFolderView;
            if (FAILED(pShellView.As(&pFolderView)) || !pFolderView) continue;

            Microsoft::WRL::ComPtr<IPersistFolder2> pPersistFolder;
            if (FAILED(pFolderView->GetFolder(IID_PPV_ARGS(&pPersistFolder))) || !pPersistFolder) continue;

            PIDLIST_ABSOLUTE pidlFolder = nullptr;
            if (FAILED(pPersistFolder->GetCurFolder(&pidlFolder)) || !pidlFolder) continue;

            Microsoft::WRL::ComPtr<IShellItem> folderItem;
            std::wstring folderPath;
            if (SUCCEEDED(SHCreateItemFromIDList(pidlFolder, IID_PPV_ARGS(&folderItem))) && folderItem) {
                folderPath = ShellItemFilePath(folderItem.Get());
            }
            if (folderPath.empty()) {
                wchar_t buf[MAX_PATH] = {};
                if (SHGetPathFromIDListW(pidlFolder, buf)) folderPath = buf;
            }
            if (CanonicalFolderPath(folderPath) != target) {
                CoTaskMemFree(pidlFolder);
                continue;
            }

            view = pFolderView;
            folderPidl = pidlFolder;
            pFolderView->GetFolder(IID_PPV_ARGS(&shellFolder));
            pFolderView->ItemCount(SVGIO_ALLVIEW, &itemCount);
            return true;
        }
        return false;
    }

    int FocusedIndex() const {
        if (!view) return -1;
        int index = -1;
        if (FAILED(view->GetFocusedItem(&index))) return -1;
        return index;
    }

    int SelectionMarkedIndex() const {
        if (!view) return -1;
        int index = -1;
        if (FAILED(view->GetSelectionMarkedItem(&index))) return -1;
        return index;
    }

    bool GetSortColumnRaw(SORTCOLUMN& sc) const {
        if (!view) return false;
        Microsoft::WRL::ComPtr<IFolderView2> view2;
        if (FAILED(view.As(&view2)) || !view2) return false;
        return SUCCEEDED(view2->GetSortColumns(&sc, 1));
    }

    std::wstring PathAt(int index) const {
        if (!view || index < 0) return {};
        PITEMID_CHILD pidlItem = nullptr;
        if (FAILED(view->Item(index, &pidlItem)) || !pidlItem) return {};
        std::wstring path = PidlsToPath(folderPidl, pidlItem);
        CoTaskMemFree(pidlItem);
        return path;
    }

    bool GetSortColumn(int& sortOrder, bool& sortDesc) const {
        if (!view) return false;
        Microsoft::WRL::ComPtr<IFolderView2> view2;
        if (FAILED(view.As(&view2)) || !view2) return false;
        SORTCOLUMN sc{};
        if (FAILED(view2->GetSortColumns(&sc, 1))) return false;
        sortDesc = (sc.direction == SORT_DESCENDING);
        const PROPERTYKEY& k = sc.propkey;
        if (k == PKEY_DateModified || k == PKEY_DateCreated || k == PKEY_DateAccessed) {
            sortOrder = 2;
        } else if (k == PKEY_Size) {
            sortOrder = 4;
        } else if (k == PKEY_FileExtension || k == PKEY_ItemType) {
            sortOrder = 5;
        } else if (k == PKEY_Photo_DateTaken || k == PKEY_ItemDate) {
            sortOrder = 3;
        } else {
            sortOrder = 1;
        }
        return true;
    }
};

struct PairPolicyStore {
    std::mutex mutex;
    std::atomic<uint64_t> version{ 0 };
    FileNavigator::RawPairPolicy policy = FileNavigator::RawPairPolicy::Default();
};

// Immortal construct-on-first-use singleton: immune to static destruction order.
static PairPolicyStore& GetPairPolicyStore() noexcept {
    static PairPolicyStore* s_store = new PairPolicyStore();
    return *s_store;
}

void FileNavigator::SyncPairPolicyFromConfig() {
    auto compiled = FileNavigator::RawPairPolicy::FromConfig(
        g_config.PairRawExtensions, g_config.PairRawVerifyMode, g_config.PairRawMultiMatch);
    auto& store = GetPairPolicyStore();
    {
        std::lock_guard<std::mutex> lock(store.mutex);
        store.policy = std::move(compiled);
        store.version.fetch_add(1, std::memory_order_release);
    }
}

static const FileNavigator::RawPairPolicy& CurrentPairPolicy() {
    auto& store = GetPairPolicyStore();
    if (store.version.load(std::memory_order_acquire) == 0) {
        // Lazy init on first call before LoadConfig/SyncPairPolicyFromConfig (e.g. unit tests)
        std::lock_guard<std::mutex> lock(store.mutex);
        if (store.version.load(std::memory_order_relaxed) == 0) {
            store.policy = FileNavigator::RawPairPolicy::FromConfig(
                g_config.PairRawExtensions, g_config.PairRawVerifyMode, g_config.PairRawMultiMatch);
            store.version.store(1, std::memory_order_release);
        }
    }

    thread_local uint64_t s_localVer = 0;
    thread_local FileNavigator::RawPairPolicy s_localPolicy;

    const uint64_t curVer = store.version.load(std::memory_order_acquire);
    if (s_localVer != curVer) {
        std::lock_guard<std::mutex> lock(store.mutex);
        s_localPolicy = store.policy;
        s_localVer = store.version.load(std::memory_order_relaxed);
    }
    return s_localPolicy;
}

// Single-syscall directory lookup for a paired rendered sibling matching a RAW file.
// Verifies rawCount == 1 in the same pass so behavior matches ApplyRawJpegPairing identically.
static std::wstring UniqueRenderedSibling(const std::wstring& rawPath,
                                          const FileNavigator::RawPairPolicy& policy) {
    if (policy.Empty() || !QuickView::IsRawPath(rawPath)) return {};
    const std::wstring_view targetStem = QuickView::StemView(rawPath);
    if (targetStem.empty()) return {};

    const std::wstring_view dir = QuickView::ParentPathView(rawPath);
    std::wstring dirPrefix(dir);
    if (!dirPrefix.empty() && dirPrefix.back() != L'\\' && dirPrefix.back() != L'/') {
        dirPrefix.push_back(L'\\');
    }

    std::wstring pattern;
    pattern.reserve(dirPrefix.size() + targetStem.size() + 2);
    pattern.append(dirPrefix);
    pattern.append(targetStem);
    pattern.append(L".*");
    WIN32_FIND_DATAW ffd{};
    HANDLE hFind = FindFirstFileExW(pattern.c_str(), FindExInfoBasic, &ffd, FindExSearchNameMatch, nullptr, 0);
    if (hFind == INVALID_HANDLE_VALUE) return {};

    std::wstring bestPath;
    int bestPriority = (std::numeric_limits<int>::max)();
    int rawCount = 0;
    int renderedCount = 0;
    do {
        if (ffd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        const std::wstring_view fname(ffd.cFileName);
        const std::wstring_view ext = QuickView::ExtensionOf(fname);
        const bool isRaw = QuickView::IsRawExtension(ext);
        const bool isRendered = !isRaw && policy.MatchesRendered(ext);
        if (!isRaw && !isRendered) continue;

        // Verify exact stem match to guard against 8.3 short-name matches
        const size_t stemLen = fname.size() - ext.size();
        if (stemLen != targetStem.size() || _wcsnicmp(fname.data(), targetStem.data(), stemLen) != 0) continue;

        if (isRaw) {
            ++rawCount;
            if (rawCount > 1) break;
        } else {
            ++renderedCount;
            if (policy.multiMatchMode == FileNavigator::PairMultiMatchMode::StrictSingle) {
                if (renderedCount > 1) break;
                bestPath = dirPrefix;
                bestPath.append(fname);
            } else {
                const int prio = policy.PriorityOf(ext);
                std::wstring cand = dirPrefix;
                cand.append(fname);
                if (bestPath.empty() || prio < bestPriority ||
                    (prio == bestPriority && _wcsicmp(cand.c_str(), bestPath.c_str()) < 0)) {
                    bestPriority = prio;
                    bestPath = std::move(cand);
                }
            }
        }
    } while (FindNextFileW(hFind, &ffd));
    FindClose(hFind);

    if (rawCount != 1) return {};
    if (policy.multiMatchMode == FileNavigator::PairMultiMatchMode::StrictSingle && renderedCount != 1) {
        return {};
    }
    return bestPath;
}

// Single-syscall directory lookup for a unique paired RAW sibling matching a rendered image.
// Evaluates both RAW and rendered siblings in the same FindFirstFileExW pass so the winner
// matches ApplyRawJpegPairing identically without a second filesystem syscall.
static std::wstring UniqueRawSibling(const std::wstring& renderedPath,
                                     const FileNavigator::RawPairPolicy& policy,
                                     uintmax_t* outRawSize = nullptr) {
    if (policy.Empty() || !policy.MatchesRendered(QuickView::ExtensionOf(renderedPath))) return {};
    const std::wstring_view targetStem = QuickView::StemView(renderedPath);
    if (targetStem.empty()) return {};

    const std::wstring_view dir = QuickView::ParentPathView(renderedPath);
    std::wstring dirPrefix(dir);
    if (!dirPrefix.empty() && dirPrefix.back() != L'\\' && dirPrefix.back() != L'/') {
        dirPrefix.push_back(L'\\');
    }

    std::wstring pattern;
    pattern.reserve(dirPrefix.size() + targetStem.size() + 2);
    pattern.append(dirPrefix);
    pattern.append(targetStem);
    pattern.append(L".*");
    WIN32_FIND_DATAW ffd{};
    HANDLE hFind = FindFirstFileExW(pattern.c_str(), FindExInfoBasic, &ffd, FindExSearchNameMatch, nullptr, 0);
    if (hFind == INVALID_HANDLE_VALUE) return {};

    std::wstring foundRaw;
    uintmax_t foundRawSize = 0;
    int rawCount = 0;

    std::wstring bestRendered;
    int bestRenderedPrio = (std::numeric_limits<int>::max)();
    int renderedCount = 0;

    do {
        if (ffd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        const std::wstring_view fname(ffd.cFileName);
        const std::wstring_view ext = QuickView::ExtensionOf(fname);
        const bool isRaw = QuickView::IsRawExtension(ext);
        const bool isRendered = !isRaw && policy.MatchesRendered(ext);
        if (!isRaw && !isRendered) continue;

        // Verify exact stem match to guard against 8.3 short-name matches
        const size_t stemLen = fname.size() - ext.size();
        if (stemLen != targetStem.size() || _wcsnicmp(fname.data(), targetStem.data(), stemLen) != 0) continue;

        if (isRaw) {
            ++rawCount;
            if (rawCount > 1) break;
            foundRaw = dirPrefix;
            foundRaw.append(fname);
            foundRawSize = (static_cast<uintmax_t>(ffd.nFileSizeHigh) << 32) | ffd.nFileSizeLow;
        } else {
            ++renderedCount;
            if (policy.multiMatchMode == FileNavigator::PairMultiMatchMode::StrictSingle) {
                if (renderedCount > 1) break;
                bestRendered = dirPrefix;
                bestRendered.append(fname);
            } else {
                const int prio = policy.PriorityOf(ext);
                std::wstring cand = dirPrefix;
                cand.append(fname);
                if (bestRendered.empty() || prio < bestRenderedPrio ||
                    (prio == bestRenderedPrio && _wcsicmp(cand.c_str(), bestRendered.c_str()) < 0)) {
                    bestRenderedPrio = prio;
                    bestRendered = std::move(cand);
                }
            }
        }
    } while (FindNextFileW(hFind, &ffd));
    FindClose(hFind);

    if (rawCount != 1) return {};
    if (policy.multiMatchMode == FileNavigator::PairMultiMatchMode::StrictSingle) {
        if (renderedCount != 1) return {};
    } else if (renderedCount < 1) {
        return {};
    }
    if (!PathsEqualCi(bestRendered, renderedPath)) return {};
    if (outRawSize) *outRawSize = foundRawSize;
    return foundRaw;
}

static bool PathIsSameShot(const std::wstring& a, const std::wstring& b) {
    if (PathsEqualCi(a, b)) return true;
    if (a.empty() || b.empty()) return false;
    const auto& policy = CurrentPairPolicy();
    return PathsEqualCi(UniqueRenderedSibling(a, policy), b)
        || PathsEqualCi(a, UniqueRenderedSibling(b, policy));
}

static int LocatePathInView(const ExplorerFolderView& view, const std::wstring& path, bool allowWalk) {
    if (path.empty() || !view.view) return -1;
    auto matches = [&](int idx) {
        return idx >= 0 && PathIsSameShot(view.PathAt(idx), path);
    };
    const int mark = view.SelectionMarkedIndex();
    if (matches(mark)) return mark;
    const int focus = view.FocusedIndex();
    if (matches(focus)) return focus;
    if (!allowWalk) return -1;
    for (int i = 0; i < view.itemCount; ++i) {
        if (matches(i)) return i;
    }
    return -1;
}

// STA-thread-safe probe that extracts POD cursor state without mutating FileNavigator members
static bool ProbeExplorerView(const std::wstring& dir, const std::wstring& openedPath, const std::wstring& fallbackPath, FileNavigator::ExplorerBindResult& outRes) {
    outRes = {};
    if (dir.empty() || (openedPath.empty() && fallbackPath.empty())) return false;

    ExplorerFolderView view;
    if (!view.Open(dir) || view.itemCount <= 0) return false;

    int idx = LocatePathInView(view, openedPath, false);
    if (idx < 0 && !fallbackPath.empty() && fallbackPath != openedPath) {
        idx = LocatePathInView(view, fallbackPath, false);
    }
    if (idx < 0) return false;

    outRes.bound = true;
    outRes.index = idx;
    outRes.count = view.itemCount;
    outRes.openedPath = !openedPath.empty() ? openedPath : fallbackPath;
    SORTCOLUMN sc{};
    if (view.GetSortColumnRaw(sc)) {
        outRes.sortFmtid = sc.propkey.fmtid;
        outRes.sortPid = sc.propkey.pid;
        outRes.sortDir = (int)sc.direction;
        outRes.hasSort = true;
    }

    // Pre-fetch neighbor paths [idx - 2, idx + 2] on this STA thread to avoid UI-thread COM re-queries during prefetching
    const int minPrefetch = (std::max)(0, idx - 2);
    const int maxPrefetch = (std::min)(view.itemCount - 1, idx + 2);
    outRes.prefetchedPaths.reserve(static_cast<size_t>(maxPrefetch - minPrefetch + 1));
    for (int i = minPrefetch; i <= maxPrefetch; ++i) {
        if (i == idx) continue;
        std::wstring p = view.PathAt(i);
        if (!p.empty()) {
            outRes.prefetchedPaths.emplace_back(i, std::move(p));
        }
    }
    return true;
}

void FileNavigator::Initialize(const std::wstring& currentPath, HWND hwnd, bool deferFolderScan) {
    if (hwnd) m_hwnd = hwnd;

    std::wstring archivePart;
    size_t vfsIndex = (size_t)-1;
    bool isVfsInput = ParseVirtualPath(currentPath, archivePart, vfsIndex);

    const std::wstring& targetPathStr = isVfsInput ? archivePart : currentPath;
    const DWORD targetAttrs = GetFileAttributesW(targetPathStr.c_str());
    if (targetAttrs == INVALID_FILE_ATTRIBUTES) return;

    const bool isDirectory = (targetAttrs & FILE_ATTRIBUTE_DIRECTORY) != 0;

    // If a directory is passed in, scan it directly. Otherwise scan the parent directory.
    const std::wstring dirStr = isDirectory ? targetPathStr : std::wstring(QuickView::ParentPathView(targetPathStr));
    if (dirStr.empty()) return;

    const bool isArchive = !isDirectory && QuickView::IsArchiveExtension(QuickView::ExtensionOf(targetPathStr));
    const std::wstring_view targetExt = QuickView::ExtensionOf(targetPathStr);
    const bool isDocument = !isDirectory && (QuickView::IsDocumentExtension(targetExt) ||
        QuickView::PluginHost::Instance().IsPluginDocumentExtension(targetExt));

    // Same folder, scan already running or finished: retarget without
    // tearing down the watcher (opening another file in a 40k folder).
    if (deferFolderScan && hwnd && !isDirectory && !isArchive && !isVfsInput
        && m_watcherThread.joinable()
        && !m_watchedDir.empty() && _wcsicmp(dirStr.c_str(), m_watchedDir.c_str()) == 0) {
        if (TrySelectExisting(targetPathStr)) return;
        if (!m_playlistReady) {
            SeedOpenedFile(targetPathStr);
            if (g_runtime.SortOrder == 0 && TryBindExplorer(dirStr, CurrentVisiblePath())) {
                m_needInitialScan = false;
            } else {
                ClearExplorerCursor();
                EnsureMaterialized();
            }
            return;
        }
    }

    // Stop existing watcher and pair verification before mutating state
    StopPairVerification();
    StopDirectoryWatcher();
    m_bootDeferredHydration = false;

    // VFS State Teardown
    m_archive.reset();
    m_archivePath.clear();
    m_bookModeActive = false;
    m_savedFromArchive = false;
    m_documentOnlyScan = false;
    m_bookHostPath.clear();
    m_savedFolderFiles.clear();
    m_savedFolderSizes.clear();
    m_savedFolderIds.clear();
    m_savedDirContainers.clear();
    m_savedFolderPairedRaws.clear();
    m_savedFolderIndex = -1;
    m_savedWatchedDir.clear();

    m_files.clear();
    m_sizes.clear();
    m_ids.clear();
    m_dirContainers.clear();
    m_pairedRaws.clear();
    m_currentIndex = -1;
    m_playlistReady = false;
    ClearExplorerCursor();

    // [RAW+JPEG Pairing] Verification results belong to one folder
    {
        if (_wcsicmp(dirStr.c_str(), m_verifyDir.c_str()) != 0) {
            std::lock_guard<std::mutex> lock(m_verifyMutex);
            m_verifyDone.clear();
            m_verifyUnpaired.clear();
            m_verifyDir = dirStr;
        }
    }

    if (isArchive) {
        // Load from Archive VFS
        m_archivePath = targetPathStr;
        m_bookModeActive = true;
        m_bookHostPath = targetPathStr;
        const std::wstring_view archExt = QuickView::ExtensionOf(targetPathStr);
        if (QuickView::ExtEqualsIgnoreCase(archExt, L".cbr") || QuickView::ExtEqualsIgnoreCase(archExt, L".rar")) {
            m_archive = std::make_unique<QuickView::RarArchive>(m_archivePath);
        } else {
            m_archive = std::make_unique<QuickView::ZipArchive>(m_archivePath);
        }

        if (m_archive && m_archive->IsValid()) {
            size_t numEntries = m_archive->GetEntryCount();
            for (size_t i = 0; i < numEntries; ++i) {
                const QuickView::ArchiveEntry& entry = m_archive->GetEntry(i);
                // Zero-allocation extension check using string_view
                std::string_view nameView = m_archive->GetEntryNameView(i);
                
                const size_t lastDot = nameView.find_last_of('.');
                const size_t lastSep = nameView.find_last_of("/\\");
                if (lastDot != std::string_view::npos && (lastSep == std::string_view::npos || lastSep < lastDot)) {
                    const std::string_view extUtf8 = nameView.substr(lastDot);

                    // Fast ASCII to wide lower-case conversion for extension
                    std::wstring ext;
                    ext.reserve(extUtf8.length());
                    for (char c : extUtf8) {
                        ext.push_back(QuickView::ToLowerAscii(static_cast<wchar_t>(static_cast<uint8_t>(c))));
                    }

                    // Exclude nested archives and include plugin image extensions (consistent with PickEdgeImageInArchive)
                    if (QuickView::IsPlaylistImageExtension(ext) ||
                        QuickView::PluginHost::Instance().IsPluginImageExtension(ext)) {
                        std::wstring name = m_archive->GetEntryName(i);
                        std::wstring virtualPath = m_archivePath + L"|" + std::to_wstring(i) + L"|" + name;
                        m_files.push_back(std::move(virtualPath));
                        m_sizes.push_back(entry.uncompSize);
                    }
                }
            }
        }
    } else if (isDocument) {
        // Explicit document open (.pdf/.ai): never mix into normal image folder scans
        SeedOpenedFile(targetPathStr);
        m_playlistReady = true;
        m_documentOnlyScan = false;
        m_savedFromArchive = false;
        m_bookHostPath = targetPathStr;
        return;
    } else if (deferFolderScan && hwnd && !isDirectory) {
        SeedOpenedFile(currentPath);
        // Never block the UI thread on cross-process Explorer COM RPC; WatcherThreadProc handles both Explorer probe and fallback scan
        m_initialBindPath = CurrentVisiblePath();
        m_needExplorerBind = (g_runtime.SortOrder == 0);
        m_needInitialScan = !m_needExplorerBind.load();
        StartDirectoryWatcher(dirStr);
        StartPairVerification();
        return;
    }

    std::vector<SortEntry> entries;
    std::vector<SortEntry> containerEntries;
    if (isArchive) {
        entries.reserve(m_files.size());
        const uint64_t archiveTime = QuickView::QueryFileLastWriteTicks(targetPathStr.c_str());
        for (size_t i = 0; i < m_files.size(); ++i) {
            SortEntry e;
            e.p = m_files[i];
            e.s = m_sizes[i];
            e.m = archiveTime;
            const std::wstring_view ext = QuickView::ExtensionOf(e.p);
            e.t.reserve(ext.size());
            for (wchar_t c : ext) {
                e.t.push_back(QuickView::ToLowerAscii(c));
            }
            entries.push_back(std::move(e));
        }
    } else if (!CollectFolderEntries(dirStr, entries, &containerEntries)) {
        return;
    }

    int sortOrder = g_runtime.SortOrder;
    bool sortDesc = g_runtime.SortDescending;

    if (m_archive && m_archive->IsValid() && g_config.SortArchivesByNameAscending) {
        sortOrder = 1;      // Force sort by Name
        sortDesc = false;   // Force Ascending
    } else if (sortOrder == 0 && !isArchive) {
        ResolveSortParamsGuarded(dirStr, sortOrder, sortDesc);
    }

    if (sortOrder == 3 && !isArchive) {
        for (auto& e : entries) {
            // easyexif only parses JPEG; skip non-JPEG files to avoid redundant 64KB reads
            const std::wstring_view ext = QuickView::ExtensionOf(e.p);
            if (!QuickView::ExtEqualsIgnoreCase(ext, L".jpg") &&
                !QuickView::ExtEqualsIgnoreCase(ext, L".jpeg") &&
                !QuickView::ExtEqualsIgnoreCase(ext, L".jpe") &&
                !QuickView::ExtEqualsIgnoreCase(ext, L".jfif")) {
                continue;
            }
            FILE* fp = nullptr;
            _wfopen_s(&fp, e.p.c_str(), L"rb");
            if (!fp) continue;
            unsigned char buf[65536];
            size_t bytes = fread(buf, 1, sizeof(buf), fp);
            fclose(fp);
            if (bytes == 0) continue;
            easyexif::EXIFInfo info;
            if (info.parseFrom(buf, (unsigned)bytes) == PARSE_EXIF_SUCCESS) {
                e.exifDate = info.DateTimeOriginal;
            }
        }
    }

    SortEntries(entries, sortOrder, sortDesc);

    // [RAW+JPEG Pairing] Fold same-name RAW + rendered pairs (real folders
    // only; archives are never paired)
    m_pairedRaws.clear();
    if (g_config.PairRawJpeg && !m_archive) {
        SyncPairPolicyFromConfig();
        std::unordered_set<ImageID> skip;
        {
            std::lock_guard<std::mutex> lock(m_verifyMutex);
            skip = m_verifyUnpaired;
        }
        ApplyRawJpegPairing(entries, m_pairedRaws, skip.empty() ? nullptr : &skip, CurrentPairPolicy());
    }

    if (!containerEntries.empty()) {
        SortEntries(containerEntries, sortOrder, sortDesc);
        m_dirContainers = BuildInterleavedContainers(entries, containerEntries, sortOrder, sortDesc);
    }

    // Write back
    m_files.clear();
    m_sizes.clear();
    m_files.reserve(entries.size());
    m_sizes.reserve(entries.size());
    for (auto& e : entries) {
        m_files.push_back(std::move(e.p));
        m_sizes.push_back(e.s);
    }
    
    // [ImageID] Compute stable hash IDs for all files
    m_ids.clear();
    m_ids.reserve(m_files.size());
    for (const auto& f : m_files) {
        m_ids.push_back(ComputePathHash(f));
    }


    // Find current index
    if (!isDirectory) {
        const std::wstring& currentFull = currentPath;

        // Fix initial page load for Archive VFS
        if (m_archive && m_archive->IsValid() && !isVfsInput && currentFull == m_archivePath) {
            if (!m_files.empty()) {
                m_currentIndex = 0; // Default to first page in archive
            }
        } else {
            for (size_t i = 0; i < m_files.size(); ++i) {
                if (_wcsicmp(m_files[i].c_str(), currentFull.c_str()) == 0) {
                    m_currentIndex = (int)i;
                    break;
                }
            }

            // [RAW+JPEG Pairing] The opened file may be a RAW folded behind
            // its rendered sibling -- land on the pair instead.
            if (m_currentIndex < 0 && !m_pairedRaws.empty()) {
                for (const auto& [renderedId, raw] : m_pairedRaws) {
                    if (_wcsicmp(raw.path.c_str(), currentFull.c_str()) == 0) {
                        for (size_t i = 0; i < m_ids.size(); ++i) {
                            if (m_ids[i] == renderedId) {
                                m_currentIndex = (int)i;
                                break;
                            }
                        }
                        break;
                    }
                }
            }
        }
    }

    m_playlistReady = true;
    m_needInitialScan = false;

    // [Directory Watcher] Start monitoring for non-VFS real directories
    if (!m_archive && m_hwnd) {
        if (!dirStr.empty()) {
            StartDirectoryWatcher(dirStr);
        }
    }

    // [RAW+JPEG Pairing] Kick off capture-time verification for fresh pairs
    StartPairVerification();
}

void FileNavigator::InitializeForBoot(const std::wstring& currentPath, HWND hwnd) {
    if (hwnd) m_hwnd = hwnd;

    std::wstring archivePart;
    size_t vfsIndex = (size_t)-1;
    bool isVfsInput = ParseVirtualPath(currentPath, archivePart, vfsIndex);

    const std::wstring& targetPathStr = isVfsInput ? archivePart : currentPath;
    const DWORD targetAttrs = GetFileAttributesW(targetPathStr.c_str());
    if (targetAttrs == INVALID_FILE_ATTRIBUTES || (targetAttrs & FILE_ATTRIBUTE_DIRECTORY) != 0) return;

    const std::wstring dirStr(QuickView::ParentPathView(targetPathStr));
    if (dirStr.empty()) return;

    const std::wstring_view bootExt = QuickView::ExtensionOf(targetPathStr);
    if (QuickView::IsArchiveExtension(bootExt) ||
        QuickView::IsDocumentExtension(bootExt) ||
        QuickView::PluginHost::Instance().IsPluginDocumentExtension(bootExt)) {
        Initialize(currentPath, hwnd, false);
        return;
    }

    StopPairVerification();
    StopDirectoryWatcher();

    m_archive.reset();
    m_archivePath.clear();
    m_files.clear();
    m_sizes.clear();
    m_ids.clear();
    m_dirContainers.clear();
    m_pairedRaws.clear();
    m_currentIndex = -1;
    m_playlistReady = false;
    ClearExplorerCursor();

    m_watchedDir = dirStr;

    // Fast zero-cost in-memory seed (skips all Explorer COM bindings and disk scans)
    SeedOpenedFile(currentPath);
    m_needInitialScan = true;
    m_bootDeferredHydration = true;
}

void FileNavigator::HydrateBootNavigator() {
    if (!m_bootDeferredHydration) return;
    m_bootDeferredHydration = false;

    if (m_watchedDir.empty()) return;

    // Dispatch Explorer binding & fallback directory scan strictly on the background STA watcher thread
    m_initialBindPath = CurrentVisiblePath();
    m_needExplorerBind = (g_runtime.SortOrder == 0);
    m_needInitialScan = !m_needExplorerBind.load();
    StartDirectoryWatcher(m_watchedDir);
    StartPairVerification();
}

std::wstring FileNavigator::Next(bool /*unused*/) {
    if (m_bootDeferredHydration) {
        HydrateBootNavigator();
    }
    if (!m_playlistReady && !UsingExplorerCursor() && !m_watchedDir.empty() && !m_archive && m_files.size() <= 1) {
        // User navigated before background Explorer bind / initial directory scan landed
        EnsureMaterialized();
    }
    if (UsingExplorerCursor() || (g_runtime.SortOrder == 0 && !m_archive && !m_watchedDir.empty())) {
        std::wstring stepPath;
        bool handledByExplorer = false;
        bool needMaterializeFallback = false;
        {
            ScopedExplorerComGuard comGuard(m_inExplorerComCall);
            if (!comGuard.acquired) {
                if (UsingExplorerCursor()) return L"";
            } else {
                ExplorerFolderView view;
                if (view.Open(m_watchedDir) && view.itemCount > 0) {
                    if (g_runtime.SortOrder == 0) {
                        SyncExplorerCursorWithView(view, true);
                    }
                    if (UsingExplorerCursor()) {
                        handledByExplorer = true;
                        stepPath = ExplorerStepWithView(view, +1);
                        if (!UsingExplorerCursor()) {
                            handledByExplorer = false;
                            needMaterializeFallback = true;
                        }
                    }
                } else if (UsingExplorerCursor()) {
                    ClearExplorerCursor();
                    needMaterializeFallback = true;
                }
            }
        }
        if (handledByExplorer) {
            if (stepPath.empty()) {
                if (g_runtime.NavTraverse) {
                    std::wstring nextFolderImg = FindAdjacentFolderImage(true);
                    if (!nextFolderImg.empty()) {
                        m_crossFolderMessage = FormatCrossFolderMessage(true, nextFolderImg);
                        return nextFolderImg;
                    }
                }
                if (g_runtime.NavCrossSibling) {
                    std::wstring nextSiblingImg = FindAdjacentSiblingFolderWithEdge(true, /*wantLastImage=*/false);
                    if (!nextSiblingImg.empty()) {
                        return nextSiblingImg;
                    }
                }
            }
            return stepPath;
        }
        if (needMaterializeFallback) {
            EnsureMaterialized();
        }
    }

    if (m_files.empty()) return L"";

    // Traverse across containers:
    // - At playlist boundary: step into trailing child container (NavTraverse) or next sibling folder (NavCrossSibling)
    // - Between files: zero-I/O O(log C) slot check against containers discovered during folder scan
    if (g_runtime.NavTraverse) {
        std::wstring nextFolderImg;
        if (m_currentIndex >= (int)m_files.size() - 1) {
            nextFolderImg = FindAdjacentFolderImage(true);
        } else if (!m_dirContainers.empty()) {
            nextFolderImg = FindContainerBetweenFiles(m_currentIndex, m_currentIndex + 1, true);
        }
        if (!nextFolderImg.empty()) {
            m_crossFolderMessage = FormatCrossFolderMessage(true, nextFolderImg);
            return nextFolderImg;
        }
    }

    if (g_runtime.NavCrossSibling && m_currentIndex >= (int)m_files.size() - 1) {
        std::wstring nextSiblingImg = FindAdjacentSiblingFolderWithEdge(true, /*wantLastImage=*/false);
        if (!nextSiblingImg.empty()) {
            return nextSiblingImg;
        }
    }

    // Wrap around or stop at end
    if (m_currentIndex + 1 >= (int)m_files.size()) {
        if (g_runtime.NavLoop) {
            m_hitEnd = true;
            m_currentIndex = 0;
            return m_files[0];
        }
        m_hitEnd = true;
        return L"";
    }

    m_hitEnd = false;
    m_currentIndex++;
    return m_files[m_currentIndex];
}

std::wstring FileNavigator::Previous(bool /*unused*/) {
    if (m_bootDeferredHydration) {
        HydrateBootNavigator();
    }
    if (!m_playlistReady && !UsingExplorerCursor() && !m_watchedDir.empty() && !m_archive && m_files.size() <= 1) {
        EnsureMaterialized();
    }
    if (UsingExplorerCursor() || (g_runtime.SortOrder == 0 && !m_archive && !m_watchedDir.empty())) {
        std::wstring stepPath;
        bool handledByExplorer = false;
        bool needMaterializeFallback = false;
        {
            ScopedExplorerComGuard comGuard(m_inExplorerComCall);
            if (!comGuard.acquired) {
                if (UsingExplorerCursor()) return L"";
            } else {
                ExplorerFolderView view;
                if (view.Open(m_watchedDir) && view.itemCount > 0) {
                    if (g_runtime.SortOrder == 0) {
                        SyncExplorerCursorWithView(view, true);
                    }
                    if (UsingExplorerCursor()) {
                        handledByExplorer = true;
                        stepPath = ExplorerStepWithView(view, -1);
                        if (!UsingExplorerCursor()) {
                            handledByExplorer = false;
                            needMaterializeFallback = true;
                        }
                    }
                } else if (UsingExplorerCursor()) {
                    ClearExplorerCursor();
                    needMaterializeFallback = true;
                }
            }
        }
        if (handledByExplorer) {
            if (stepPath.empty()) {
                if (g_runtime.NavTraverse) {
                    std::wstring prevFolderImg = FindAdjacentFolderImage(false);
                    if (!prevFolderImg.empty()) {
                        m_crossFolderMessage = FormatCrossFolderMessage(false, prevFolderImg);
                        return prevFolderImg;
                    }
                }
                if (g_runtime.NavCrossSibling) {
                    std::wstring prevSiblingImg = FindAdjacentSiblingFolderWithEdge(false, /*wantLastImage=*/true);
                    if (!prevSiblingImg.empty()) {
                        return prevSiblingImg;
                    }
                }
            }
            return stepPath;
        }
        if (needMaterializeFallback) {
            EnsureMaterialized();
        }
    }

    if (m_files.empty()) return L"";

    // Traverse across containers:
    // - At playlist boundary: step into leading child container (NavTraverse) or previous sibling folder (NavCrossSibling)
    // - Between files: zero-I/O O(log C) slot check against containers discovered during folder scan
    if (g_runtime.NavTraverse) {
        std::wstring prevFolderImg;
        if (m_currentIndex <= 0) {
            prevFolderImg = FindAdjacentFolderImage(false);
        } else if (!m_dirContainers.empty()) {
            prevFolderImg = FindContainerBetweenFiles(m_currentIndex, m_currentIndex - 1, false);
        }
        if (!prevFolderImg.empty()) {
            m_crossFolderMessage = FormatCrossFolderMessage(false, prevFolderImg);
            return prevFolderImg;
        }
    }

    if (g_runtime.NavCrossSibling && m_currentIndex <= 0) {
        std::wstring prevSiblingImg = FindAdjacentSiblingFolderWithEdge(false, /*wantLastImage=*/true);
        if (!prevSiblingImg.empty()) {
            return prevSiblingImg;
        }
    }

    if (m_currentIndex <= 0) {
        if (g_runtime.NavLoop) {
            m_hitEnd = true; // Signal OSD
            m_currentIndex = (int)m_files.size() - 1;
            return m_files[m_currentIndex];
        } else {
            m_hitEnd = true;
            return L"";
        }
    }

    m_hitEnd = false;
    m_currentIndex--;
    return m_files[m_currentIndex];
}

std::wstring FileNavigator::First() {
    if (UsingExplorerCursor() || (g_runtime.SortOrder == 0 && !m_archive && !m_watchedDir.empty())) {
        std::wstring path;
        bool handledByExplorer = false;
        bool needMaterializeFallback = false;
        {
            ScopedExplorerComGuard comGuard(m_inExplorerComCall);
            if (!comGuard.acquired) {
                if (UsingExplorerCursor()) return L"";
            } else {
                ExplorerFolderView view;
                if (view.Open(m_watchedDir) && view.itemCount > 0) {
                    if (g_runtime.SortOrder == 0) {
                        SyncExplorerCursorWithView(view, true);
                    }
                    if (UsingExplorerCursor()) {
                        handledByExplorer = true;
                        const int saved = m_explorerIndex;
                        m_explorerIndex = -1;
                        path = ExplorerStepWithView(view, +1);
                        if (!UsingExplorerCursor()) {
                            handledByExplorer = false;
                            needMaterializeFallback = true;
                        } else if (path.empty()) {
                            m_explorerIndex = saved;
                            m_currentIndex = saved;
                        }
                    }
                } else if (UsingExplorerCursor()) {
                    ClearExplorerCursor();
                    needMaterializeFallback = true;
                }
            }
        }
        if (handledByExplorer) return path;
        if (needMaterializeFallback) EnsureMaterialized();
    }
    if (m_files.empty()) return L"";
    m_hitEnd = false;
    m_currentIndex = 0;
    return m_files[m_currentIndex];
}

std::wstring FileNavigator::Last() {
    if (UsingExplorerCursor() || (g_runtime.SortOrder == 0 && !m_archive && !m_watchedDir.empty())) {
        std::wstring path;
        bool handledByExplorer = false;
        bool needMaterializeFallback = false;
        {
            ScopedExplorerComGuard comGuard(m_inExplorerComCall);
            if (!comGuard.acquired) {
                if (UsingExplorerCursor()) return L"";
            } else {
                ExplorerFolderView view;
                if (view.Open(m_watchedDir) && view.itemCount > 0) {
                    if (g_runtime.SortOrder == 0) {
                        SyncExplorerCursorWithView(view, true);
                    }
                    if (UsingExplorerCursor()) {
                        handledByExplorer = true;
                        const int saved = m_explorerIndex;
                        m_explorerIndex = view.itemCount;
                        path = ExplorerStepWithView(view, -1);
                        if (!UsingExplorerCursor()) {
                            handledByExplorer = false;
                            needMaterializeFallback = true;
                        } else if (path.empty()) {
                            m_explorerIndex = saved;
                            m_currentIndex = saved;
                        }
                    }
                } else if (UsingExplorerCursor()) {
                    ClearExplorerCursor();
                    needMaterializeFallback = true;
                }
            }
        }
        if (handledByExplorer) return path;
        if (needMaterializeFallback) EnsureMaterialized();
    }
    if (m_files.empty()) return L"";
    m_hitEnd = false;
    m_currentIndex = (int)m_files.size() - 1;
    return m_files[m_currentIndex];
}

std::wstring FileNavigator::GetCrossFolderMessage() {
    std::wstring msg = m_crossFolderMessage;
    m_crossFolderMessage.clear(); // Consume
    return msg;
}

std::wstring FileNavigator::PeekNext() const {
    if (UsingExplorerCursor() || (g_runtime.SortOrder == 0 && !m_archive && !m_watchedDir.empty())) {
        ScopedExplorerComGuard comGuard(m_inExplorerComCall);
        if (comGuard.acquired) {
            ExplorerFolderView view;
            if (view.Open(m_watchedDir) && view.itemCount > 0) {
                if (g_runtime.SortOrder == 0) {
                    const_cast<FileNavigator*>(this)->SyncExplorerCursorWithView(view, false);
                }
                if (UsingExplorerCursor()) {
                    const int next = FindExplorerNeighborWithView(view, +1);
                    if (next < 0) return L"";
                    auto it = m_explorerPathCache.find(next);
                    if (it == m_explorerPathCache.end()) return L"";
                    if (g_config.PairRawJpeg) {
                        const std::wstring rendered = UniqueRenderedSibling(it->second, CurrentPairPolicy());
                        if (!rendered.empty()) {
                            const ImageID rid = ComputePathHash(rendered);
                            std::lock_guard<std::mutex> lock(m_verifyMutex);
                            if (m_verifyUnpaired.find(rid) == m_verifyUnpaired.end()) {
                                return rendered;
                            }
                        }
                    }
                    return it->second;
                }
            }
        }
        if (UsingExplorerCursor()) return L"";
    }
    if (m_files.empty()) return L"";
    size_t nextIdx = (m_currentIndex + 1) % m_files.size();
    return m_files[nextIdx];
}

std::wstring FileNavigator::PeekPrevious() const {
    if (UsingExplorerCursor() || (g_runtime.SortOrder == 0 && !m_archive && !m_watchedDir.empty())) {
        ScopedExplorerComGuard comGuard(m_inExplorerComCall);
        if (comGuard.acquired) {
            ExplorerFolderView view;
            if (view.Open(m_watchedDir) && view.itemCount > 0) {
                if (g_runtime.SortOrder == 0) {
                    const_cast<FileNavigator*>(this)->SyncExplorerCursorWithView(view, false);
                }
                if (UsingExplorerCursor()) {
                    const int prev = FindExplorerNeighborWithView(view, -1);
                    if (prev < 0) return L"";
                    auto it = m_explorerPathCache.find(prev);
                    if (it == m_explorerPathCache.end()) return L"";
                    if (g_config.PairRawJpeg) {
                        const std::wstring rendered = UniqueRenderedSibling(it->second, CurrentPairPolicy());
                        if (!rendered.empty()) {
                            const ImageID rid = ComputePathHash(rendered);
                            std::lock_guard<std::mutex> lock(m_verifyMutex);
                            if (m_verifyUnpaired.find(rid) == m_verifyUnpaired.end()) {
                                return rendered;
                            }
                        }
                    }
                    return it->second;
                }
            }
        }
        if (UsingExplorerCursor()) return L"";
    }
    if (m_files.empty()) return L"";
    size_t prevIdx = (m_currentIndex - 1 + m_files.size()) % m_files.size();
    return m_files[prevIdx];
}

void FileNavigator::Refresh() {
    const std::wstring path = CurrentVisiblePath();
    if (path.empty()) return;
    const uintmax_t sz = QuickView::QueryFileSize(path.c_str());
    if (UsingExplorerCursor()) {
        if (!m_sizes.empty()) m_sizes[0] = sz;
        return;
    }
    if (m_currentIndex >= 0 && m_currentIndex < (int)m_sizes.size()) {
        m_sizes[m_currentIndex] = sz;
    }
}

void FileNavigator::SetIndex(int index) {
    if (UsingExplorerCursor()) {
        if (index < 0 || index >= m_explorerCount) return;
        m_explorerIndex = index;
        m_currentIndex = index;
        m_hitEnd = false;
        std::wstring path = GetFile(index);
        if (!path.empty()) AdoptCurrentFile(path);
        return;
    }
    if (index >= 0 && index < (int)m_files.size()) {
        m_currentIndex = index;
        m_hitEnd = false;
    }
}

bool FileNavigator::RemoveAt(int index) {
    if (UsingExplorerCursor()) {
        ClearExplorerCursor();
        EnsureMaterialized();
    }
    if (index < 0 || index >= (int)m_files.size()) return false;
    
    ImageID id = (index < (int)m_ids.size()) ? m_ids[index] : 0;
    if (id != 0) {
        m_pairedRaws.erase(id);
    }
    
    m_files.erase(m_files.begin() + index);
    if (index < (int)m_sizes.size()) m_sizes.erase(m_sizes.begin() + index);
    if (index < (int)m_ids.size()) m_ids.erase(m_ids.begin() + index);
    for (auto& c : m_dirContainers) {
        if (c.beforeFileIndex > index) --c.beforeFileIndex;
    }
    
    if (m_files.empty()) {
        m_currentIndex = -1;
    } else {
        if (m_currentIndex == index) {
            if (m_currentIndex >= (int)m_files.size()) {
                m_currentIndex = (int)m_files.size() - 1;
            }
        } else if (m_currentIndex > index) {
            m_currentIndex--;
        }
    }
    return true;
}

const std::wstring& FileNavigator::GetFile(int index) const {
    static const std::wstring empty;
    if (UsingExplorerCursor()) {
        if (index < 0 || (m_explorerCount > 0 && index >= m_explorerCount)) return empty;
        auto it = m_explorerPathCache.find(index);
        if (it != m_explorerPathCache.end()) return it->second;
        if (index == m_explorerIndex && !m_files.empty()) {
            return CacheExplorerPath(index, m_files.front());
        }
        ScopedExplorerComGuard comGuard(m_inExplorerComCall);
        if (!comGuard.acquired) return empty;
        ExplorerFolderView view;
        if (!view.Open(m_watchedDir)) return empty;
        m_explorerCount = view.itemCount;
        std::wstring path = view.PathAt(index);
        if (path.empty()) return empty;
        return CacheExplorerPath(index, std::move(path));
    }
    if (index < 0 || index >= (int)m_files.size()) return empty;
    return m_files[index];
}

const std::wstring& FileNavigator::TryGetCachedFile(int index) const {
    static const std::wstring empty;
    if (UsingExplorerCursor()) {
        if (index < 0 || (m_explorerCount > 0 && index >= m_explorerCount)) return empty;
        if (index == m_explorerIndex && !m_files.empty()) return m_files.front();
        auto it = m_explorerPathCache.find(index);
        return (it != m_explorerPathCache.end()) ? it->second : empty;
    }
    if (index < 0 || index >= (int)m_files.size()) return empty;
    return m_files[index];
}

std::wstring FileNavigator::GetResolvedPath(const std::wstring& requestedPath) const {
    if (m_archive && m_archive->IsValid() && requestedPath == m_archivePath) {
        if (!m_files.empty() && m_currentIndex >= 0 && m_currentIndex < (int)m_files.size()) {
            return m_files[m_currentIndex];
        }
    }

    // [RAW+JPEG Pairing] A RAW folded behind its rendered sibling resolves to
    // that sibling: with pairing enabled the pair is one logical photo and the
    // rendered file is its visible face, regardless of which file was opened.
    if (!m_pairedRaws.empty()) {
        for (const auto& [renderedId, raw] : m_pairedRaws) {
            if (_wcsicmp(raw.path.c_str(), requestedPath.c_str()) == 0) {
                for (size_t i = 0; i < m_ids.size(); ++i) {
                    if (m_ids[i] == renderedId) return m_files[i];
                }
                break;
            }
        }
    }

    return requestedPath;
}

int FileNavigator::FindIndex(const std::wstring& path) const {
    // Handle virtual path matching where we might be passed just the archive path from OS
    if (m_archive && m_archive->IsValid()) {
        if (path == m_archivePath) {
            return 0; // Return first entry if they try to open the archive itself
        }
    }

    if (UsingExplorerCursor()) {
        if (PathsEqualCi(CurrentVisiblePath(), path)) return m_explorerIndex;
        for (const auto& [idx, cached] : m_explorerPathCache) {
            if (PathsEqualCi(cached, path)) return idx;
        }
        return -1;
    }

    for (size_t i = 0; i < m_files.size(); ++i) {
        if (_wcsicmp(m_files[i].c_str(), path.c_str()) == 0) return (int)i;
    }
    return -1;
}

bool FileNavigator::TrySelectExisting(const std::wstring& path) {
    if (path.empty()) return false;

    if (UsingExplorerCursor()) {
        if (PathsEqualCi(CurrentVisiblePath(), path)) return true;
        for (const auto& [id, raw] : m_pairedRaws) {
            if (PathsEqualCi(raw.path, path)) return true;
        }
        SeedOpenedFile(path);
        if (TryBindExplorer(m_watchedDir, CurrentVisiblePath())) return true;
        ClearExplorerCursor();
        m_currentIndex = 0;
        return false;
    }

    if (m_files.empty()) return false;

    for (size_t i = 0; i < m_files.size(); ++i) {
        if (_wcsicmp(m_files[i].c_str(), path.c_str()) == 0) {
            SetIndex((int)i);
            return true;
        }
    }

    if (!m_pairedRaws.empty()) {
        for (const auto& [renderedId, raw] : m_pairedRaws) {
            if (_wcsicmp(raw.path.c_str(), path.c_str()) == 0) {
                for (size_t i = 0; i < m_ids.size(); ++i) {
                    if (m_ids[i] == renderedId) {
                        SetIndex((int)i);
                        return true;
                    }
                }
                break;
            }
        }
    }

    if (m_archive && m_archive->IsValid() && _wcsicmp(path.c_str(), m_archivePath.c_str()) == 0) {
        SetIndex(0);
        return true;
    }
    return false;
}

void FileNavigator::SeedOpenedFile(const std::wstring& path) {
    m_archive.reset();
    m_archivePath.clear();
    m_hitEnd = false;
    m_playlistReady = false;
    AdoptCurrentFile(path);
    m_currentIndex = 0;
}

bool FileNavigator::ScanCancelled() const {
    return m_hCancelEvent && WaitForSingleObject(m_hCancelEvent, 0) == WAIT_OBJECT_0;
}

namespace {
using SortEntry = FileNavigator::SortEntry;

bool CollectFolderEntriesWithCancel(const std::wstring& dir,
                                    bool documentOnlyScan,
                                    const std::atomic<bool>* cancelFlag,
                                    HANDLE cancelEvent,
                                    std::vector<SortEntry>& entries,
                                    std::vector<SortEntry>* outContainers = nullptr) {
    auto isCancelled = [&]() -> bool {
        if (cancelFlag && cancelFlag->load(std::memory_order_acquire)) return true;
        if (cancelEvent && WaitForSingleObject(cancelEvent, 0) == WAIT_OBJECT_0) return true;
        return false;
    };

    const std::wstring pattern = QuickView::JoinPath(dir, L"*");
    WIN32_FIND_DATAW ffd{};
    HANDLE hFind = FindFirstFileExW(pattern.c_str(), FindExInfoBasic, &ffd, FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
    if (hFind == INVALID_HANDLE_VALUE) return true;

    size_t n = 0;
    do {
        if ((++n & 0xFF) == 0 && isCancelled()) {
            FindClose(hFind);
            return false;
        }
        const bool isDir = (ffd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
        const std::wstring_view name(ffd.cFileName);
        if (isDir) {
            if (outContainers && !(ffd.cFileName[0] == L'.' &&
                (ffd.cFileName[1] == L'\0' || (ffd.cFileName[1] == L'.' && ffd.cFileName[2] == L'\0')))) {
                SortEntry ce;
                ce.p = QuickView::JoinPath(dir, name);
                ce.s = 0;
                ce.m = QuickView::FileTimePartsToTicks(ffd.ftLastWriteTime.dwLowDateTime, ffd.ftLastWriteTime.dwHighDateTime);
                outContainers->push_back(std::move(ce));
            }
            continue;
        }

        const std::wstring_view ext = QuickView::ExtensionOf(name);
        if (outContainers && QuickView::IsArchiveExtension(ext) &&
            !QuickView::ThumbIpc::IsCloudPlaceholderAttributes(ffd.dwFileAttributes)) {
            SortEntry ce;
            ce.p = QuickView::JoinPath(dir, name);
            ce.s = (static_cast<uintmax_t>(ffd.nFileSizeHigh) << 32) | static_cast<uintmax_t>(ffd.nFileSizeLow);
            ce.m = QuickView::FileTimePartsToTicks(ffd.ftLastWriteTime.dwLowDateTime, ffd.ftLastWriteTime.dwHighDateTime);
            ce.t.reserve(ext.size());
            for (wchar_t c : ext) ce.t.push_back(QuickView::ToLowerAscii(c));
            outContainers->push_back(std::move(ce));
        }

        if (documentOnlyScan) {
            if (!QuickView::IsNonImageDocumentExtension(ext) &&
                !QuickView::PluginHost::Instance().IsPluginDocumentExtension(ext)) continue;
        } else {
            if (!QuickView::IsPlaylistImageExtension(ext) &&
                !QuickView::PluginHost::Instance().IsPluginImageExtension(ext)) continue;
        }

        SortEntry e;
        e.p = QuickView::JoinPath(dir, name);
        e.s = (static_cast<uintmax_t>(ffd.nFileSizeHigh) << 32) | static_cast<uintmax_t>(ffd.nFileSizeLow);
        e.m = QuickView::FileTimePartsToTicks(ffd.ftLastWriteTime.dwLowDateTime, ffd.ftLastWriteTime.dwHighDateTime);
        e.t.reserve(ext.size());
        for (wchar_t c : ext) {
            e.t.push_back(QuickView::ToLowerAscii(c));
        }
        entries.push_back(std::move(e));
    } while (FindNextFileW(hFind, &ffd));
    FindClose(hFind);
    return true;
}

struct PairVerifyToken {
    std::atomic<bool> cancelled{ false };
    std::atomic<uint32_t> refs{ 2 }; // 1 for registry, 1 for worker thread

    void Release() noexcept {
        if (refs.fetch_sub(1, std::memory_order_acq_rel) == 1) {
            delete this;
        }
    }
};

struct PairVerifyRegistry {
    std::mutex mutex;
    std::unordered_map<const FileNavigator*, PairVerifyToken*> map;
};

// Immortal construct-on-first-use singleton: immune to cross-TU static destruction order
// when global FileNavigator instances destruct during process exit.
PairVerifyRegistry& GetVerifyRegistry() noexcept {
    static PairVerifyRegistry* s_reg = new PairVerifyRegistry();
    return *s_reg;
}
} // namespace

bool FileNavigator::CollectFolderEntries(const std::wstring& dir, std::vector<SortEntry>& entries, std::vector<SortEntry>* outContainers) const {
    return CollectFolderEntriesWithCancel(dir, m_documentOnlyScan, nullptr, m_hCancelEvent, entries, outContainers);
}

void FileNavigator::ClearExplorerCursor() {
    m_explorerBound = false;
    m_explorerIndex = -1;
    m_explorerCount = 0;
    m_explorerPathCache.clear();
    m_hasExplorerSort = false;
    m_explorerSortPid = 0;
    m_explorerSortDir = 0;
    m_explorerSortFmtid = {};
}

std::wstring FileNavigator::CurrentVisiblePath() const {
    if (UsingExplorerCursor()) {
        if (!m_files.empty()) return m_files.front();
        if (m_explorerIndex >= 0) {
            auto it = m_explorerPathCache.find(m_explorerIndex);
            if (it != m_explorerPathCache.end()) return it->second;
        }
        return {};
    }
    if (m_currentIndex >= 0 && m_currentIndex < (int)m_files.size()) {
        return m_files[m_currentIndex];
    }
    return {};
}

void FileNavigator::AdoptCurrentFile(const std::wstring& path) {
    uintmax_t sz = QuickView::QueryFileSize(path.c_str());
    std::wstring visible = path;
    m_pairedRaws.clear();
    const auto pairPolicy = g_config.PairRawJpeg ? CurrentPairPolicy() : RawPairPolicy{};
    if (g_config.PairRawJpeg && QuickView::IsRawPath(path)) {
        std::wstring rendered = UniqueRenderedSibling(path, pairPolicy);
        if (!rendered.empty()) {
            const ImageID rid = ComputePathHash(rendered);
            bool skip = false;
            {
                std::lock_guard<std::mutex> lock(m_verifyMutex);
                skip = m_verifyUnpaired.find(rid) != m_verifyUnpaired.end();
            }
            if (!skip) {
                m_pairedRaws.emplace(rid, PairedRaw{ path, sz, ComputePathHash(path) });
                visible = std::move(rendered);
                sz = QuickView::QueryFileSize(visible.c_str());
            }
        }
    } else if (g_config.PairRawJpeg && pairPolicy.MatchesRendered(QuickView::ExtensionOf(path))) {
        uintmax_t rawSz = 0;
        std::wstring rawSibling = UniqueRawSibling(path, pairPolicy, &rawSz);
        if (!rawSibling.empty()) {
            const ImageID rid = ComputePathHash(visible);
            bool skip = false;
            {
                std::lock_guard<std::mutex> lock(m_verifyMutex);
                skip = m_verifyUnpaired.find(rid) != m_verifyUnpaired.end();
            }
            if (!skip) {
                const ImageID rawId = ComputePathHash(rawSibling);
                m_pairedRaws.emplace(rid, PairedRaw{ std::move(rawSibling), rawSz, rawId });
            }
        }
    }
    m_files.clear();
    m_sizes.clear();
    m_ids.clear();
    m_files.push_back(visible);
    m_sizes.push_back(sz);
    m_ids.push_back(ComputePathHash(visible));
}

const std::wstring& FileNavigator::CacheExplorerPath(int index, std::wstring path) const {
    static std::wstring empty;
    if (path.empty()) return empty;
    auto [it, inserted] = m_explorerPathCache.emplace(index, std::move(path));
    if (!inserted) it->second = std::move(path);
    return it->second;
}

bool FileNavigator::IsExplorerVisibleImage(const std::wstring& path) const {
    if (path.empty()) return false;
    const DWORD attr = GetFileAttributesW(path.c_str());
    if (attr == INVALID_FILE_ATTRIBUTES || (attr & FILE_ATTRIBUTE_DIRECTORY)) return false;
    const std::wstring_view expExt = QuickView::ExtensionOf(path);
    if (!QuickView::IsPlaylistImageExtension(expExt) &&
        !QuickView::PluginHost::Instance().IsPluginImageExtension(expExt)) return false;
    if (g_config.PairRawJpeg && QuickView::IsRawPath(path)) {
        const std::wstring rendered = UniqueRenderedSibling(path, CurrentPairPolicy());
        if (!rendered.empty()) {
            const ImageID rid = ComputePathHash(rendered);
            std::lock_guard<std::mutex> lock(m_verifyMutex);
            if (m_verifyUnpaired.find(rid) == m_verifyUnpaired.end()) return false;
        }
    }
    return true;
}

void FileNavigator::ApplyExplorerBindResult(ExplorerBindResult&& res) {
    m_explorerBound = true;
    m_explorerIndex = res.index;
    m_explorerCount = res.count;
    m_currentIndex = res.index;
    m_explorerPathCache.clear();
    CacheExplorerPath(res.index, std::move(res.openedPath));
    for (auto& [pIdx, pPath] : res.prefetchedPaths) {
        CacheExplorerPath(pIdx, std::move(pPath));
    }
    if (res.hasSort) {
        m_explorerSortFmtid = res.sortFmtid;
        m_explorerSortPid = res.sortPid;
        m_explorerSortDir = res.sortDir;
        m_hasExplorerSort = true;
    }
}

bool FileNavigator::TryBindExplorer(const std::wstring& dir, const std::wstring& openedPath) {
    if (dir.empty() || openedPath.empty() || g_runtime.SortOrder != 0) {
        ClearExplorerCursor();
        return false;
    }

    ScopedExplorerComGuard comGuard(m_inExplorerComCall);
    if (!comGuard.acquired) return false;

    ExplorerBindResult res;
    if (!ProbeExplorerView(dir, openedPath, CurrentVisiblePath(), res)) {
        ClearExplorerCursor();
        return false;
    }

    ApplyExplorerBindResult(std::move(res));
    return true;
}

void FileNavigator::PrefetchExplorerWindowAround(const ExplorerFolderView& view, int centerIndex) const {
    if (!view.view || view.itemCount <= 0 || centerIndex < 0) return;
    const int minIdx = (std::max)(0, centerIndex - 2);
    const int maxIdx = (std::min)(view.itemCount - 1, centerIndex + 2);
    for (int i = minIdx; i <= maxIdx; ++i) {
        if (m_explorerPathCache.find(i) != m_explorerPathCache.end()) continue;
        std::wstring p = view.PathAt(i);
        if (!p.empty()) CacheExplorerPath(i, std::move(p));
    }
}

bool FileNavigator::SyncExplorerCursorWithView(const ExplorerFolderView& view, bool allowDematerialize) {
    if (g_runtime.SortOrder != 0 || m_archive || m_watchedDir.empty()) return UsingExplorerCursor();
    if (!view.view || view.itemCount <= 0) return UsingExplorerCursor();

    SORTCOLUMN sc{};
    const bool haveSort = view.GetSortColumnRaw(sc);
    PROPERTYKEY oldKey{};
    oldKey.fmtid = m_explorerSortFmtid;
    oldKey.pid = m_explorerSortPid;
    const bool sortChanged = haveSort && m_hasExplorerSort
        && (!IsEqualPropertyKey(sc.propkey, oldKey) || (int)sc.direction != m_explorerSortDir);

    if (haveSort) {
        m_explorerSortFmtid = sc.propkey.fmtid;
        m_explorerSortPid = sc.propkey.pid;
        m_explorerSortDir = (int)sc.direction;
        m_hasExplorerSort = true;
    }

    const std::wstring current = CurrentVisiblePath();
    const bool indexStale = UsingExplorerCursor()
        && m_explorerIndex >= 0
        && !PathIsSameShot(view.PathAt(m_explorerIndex), current);

    if (!sortChanged && !indexStale && UsingExplorerCursor()) {
        m_explorerCount = view.itemCount;
        return true;
    }

    // Relocate the current file in the (possibly re-sorted) view. Walk the
    // whole view only when sort actually changed and selection no longer
    // points at the file we are showing.
    int idx = LocatePathInView(view, current, false);
    if (idx < 0 && (sortChanged || UsingExplorerCursor())) {
        idx = LocatePathInView(view, current, true);
    }
    if (idx < 0) return UsingExplorerCursor();

    if (sortChanged || indexStale) m_explorerPathCache.clear();

    m_explorerBound = true;
    m_explorerIndex = idx;
    m_explorerCount = view.itemCount;
    m_currentIndex = idx;
    if (allowDematerialize && m_playlistReady) {
        m_playlistReady = false;
        if (!current.empty()) AdoptCurrentFile(current);
    }
    if (!current.empty()) CacheExplorerPath(idx, current);
    PrefetchExplorerWindowAround(view, idx);
    return true;
}

bool FileNavigator::SyncExplorerCursor(bool allowDematerialize) {
    if (g_runtime.SortOrder != 0 || m_archive || m_watchedDir.empty()) return UsingExplorerCursor();

    ScopedExplorerComGuard comGuard(m_inExplorerComCall);
    if (!comGuard.acquired) return UsingExplorerCursor();

    ExplorerFolderView view;
    if (!view.Open(m_watchedDir) || view.itemCount <= 0) return UsingExplorerCursor();
    return SyncExplorerCursorWithView(view, allowDematerialize);
}

void FileNavigator::SyncWithExplorer() {
    SyncExplorerCursor(true);
}

int FileNavigator::FindExplorerNeighborWithView(const ExplorerFolderView& view, int dir) const {
    if (dir == 0 || m_watchedDir.empty() || !view.view || view.itemCount <= 0) return -1;
    m_explorerCount = view.itemCount;

    int i = m_explorerIndex;
    for (int n = 0; n < view.itemCount; ++n) {
        i += dir;
        if (i < 0 || i >= view.itemCount) {
            if (!g_runtime.NavLoop) return -2;
            i = (dir > 0) ? 0 : view.itemCount - 1;
        }
        if (i == m_explorerIndex) return -2;
        std::wstring path = view.PathAt(i);
        if (!IsExplorerVisibleImage(path)) continue;
        CacheExplorerPath(i, std::move(path));
        return i;
    }
    return -2;
}

int FileNavigator::FindExplorerNeighbor(int dir) const {
    if (dir == 0 || m_watchedDir.empty()) return -1;
    ScopedExplorerComGuard comGuard(m_inExplorerComCall);
    if (!comGuard.acquired) return -2;
    ExplorerFolderView view;
    if (!view.Open(m_watchedDir) || view.itemCount <= 0) return -1;
    return FindExplorerNeighborWithView(view, dir);
}

std::wstring FileNavigator::ExplorerStepWithView(const ExplorerFolderView& view, int dir) {
    const int next = FindExplorerNeighborWithView(view, dir);
    if (next == -1) {
        // Explorer window unavailable — fall back outside COM guard.
        ClearExplorerCursor();
        return {};
    }
    if (next < 0) {
        m_hitEnd = true;
        return L"";
    }
    m_hitEnd = (g_runtime.NavLoop && ((dir > 0 && next < m_explorerIndex) || (dir < 0 && next > m_explorerIndex)));
    m_explorerIndex = next;
    m_currentIndex = next;
    auto it = m_explorerPathCache.find(next);
    const std::wstring path = (it != m_explorerPathCache.end()) ? it->second : CurrentVisiblePath();
    PrefetchExplorerWindowAround(view, next);
    if (!path.empty()) AdoptCurrentFile(path);
    return CurrentVisiblePath();
}

std::wstring FileNavigator::ExplorerStep(int dir) {
    bool needFallback = false;
    {
        ScopedExplorerComGuard comGuard(m_inExplorerComCall);
        if (!comGuard.acquired) return L"";
        ExplorerFolderView view;
        if (view.Open(m_watchedDir) && view.itemCount > 0) {
            std::wstring res = ExplorerStepWithView(view, dir);
            if (UsingExplorerCursor()) return res;
            needFallback = true;
        } else {
            ClearExplorerCursor();
            needFallback = true;
        }
    }
    if (needFallback) {
        // Explorer window gone — fall back to a names-only playlist outside COM guard.
        EnsureMaterialized();
        return (dir > 0) ? Next() : Previous();
    }
    return L"";
}

void FileNavigator::RefreshExplorerCount() {
    if (!UsingExplorerCursor() || m_watchedDir.empty()) return;
    ScopedExplorerComGuard comGuard(m_inExplorerComCall);
    if (!comGuard.acquired) return;
    ExplorerFolderView view;
    if (!view.Open(m_watchedDir)) {
        ClearExplorerCursor();
        return;
    }
    m_explorerCount = view.itemCount;
    m_explorerPathCache.clear();
    if (m_explorerIndex >= 0 && m_explorerIndex < m_explorerCount) {
        CacheExplorerPath(m_explorerIndex, CurrentVisiblePath());
        PrefetchExplorerWindowAround(view, m_explorerIndex);
    }
}

void FileNavigator::EnsureMaterialized(bool forceEvenIfExplorerBound) {
    if (m_bootDeferredHydration) {
        HydrateBootNavigator();
    }
    if (m_playlistReady || m_archive) return;
    // Auto + live Explorer view: keep the cursor unless caller explicitly demands
    // a materialized playlist (e.g. GalleryOverlay).
    if (!forceEvenIfExplorerBound && g_runtime.SortOrder == 0 && !m_watchedDir.empty()) {
        if (UsingExplorerCursor() || TryBindExplorer(m_watchedDir, CurrentVisiblePath())) {
            return;
        }
    }
    if (m_watchedDir.empty() && m_files.empty()) return;

    const std::wstring current = CurrentVisiblePath();
    if (m_watchedDir.empty()) {
        m_playlistReady = true;
        ClearExplorerCursor();
        return;
    }

    DirectoryScanResult result = PerformDirectoryScan();
    {
        std::lock_guard<std::mutex> lock(m_scanResultMutex);
        m_pendingScanResult = std::move(result);
    }
    // ApplyPending reads the current file from m_files[m_currentIndex] —
    // park the visible path at index 0 so relocation works.
    if (!current.empty()) {
        if (m_files.empty()) m_files.push_back(current);
        else m_files[0] = current;
        m_currentIndex = 0;
    }
    ClearExplorerCursor();
    ApplyPendingScanResult();
}

size_t FileNavigator::Count() const {
    if (UsingExplorerCursor()) {
        return (m_explorerCount > 0) ? (size_t)m_explorerCount : (size_t)1;
    }
    return m_files.size();
}

int FileNavigator::Index() const {
    if (UsingExplorerCursor()) return m_explorerIndex;
    return m_currentIndex;
}

uintmax_t FileNavigator::GetFileSize(int index) const {
    if (UsingExplorerCursor()) {
        if (index == m_explorerIndex && !m_sizes.empty()) return m_sizes[0];
        const std::wstring& path = TryGetCachedFile(index);
        if (path.empty()) return 0;
        WIN32_FILE_ATTRIBUTE_DATA fad{};
        if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fad)) return 0;
        return (static_cast<uintmax_t>(fad.nFileSizeHigh) << 32) | fad.nFileSizeLow;
    }
    if (index < 0 || index >= (int)m_sizes.size()) return 0;
    return m_sizes[index];
}

ImageID FileNavigator::GetImageID(int index) const {
    if (UsingExplorerCursor()) {
        if (index == m_explorerIndex && !m_ids.empty()) return m_ids[0];
        const std::wstring& path = TryGetCachedFile(index);
        return path.empty() ? 0 : ComputePathHash(path);
    }
    if (index < 0 || index >= (int)m_ids.size()) return 0;
    return m_ids[index];
}

bool FileNavigator::ParseVirtualPath(const std::wstring& path, std::wstring& outArchivePath, size_t& outIndex) {
    size_t firstPipe = path.find(L"|");
    if (firstPipe == std::wstring::npos) return false;

    size_t secondPipe = path.find(L"|", firstPipe + 1);
    if (secondPipe == std::wstring::npos) return false;

    outArchivePath = path.substr(0, firstPipe);
    size_t index = 0;
    size_t len = secondPipe - firstPipe - 1;
    if (len == 0) return false;
    
    for (size_t i = firstPipe + 1; i < secondPipe; ++i) {
        wchar_t c = path[i];
        if (c >= L'0' && c <= L'9') {
            index = index * 10 + (c - L'0');
        } else {
            return false; // Invalid character
        }
    }
    outIndex = index;
    return true;
}

std::wstring FileNavigator::MakeMultiPagePath(const std::wstring& hostPath, uint32_t pageIndex, uint32_t /*totalPages*/) {
    return hostPath + L"|" + std::to_wstring(pageIndex) + L"|Page " + std::to_wstring(pageIndex + 1);
}

std::wstring FileNavigator::MakeIcoFramePath(const std::wstring& hostPath, uint32_t frameIndex, uint16_t w, uint16_t h, uint16_t /*bpp*/) {
    return hostPath + L"|" + std::to_wstring(frameIndex) + L"|" + std::to_wstring(w) + L"x" + std::to_wstring(h);
}

bool FileNavigator::IsMultiPageVirtualPath(const std::wstring& path) {
    std::wstring host;
    size_t idx = 0;
    if (!ParseVirtualPath(path, host, idx)) return false;
    return !QuickView::IsArchiveExtension(QuickView::ExtensionOf(host));
}

std::wstring FileNavigator::GetPhysicalPath(const std::wstring& path) {
    const size_t pipe = path.find(L'|');
    if (pipe == std::wstring::npos) return path;
    return path.substr(0, pipe);
}

bool FileNavigator::EnterBookModeWithPages(const std::wstring& hostPath, std::vector<std::wstring> pagePaths, uint32_t startPage, bool allowSinglePage) {
    if (hostPath.empty() || pagePaths.empty() || (!allowSinglePage && pagePaths.size() <= 1) || m_archive) return false;
    if (m_bookModeActive && _wcsicmp(m_bookHostPath.c_str(), hostPath.c_str()) == 0) {
        if (m_files.size() == pagePaths.size()) {
            m_currentIndex = static_cast<int>((std::min<size_t>)(startPage, m_files.size() - 1));
        }
        return true;
    }

    EnsureMaterialized();
    StopDirectoryWatcher();
    StopPairVerification();

    m_savedFolderFiles = m_files;
    m_savedFolderSizes = m_sizes;
    m_savedFolderIds = m_ids;
    m_savedDirContainers = std::move(m_dirContainers);
    m_dirContainers.clear();
    m_savedFolderPairedRaws = m_pairedRaws;
    m_savedFolderIndex = m_currentIndex;
    m_savedWatchedDir = m_watchedDir;

    m_bookHostPath = hostPath;
    m_savedFromArchive = false;
    m_documentOnlyScan = false;
    m_bookModeActive = true;

    const uintmax_t hostSize = QuickView::QueryFileSize(hostPath.c_str());
    m_files = std::move(pagePaths);
    m_sizes.assign(m_files.size(), hostSize);
    m_ids.clear();
    m_ids.reserve(m_files.size());
    for (const auto& vp : m_files) {
        m_ids.push_back(ComputePathHash(vp));
    }
    m_pairedRaws.clear();
    m_currentIndex = static_cast<int>((std::min<size_t>)(startPage, m_files.size() - 1));
    m_playlistReady = true;
    m_hitEnd = false;
    return true;
}

bool FileNavigator::EnterMultiPageBookMode(const std::wstring& hostPath, uint32_t pageCount, uint32_t startPage, bool allowSinglePage) {
    if (hostPath.empty() || pageCount == 0 || (!allowSinglePage && pageCount <= 1) || m_archive) return false;
    std::vector<std::wstring> pages;
    pages.reserve(pageCount);
    for (uint32_t i = 0; i < pageCount; ++i) {
        pages.push_back(MakeMultiPagePath(hostPath, i, pageCount));
    }
    return EnterBookModeWithPages(hostPath, std::move(pages), startPage, allowSinglePage);
}

bool FileNavigator::ExitBookMode(std::wstring& outTargetPath) {
    outTargetPath.clear();
    const bool isDocumentBook = (m_bookModeActive &&
        (QuickView::IsDocumentPath(m_bookHostPath) ||
         QuickView::PluginHost::Instance().IsPluginDocumentExtension(QuickView::ExtensionOf(m_bookHostPath))));
    if (m_archive || isDocumentBook) {
        const std::wstring hostDoc = m_archive ? m_archivePath : m_bookHostPath;
        const std::wstring parentDir(QuickView::ParentPathView(hostDoc));
        if (parentDir.empty()) return false;

        StopPairVerification();
        StopDirectoryWatcher();
        m_archive.reset();
        m_archivePath.clear();
        m_savedFolderFiles.clear();
        m_savedFolderSizes.clear();
        m_savedFolderIds.clear();
        m_savedDirContainers.clear();
        m_savedFolderPairedRaws.clear();
        m_savedFolderIndex = -1;
        m_savedWatchedDir.clear();

        m_bookModeActive = false;
        m_savedFromArchive = true;
        m_bookHostPath = hostDoc;
        m_documentOnlyScan = true;

        std::vector<SortEntry> entries;
        CollectFolderEntries(parentDir, entries);
        bool hasHost = false;
        for (const auto& e : entries) {
            if (_wcsicmp(e.p.c_str(), hostDoc.c_str()) == 0) {
                hasHost = true;
                break;
            }
        }
        if (!hasHost) {
            SortEntry e;
            e.p = hostDoc;
            e.s = QuickView::QueryFileSize(hostDoc.c_str());
            e.m = QuickView::QueryFileLastWriteTicks(hostDoc.c_str());
            const auto ext = QuickView::ExtensionOf(hostDoc);
            for (wchar_t c : ext) e.t.push_back(QuickView::ToLowerAscii(c));
            entries.push_back(std::move(e));
        }

        int sortOrder = g_runtime.SortOrder;
        bool sortDesc = g_runtime.SortDescending;
        if (sortOrder == 0) {
            int mapped = 1;
            bool mappedDesc = sortDesc;
            if (ResolveExplorerSortColumn(parentDir, mapped, mappedDesc)) {
                sortOrder = mapped;
                sortDesc = mappedDesc;
            } else {
                sortOrder = 1;
            }
        }
        SortEntries(entries, sortOrder, sortDesc);

        m_pairedRaws.clear();
        m_dirContainers.clear();
        m_files.clear();
        m_sizes.clear();
        m_ids.clear();
        m_currentIndex = 0;
        for (size_t i = 0; i < entries.size(); ++i) {
            m_files.push_back(entries[i].p);
            m_sizes.push_back(entries[i].s);
            m_ids.push_back(ComputePathHash(entries[i].p));
            if (_wcsicmp(entries[i].p.c_str(), hostDoc.c_str()) == 0) {
                m_currentIndex = static_cast<int>(i);
            }
        }
        m_watchedDir = parentDir;
        m_playlistReady = true;
        m_hitEnd = false;
        outTargetPath = hostDoc;
        return true;
    }

    if (!m_bookModeActive) return false;

    const std::wstring host = m_bookHostPath;
    m_files = std::move(m_savedFolderFiles);
    m_sizes = std::move(m_savedFolderSizes);
    m_ids = std::move(m_savedFolderIds);
    m_dirContainers = std::move(m_savedDirContainers);
    m_pairedRaws = std::move(m_savedFolderPairedRaws);
    m_watchedDir = std::move(m_savedWatchedDir);
    m_savedFolderFiles.clear();
    m_savedFolderSizes.clear();
    m_savedFolderIds.clear();
    m_savedDirContainers.clear();
    m_savedFolderPairedRaws.clear();

    m_currentIndex = m_savedFolderIndex;
    for (size_t i = 0; i < m_files.size(); ++i) {
        if (_wcsicmp(m_files[i].c_str(), host.c_str()) == 0) {
            m_currentIndex = static_cast<int>(i);
            break;
        }
    }
    if (m_currentIndex < 0 && !m_files.empty()) m_currentIndex = 0;
    m_bookModeActive = false;
    m_savedFromArchive = false;
    m_bookHostPath.clear();
    m_playlistReady = !m_files.empty();
    m_hitEnd = false;
    outTargetPath = host;
    return true;
}

bool FileNavigator::ReenterArchiveBookMode() {
    if (!m_savedFromArchive || m_bookHostPath.empty()) return false;
    std::wstring archiveToOpen = m_bookHostPath;
    Initialize(archiveToOpen, m_hwnd, false);
    return (m_archive != nullptr && m_archive->IsValid());
}

void FileNavigator::ApplyPendingScanResult() {
    std::optional<ExplorerBindResult> bindResult;
    DirectoryScanResult result;
    bool hasScanResult = false;
    {
        std::lock_guard<std::mutex> lock(m_scanResultMutex);
        if (m_pendingExplorerBind) {
            bindResult = std::move(m_pendingExplorerBind);
            m_pendingExplorerBind.reset();
        }
        if (m_pendingScanResult) {
            result = std::move(*m_pendingScanResult);
            m_pendingScanResult.reset();
            hasScanResult = true;
        }
    }

    if (bindResult && bindResult->bound && !m_playlistReady.load() && g_runtime.SortOrder == 0 &&
        !m_explorerBound && PathIsSameShot(CurrentVisiblePath(), bindResult->openedPath)) {
        ApplyExplorerBindResult(std::move(*bindResult));
    }

    if (!hasScanResult) return;
    if (m_bookModeActive || m_archive) return;

    // Cache current path BEFORE swap for index reconciliation
    std::wstring currentPath = CurrentVisiblePath();

    // O(1) swap
    m_files = std::move(result.files);
    m_sizes = std::move(result.sizes);
    m_ids = std::move(result.ids);
    m_dirContainers = std::move(result.dirContainers);
    m_pairedRaws = std::move(result.pairedRaws);

    // Relocate current index in new list
    if (!currentPath.empty()) {
        auto it = std::find_if(m_files.begin(), m_files.end(), [&](const std::wstring& f) {
            return _wcsicmp(f.c_str(), currentPath.c_str()) == 0;
        });
        if (it != m_files.end()) {
            m_currentIndex = (int)std::distance(m_files.begin(), it);
        } else {
            // [RAW+JPEG Pairing] The viewed RAW may have just been folded
            // behind its rendered sibling (e.g. its JPG appeared on disk) --
            // relocate to the pair instead of clamping.
            bool redirected = false;
            for (const auto& [renderedId, raw] : m_pairedRaws) {
                if (_wcsicmp(raw.path.c_str(), currentPath.c_str()) == 0) {
                    for (size_t i = 0; i < m_ids.size(); ++i) {
                        if (m_ids[i] == renderedId) {
                            m_currentIndex = (int)i;
                            redirected = true;
                            break;
                        }
                    }
                    break;
                }
            }

            // Fallback: file was deleted externally — clamp to nearest valid index
            if (!redirected) {
                if (m_currentIndex >= (int)m_files.size()) {
                    m_currentIndex = (int)m_files.size() - 1;
                }
                if (m_files.empty()) m_currentIndex = -1;
            }
        }
    }

    m_playlistReady = true;
    ClearExplorerCursor();

    // [RAW+JPEG Pairing] A rescan may have folded new pairs -- verify them.
    // Already-verified pairs are skipped, so this cannot loop.
    StartPairVerification();
}

void FileNavigator::RescanDirectory() {
    if (m_watchedDir.empty()) return; // archive or no folder open
    // Join any in-flight verification pass first: it could otherwise post a
    // result computed before this one right after it.
    StopPairVerification();
    DirectoryScanResult result = PerformDirectoryScan();
    {
        std::lock_guard<std::mutex> lock(m_scanResultMutex);
        m_pendingScanResult = std::move(result);
    }
    ApplyPendingScanResult();
}

int64_t FileNavigator::ParseExifDateTime(const std::string& exifDateTime) {
    int y = 0, mo = 0, d = 0, h = 0, mi = 0, se = 0;
    if (sscanf_s(exifDateTime.c_str(), "%d:%d:%d %d:%d:%d", &y, &mo, &d, &h, &mi, &se) != 6) return 0;
    if (y < 1970 || y > 3000 || mo < 1 || mo > 12 || d < 1 || d > 31) return 0;
    std::tm t{};
    t.tm_year = y - 1900;
    t.tm_mon = mo - 1;
    t.tm_mday = d;
    t.tm_hour = h;
    t.tm_min = mi;
    t.tm_sec = se;
    t.tm_isdst = -1;
    const time_t tt = std::mktime(&t); // local time, matching LibRaw's own conversion
    return tt <= 0 ? 0 : (int64_t)tt;
}

namespace {

constexpr uint16_t ReadBe16(const uint8_t* p) noexcept {
    return static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8) | p[1]);
}

constexpr uint16_t ReadLe16(const uint8_t* p) noexcept {
    return static_cast<uint16_t>(p[0] | (static_cast<uint16_t>(p[1]) << 8));
}

constexpr uint32_t ReadBe32(const uint8_t* p) noexcept {
    return (static_cast<uint32_t>(p[0]) << 24) |
           (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8)  |
            static_cast<uint32_t>(p[3]);
}

constexpr uint64_t ReadBe64(const uint8_t* p) noexcept {
    return (static_cast<uint64_t>(ReadBe32(p)) << 32) | ReadBe32(p + 4);
}

constexpr uint32_t ReadLe32(const uint8_t* p) noexcept {
    return  static_cast<uint32_t>(p[0])        |
           (static_cast<uint32_t>(p[1]) << 8)  |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

constexpr uint16_t ReadTiff16(const uint8_t* p, bool littleEndian) noexcept {
    return littleEndian ? ReadLe16(p) : ReadBe16(p);
}

constexpr uint32_t ReadTiff32(const uint8_t* p, bool littleEndian) noexcept {
    return littleEndian ? ReadLe32(p) : ReadBe32(p);
}

int64_t ParseExifDateSpan(std::span<const uint8_t> raw) {
    // Trim leading/trailing NUL and ASCII whitespace
    size_t b = 0;
    size_t e = raw.size();
    while (b < e && (raw[b] == 0 || raw[b] == ' ' || raw[b] == '\t' || raw[b] == '\r' || raw[b] == '\n')) ++b;
    while (e > b && (raw[e - 1] == 0 || raw[e - 1] == ' ' || raw[e - 1] == '\t' || raw[e - 1] == '\r' || raw[e - 1] == '\n')) --e;
    if (e - b < 19) return 0;
    return FileNavigator::ParseExifDateTime(std::string(reinterpret_cast<const char*>(raw.data() + b), 19));
}

// Zero-copy, overflow-safe TIFF/EXIF capture-time parser (replaces easyexif on untrusted container payloads).
// Accepts either "Exif\0\0" + TIFF or a raw TIFF ("II*"/"MM*") block.
int64_t ParseTiffOrExifCaptureTime(std::span<const uint8_t> payload) {
    if (payload.size() < 8) return 0;
    if (payload.size() >= 14 && std::memcmp(payload.data(), "Exif\0\0", 6) == 0) {
        payload = payload.subspan(6);
    }
    if (payload.size() < 8) return 0;

    bool littleEndian = false;
    if (payload[0] == 'I' && payload[1] == 'I' && payload[2] == 0x2A && payload[3] == 0x00) {
        littleEndian = true;
    } else if (payload[0] == 'M' && payload[1] == 'M' && payload[2] == 0x00 && payload[3] == 0x2A) {
        littleEndian = false;
    } else {
        return 0;
    }

    const uint32_t ifd0Off = ReadTiff32(payload.data() + 4, littleEndian);
    if (ifd0Off < 8 || static_cast<size_t>(ifd0Off) + 2 > payload.size()) return 0;

    auto readAsciiTag = [&](const uint8_t* entry) -> int64_t {
        const uint16_t type = ReadTiff16(entry + 2, littleEndian);
        const uint32_t count = ReadTiff32(entry + 4, littleEndian);
        if (type != 2 || count < 19 || count > 256) return 0;
        const uint32_t valOff = ReadTiff32(entry + 8, littleEndian);
        if (static_cast<size_t>(valOff) > payload.size() ||
            static_cast<size_t>(count) > payload.size() - static_cast<size_t>(valOff)) {
            return 0;
        }
        return ParseExifDateSpan(payload.subspan(valOff, count));
    };

    int64_t dtOriginal = 0;
    int64_t dtDigitized = 0;
    int64_t dtModify = 0;
    uint32_t exifIfdOff = 0;

    const uint16_t ifd0Count = ReadTiff16(payload.data() + ifd0Off, littleEndian);
    const size_t ifd0EntriesOff = static_cast<size_t>(ifd0Off) + 2;
    const size_t maxIfd0Entries = (std::min<size_t>)(ifd0Count, 1024u);
    for (size_t i = 0; i < maxIfd0Entries; ++i) {
        const size_t eOff = ifd0EntriesOff + i * 12u;
        if (eOff > payload.size() || payload.size() - eOff < 12u) break;
        const uint8_t* entry = payload.data() + eOff;
        const uint16_t tag = ReadTiff16(entry, littleEndian);
        if (tag == 0x8769) { // ExifIFDPointer
            const uint16_t type = ReadTiff16(entry + 2, littleEndian);
            const uint32_t count = ReadTiff32(entry + 4, littleEndian);
            if ((type == 4 || type == 13) && count >= 1) {
                exifIfdOff = ReadTiff32(entry + 8, littleEndian);
            }
        } else if (tag == 0x0132 && dtModify == 0) { // DateTime
            dtModify = readAsciiTag(entry);
        }
    }

    if (exifIfdOff >= 8 && static_cast<size_t>(exifIfdOff) + 2 <= payload.size()) {
        const uint16_t exifCount = ReadTiff16(payload.data() + exifIfdOff, littleEndian);
        const size_t exifEntriesOff = static_cast<size_t>(exifIfdOff) + 2;
        const size_t maxExifEntries = (std::min<size_t>)(exifCount, 1024u);
        for (size_t i = 0; i < maxExifEntries; ++i) {
            const size_t eOff = exifEntriesOff + i * 12u;
            if (eOff > payload.size() || payload.size() - eOff < 12u) break;
            const uint8_t* entry = payload.data() + eOff;
            const uint16_t tag = ReadTiff16(entry, littleEndian);
            if (tag == 0x9003 && dtOriginal == 0) {
                dtOriginal = readAsciiTag(entry);
                if (dtOriginal != 0) return dtOriginal;
            } else if (tag == 0x9004 && dtDigitized == 0) {
                dtDigitized = readAsciiTag(entry);
            }
        }
    }

    if (dtOriginal != 0) return dtOriginal;
    if (dtDigitized != 0) return dtDigitized;
    return dtModify;
}

// Parse ISOBMFF/JXL Exif item payload: [4-byte big-endian tiffOffset][optional prefix][TIFF].
int64_t ParseIsoExifCaptureTime(std::span<const uint8_t> payload) {
    if (payload.size() < 12) return 0;
    const uint32_t tiffOff = ReadBe32(payload.data());
    if (static_cast<size_t>(tiffOff) < payload.size() - 4u) {
        const size_t start = 4u + static_cast<size_t>(tiffOff);
        if (int64_t t = ParseTiffOrExifCaptureTime(payload.subspan(start)); t != 0) return t;
    }
    // Fallback: some encoders omit the 4-byte offset and store raw Exif/TIFF directly.
    return ParseTiffOrExifCaptureTime(payload);
}

int64_t ParseUtcDateTime(std::string_view dt19) {
    if (dt19.size() < 19) return 0;
    int y = 0, mo = 0, d = 0, h = 0, mi = 0, se = 0;
    if (sscanf_s(std::string(dt19.substr(0, 19)).c_str(), "%d:%d:%d %d:%d:%d", &y, &mo, &d, &h, &mi, &se) != 6) {
        return 0;
    }
    if (y < 1970 || mo < 1 || mo > 12 || d < 1 || d > 31 || h < 0 || h > 23 || mi < 0 || mi > 59 || se < 0 || se > 60) {
        return 0;
    }
    std::tm t = {};
    t.tm_year = y - 1900;
    t.tm_mon = mo - 1;
    t.tm_mday = d;
    t.tm_hour = h;
    t.tm_min = mi;
    t.tm_sec = se;
    const time_t tt = _mkgmtime(&t);
    return tt <= 0 ? 0 : static_cast<int64_t>(tt);
}

// Lightweight regex-free XMP date extractor for DateTimeOriginal / DateCreated / CreateDate.
int64_t ParseXmpCaptureTime(std::string_view xmp) {
    static constexpr std::string_view kKeys[] = {
        "exif:DateTimeOriginal",
        "photoshop:DateCreated",
        "xmp:CreateDate",
        "tiff:DateTime",
    };
    for (std::string_view key : kKeys) {
        size_t pos = 0;
        while ((pos = xmp.find(key, pos)) != std::string_view::npos) {
            pos += key.size();
            while (pos < xmp.size() && (xmp[pos] == ' ' || xmp[pos] == '\t' || xmp[pos] == '\r' || xmp[pos] == '\n')) {
                ++pos;
            }
            if (pos >= xmp.size()) break;

            std::string_view val;
            if (xmp[pos] == '=') {
                ++pos;
                while (pos < xmp.size() && (xmp[pos] == ' ' || xmp[pos] == '\t')) ++pos;
                if (pos < xmp.size() && (xmp[pos] == '"' || xmp[pos] == '\'')) {
                    const char quote = xmp[pos++];
                    const size_t end = xmp.find(quote, pos);
                    if (end != std::string_view::npos && end > pos) {
                        val = xmp.substr(pos, end - pos);
                    }
                }
            } else if (xmp[pos] == '>') {
                ++pos;
                const size_t end = xmp.find('<', pos);
                if (end != std::string_view::npos && end > pos) {
                    val = xmp.substr(pos, end - pos);
                }
            }

            // Trim leading/trailing ASCII whitespace inside element or attribute value
            while (!val.empty() && (val.front() == ' ' || val.front() == '\t' || val.front() == '\r' || val.front() == '\n')) {
                val.remove_prefix(1);
            }
            while (!val.empty() && (val.back() == ' ' || val.back() == '\t' || val.back() == '\r' || val.back() == '\n')) {
                val.remove_suffix(1);
            }

            if (val.size() >= 19) {
                std::string candidate(val.substr(0, 19));
                // Convert ISO-8601 "YYYY-MM-DDTHH:MM:SS" to EXIF "YYYY:MM:DD HH:MM:SS"
                if (candidate[4] == '-' && candidate[7] == '-' && (candidate[10] == 'T' || candidate[10] == ' ')) {
                    candidate[4] = ':';
                    candidate[7] = ':';
                    candidate[10] = ' ';
                }
                // If suffix explicitly ends with UTC 'Z' (e.g. "2026-07-09T06:30:45Z" or ".123Z"),
                // interpret as UTC epoch so it matches local-time mktime from camera RAW EXIF.
                const bool isUtcZ = (val.back() == 'Z' || val.back() == 'z');
                const int64_t t = isUtcZ
                    ? ParseUtcDateTime(candidate)
                    : FileNavigator::ParseExifDateTime(candidate);
                if (t != 0) {
                    return t;
                }
            }
        }
    }
    return 0;
}

int64_t ParseJpegCaptureTimeBytes(std::span<const uint8_t> bytes) {
    if (bytes.size() < 4 || bytes[0] != 0xFF || bytes[1] != 0xD8) return 0;
    static constexpr std::string_view kXmpHdr("http://ns.adobe.com/xap/1.0/\0", 29);

    int64_t xmpTime = 0;
    size_t pos = 2;
    while (pos + 2 <= bytes.size()) {
        if (bytes[pos] != 0xFF) break;
        while (pos < bytes.size() && bytes[pos] == 0xFF) ++pos;
        if (pos >= bytes.size()) break;
        const uint8_t marker = bytes[pos++];
        if (marker == 0xD9 || marker == 0xDA) break; // EOI or SOS
        if (marker == 0x00 || marker == 0x01 || (marker >= 0xD0 && marker <= 0xD7)) continue;
        if (pos + 2 > bytes.size()) break;
        const uint16_t segLen = ReadBe16(bytes.data() + pos);
        if (segLen < 2 || static_cast<size_t>(segLen) > bytes.size() - pos) break;
        const std::span<const uint8_t> payload = bytes.subspan(pos + 2, static_cast<size_t>(segLen - 2));
        if (marker == 0xE1) {
            if (payload.size() >= 14 && std::memcmp(payload.data(), "Exif\0\0", 6) == 0) {
                if (int64_t t = ParseTiffOrExifCaptureTime(payload); t != 0) return t;
            } else if (xmpTime == 0 && payload.size() > kXmpHdr.size() &&
                       std::memcmp(payload.data(), kXmpHdr.data(), kXmpHdr.size()) == 0) {
                xmpTime = ParseXmpCaptureTime(std::string_view(
                    reinterpret_cast<const char*>(payload.data() + kXmpHdr.size()),
                    payload.size() - kXmpHdr.size()));
            }
        }
        pos += static_cast<size_t>(segLen);
    }
    return xmpTime;
}

int64_t ParseWebpCaptureTimeBytes(std::span<const uint8_t> bytes) {
    if (bytes.size() < 12) return 0;
    if (std::memcmp(bytes.data(), "RIFF", 4) != 0 || std::memcmp(bytes.data() + 8, "WEBP", 4) != 0) return 0;

    int64_t xmpTime = 0;
    size_t pos = 12;
    while (pos + 8 <= bytes.size()) {
        const uint8_t* hdr = bytes.data() + pos;
        const uint32_t chunkSize = ReadLe32(hdr + 4);
        pos += 8;
        if (static_cast<size_t>(chunkSize) > bytes.size() - pos) break;
        const std::span<const uint8_t> payload = bytes.subspan(pos, chunkSize);
        if (std::memcmp(hdr, "EXIF", 4) == 0) {
            if (int64_t t = ParseTiffOrExifCaptureTime(payload); t != 0) return t;
        } else if (xmpTime == 0 && std::memcmp(hdr, "XMP ", 4) == 0) {
            xmpTime = ParseXmpCaptureTime(std::string_view(reinterpret_cast<const char*>(payload.data()), payload.size()));
        }
        const size_t step = static_cast<size_t>(chunkSize) + static_cast<size_t>(chunkSize & 1u);
        if (step > bytes.size() - pos) break;
        pos += step;
    }
    return xmpTime;
}

int64_t ParsePngCaptureTimeBytes(std::span<const uint8_t> bytes) {
    static constexpr uint8_t kPngSig[8] = { 0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A };
    if (bytes.size() < 8 || std::memcmp(bytes.data(), kPngSig, 8) != 0) return 0;

    int64_t xmpTime = 0;
    size_t pos = 8;
    while (pos + 12 <= bytes.size()) {
        const uint32_t len = ReadBe32(bytes.data() + pos);
        const uint8_t* type = bytes.data() + pos + 4;
        pos += 8;
        if (static_cast<size_t>(len) > bytes.size() - pos || bytes.size() - pos - static_cast<size_t>(len) < 4u) break;
        const std::span<const uint8_t> payload = bytes.subspan(pos, len);
        if (std::memcmp(type, "eXIf", 4) == 0) {
            if (int64_t t = ParseTiffOrExifCaptureTime(payload); t != 0) return t;
        } else if (xmpTime == 0 && std::memcmp(type, "iTXt", 4) == 0) {
            static constexpr std::string_view kXmpKw = "XML:com.adobe.xmp";
            if (payload.size() > kXmpKw.size() + 5 &&
                std::memcmp(payload.data(), kXmpKw.data(), kXmpKw.size()) == 0 &&
                payload[kXmpKw.size()] == 0 && payload[kXmpKw.size() + 1] == 0) {
                // Skip keyword\0 + compFlag(0) + compMethod(0) + langTag\0 + translatedKw\0
                size_t off = kXmpKw.size() + 3;
                while (off < payload.size() && payload[off] != 0) ++off;
                if (off < payload.size()) ++off;
                while (off < payload.size() && payload[off] != 0) ++off;
                if (off < payload.size()) ++off;
                if (off < payload.size()) {
                    xmpTime = ParseXmpCaptureTime(std::string_view(
                        reinterpret_cast<const char*>(payload.data() + off), payload.size() - off));
                }
            }
        } else if (std::memcmp(type, "IEND", 4) == 0) {
            break;
        }
        pos += static_cast<size_t>(len) + 4u; // skip CRC
    }
    return xmpTime;
}

int64_t ParseIsobmffCaptureTimeBytes(std::span<const uint8_t> bytes) {
    size_t pos = 0;
    while (pos + 8 <= bytes.size()) {
        uint64_t boxSize = ReadBe32(bytes.data() + pos);
        const uint8_t* type = bytes.data() + pos + 4;
        uint64_t hdrLen = 8;
        if (boxSize == 1) {
            if (pos + 16 > bytes.size()) break;
            boxSize = ReadBe64(bytes.data() + pos + 8);
            hdrLen = 16;
        } else if (boxSize == 0) {
            boxSize = bytes.size() - pos;
        }
        if (boxSize < hdrLen || boxSize > bytes.size() - pos) break;

        if (std::memcmp(type, "meta", 4) == 0) {
            const std::span<const uint8_t> metaBox = bytes.subspan(pos, static_cast<size_t>(boxSize));
            QuickView::Rating::IsobmffMetaLocations loc{};
            if (QuickView::Rating::ParseIsobmffMetaLocations(metaBox, loc)) {
                auto resolveSlice = [&](uint64_t off, uint64_t len, bool inIdat) -> std::span<const uint8_t> {
                    if (len == 0) return {};
                    if (inIdat) {
                        if (off > loc.idatLength || len > loc.idatLength - off) return {};
                        const uint64_t metaRel = loc.idatOffsetInMeta + off;
                        if (metaRel > metaBox.size() || len > metaBox.size() - metaRel) return {};
                        return metaBox.subspan(static_cast<size_t>(metaRel), static_cast<size_t>(len));
                    }
                    if (off > bytes.size() || len > bytes.size() - off) return {};
                    return bytes.subspan(static_cast<size_t>(off), static_cast<size_t>(len));
                };

                if (loc.hasExif) {
                    const auto exifSpan = resolveSlice(loc.exifOffset, loc.exifLength, loc.exifInIdat);
                    if (int64_t t = ParseIsoExifCaptureTime(exifSpan); t != 0) return t;
                }
                if (loc.hasXmp) {
                    const auto xmpSpan = resolveSlice(loc.xmpOffset, loc.xmpLength, loc.xmpInIdat);
                    if (!xmpSpan.empty()) {
                        if (int64_t t = ParseXmpCaptureTime(std::string_view(
                                reinterpret_cast<const char*>(xmpSpan.data()), xmpSpan.size())); t != 0) {
                            return t;
                        }
                    }
                }
            }
            break;
        }
        pos += static_cast<size_t>(boxSize);
    }
    return 0;
}

int64_t ParseJxlCaptureTimeBytes(std::span<const uint8_t> bytes) {
    static constexpr uint8_t kJxlSig[12] = {
        0x00, 0x00, 0x00, 0x0C, 'J', 'X', 'L', ' ', 0x0D, 0x0A, 0x87, 0x0A
    };
    if (bytes.size() < 12 || std::memcmp(bytes.data(), kJxlSig, 12) != 0) return 0;

    int64_t xmpTime = 0;
    size_t pos = 12;
    while (pos + 8 <= bytes.size()) {
        uint64_t boxSize = ReadBe32(bytes.data() + pos);
        const uint8_t* type = bytes.data() + pos + 4;
        size_t hdrLen = 8;
        if (boxSize == 1) {
            if (pos + 16 > bytes.size()) break;
            boxSize = ReadBe64(bytes.data() + pos + 8);
            hdrLen = 16;
        } else if (boxSize == 0) {
            boxSize = bytes.size() - pos;
        }
        if (boxSize < hdrLen || boxSize > bytes.size() - pos) break;

        const std::span<const uint8_t> payload = bytes.subspan(pos + hdrLen, static_cast<size_t>(boxSize - hdrLen));
        if (std::memcmp(type, "Exif", 4) == 0) {
            if (int64_t t = ParseIsoExifCaptureTime(payload); t != 0) return t;
        } else if (xmpTime == 0 && std::memcmp(type, "xml ", 4) == 0) {
            xmpTime = ParseXmpCaptureTime(std::string_view(
                reinterpret_cast<const char*>(payload.data()), payload.size()));
        } else if (std::memcmp(type, "brob", 4) == 0 && payload.size() > 4) {
            const bool isExif = (std::memcmp(payload.data(), "Exif", 4) == 0);
            const bool isXml = (!isExif && xmpTime == 0 && std::memcmp(payload.data(), "xml ", 4) == 0);
            if (isExif || isXml) {
                const auto decomp = QuickView::Rating::DecompressBrotliBounded(payload.subspan(4));
                if (!decomp.empty()) {
                    if (isExif) {
                        if (int64_t t = ParseIsoExifCaptureTime(decomp); t != 0) return t;
                    } else {
                        xmpTime = ParseXmpCaptureTime(std::string_view(
                            reinterpret_cast<const char*>(decomp.data()), decomp.size()));
                    }
                }
            }
        }
        pos += static_cast<size_t>(boxSize);
    }
    return xmpTime;
}

bool ReadFileSpanAt(FILE* fp, uint64_t offset, uint64_t length, std::vector<uint8_t>& out) {
    static constexpr uint64_t kMaxChunk = 2u * 1024u * 1024u;
    if (length == 0 || length > kMaxChunk) return false;
    if (_fseeki64(fp, static_cast<__int64>(offset), SEEK_SET) != 0) return false;
    out.resize(static_cast<size_t>(length));
    return fread(out.data(), 1, out.size(), fp) == out.size();
}

// Streaming JPEG APP1 (EXIF/XMP) scanner: does not require EOI in the first 64KB
// and handles large APP1/ICC segments preceding EXIF cleanly.
int64_t ReadJpegCaptureTimeStreaming(FILE* fp) {
    uint8_t soi[2];
    if (fread(soi, 1, 2, fp) != 2 || soi[0] != 0xFF || soi[1] != 0xD8) return 0;
    static constexpr std::string_view kXmpHdr("http://ns.adobe.com/xap/1.0/\0", 29);

    int64_t xmpTime = 0;
    std::vector<uint8_t> buf;
    for (int segs = 0; segs < 512; ++segs) {
        int b = fgetc(fp);
        if (b != 0xFF) break;
        while (b == 0xFF) b = fgetc(fp);
        if (b == EOF) break;
        const uint8_t marker = static_cast<uint8_t>(b);
        if (marker == 0xD9 || marker == 0xDA) break; // EOI or SOS
        if (marker == 0x00 || marker == 0x01 || (marker >= 0xD0 && marker <= 0xD7)) continue;

        uint8_t lenBytes[2];
        if (fread(lenBytes, 1, 2, fp) != 2) break;
        const uint16_t segLen = ReadBe16(lenBytes);
        if (segLen < 2) break;
        const size_t payloadLen = static_cast<size_t>(segLen - 2);

        if (marker == 0xE1 && payloadLen >= 14) {
            buf.resize(payloadLen);
            if (fread(buf.data(), 1, payloadLen, fp) != payloadLen) break;
            if (std::memcmp(buf.data(), "Exif\0\0", 6) == 0) {
                if (int64_t t = ParseTiffOrExifCaptureTime(buf); t != 0) return t;
            } else if (xmpTime == 0 && payloadLen > kXmpHdr.size() &&
                       std::memcmp(buf.data(), kXmpHdr.data(), kXmpHdr.size()) == 0) {
                xmpTime = ParseXmpCaptureTime(std::string_view(
                    reinterpret_cast<const char*>(buf.data() + kXmpHdr.size()),
                    payloadLen - kXmpHdr.size()));
            }
        } else {
            if (_fseeki64(fp, static_cast<__int64>(payloadLen), SEEK_CUR) != 0) break;
        }
    }
    return xmpTime;
}

// Streaming TIFF scanner: seeks directly to IFD0 and ExifIFD anywhere in the file
// (supports EOF IFDs common in Lightroom/Photoshop/libtiff exports > 64KB).
int64_t ReadTiffCaptureTimeStreaming(FILE* fp) {
    _fseeki64(fp, 0, SEEK_END);
    const __int64 fileSizeSigned = _ftelli64(fp);
    if (fileSizeSigned < 16) return 0;
    const uint64_t fileSize = static_cast<uint64_t>(fileSizeSigned);
    _fseeki64(fp, 0, SEEK_SET);

    uint8_t hdr[8];
    if (fread(hdr, 1, 8, fp) != 8) return 0;
    bool littleEndian = false;
    if (hdr[0] == 'I' && hdr[1] == 'I' && hdr[2] == 0x2A && hdr[3] == 0x00) {
        littleEndian = true;
    } else if (hdr[0] == 'M' && hdr[1] == 'M' && hdr[2] == 0x00 && hdr[3] == 0x2A) {
        littleEndian = false;
    } else {
        return 0;
    }

    const uint64_t ifd0Off = ReadTiff32(hdr + 4, littleEndian);
    if (ifd0Off < 8 || ifd0Off + 2 > fileSize) return 0;

    auto readAsciiAt = [&](uint64_t off, uint32_t count) -> int64_t {
        if (count < 19 || count > 256 || off > fileSize || count > fileSize - off) return 0;
        uint8_t tmp[256];
        if (_fseeki64(fp, static_cast<__int64>(off), SEEK_SET) != 0) return 0;
        if (fread(tmp, 1, count, fp) != count) return 0;
        return ParseExifDateSpan(std::span<const uint8_t>(tmp, count));
    };

    auto readIfdEntries = [&](uint64_t ifdOff, std::vector<uint8_t>& outEntries) -> size_t {
        if (ifdOff < 8 || ifdOff + 2 > fileSize) return 0;
        if (_fseeki64(fp, static_cast<__int64>(ifdOff), SEEK_SET) != 0) return 0;
        uint8_t cntBytes[2];
        if (fread(cntBytes, 1, 2, fp) != 2) return 0;
        const size_t count = (std::min<size_t>)(ReadTiff16(cntBytes, littleEndian), 1024u);
        const uint64_t byteLen = static_cast<uint64_t>(count) * 12u;
        if (byteLen == 0 || byteLen > fileSize - (ifdOff + 2)) return 0;
        outEntries.resize(static_cast<size_t>(byteLen));
        if (fread(outEntries.data(), 1, outEntries.size(), fp) != outEntries.size()) return 0;
        return count;
    };

    std::vector<uint8_t> ifdBuf;
    const size_t ifd0Count = readIfdEntries(ifd0Off, ifdBuf);
    if (ifd0Count == 0) return 0;

    uint64_t exifIfdOff = 0;
    uint64_t dtModifyOff = 0;
    uint32_t dtModifyCnt = 0;
    for (size_t i = 0; i < ifd0Count; ++i) {
        const uint8_t* entry = ifdBuf.data() + i * 12u;
        const uint16_t tag = ReadTiff16(entry, littleEndian);
        const uint16_t type = ReadTiff16(entry + 2, littleEndian);
        const uint32_t cnt = ReadTiff32(entry + 4, littleEndian);
        if (tag == 0x8769 && (type == 4 || type == 13) && cnt >= 1) {
            exifIfdOff = ReadTiff32(entry + 8, littleEndian);
        } else if (tag == 0x0132 && type == 2 && cnt >= 19 && dtModifyOff == 0) {
            dtModifyOff = ReadTiff32(entry + 8, littleEndian);
            dtModifyCnt = cnt;
        }
    }

    if (exifIfdOff >= 8) {
        const size_t exifCount = readIfdEntries(exifIfdOff, ifdBuf);
        uint64_t origOff = 0, digiOff = 0;
        uint32_t origCnt = 0, digiCnt = 0;
        for (size_t i = 0; i < exifCount; ++i) {
            const uint8_t* entry = ifdBuf.data() + i * 12u;
            const uint16_t tag = ReadTiff16(entry, littleEndian);
            const uint16_t type = ReadTiff16(entry + 2, littleEndian);
            const uint32_t cnt = ReadTiff32(entry + 4, littleEndian);
            if (type != 2 || cnt < 19) continue;
            if (tag == 0x9003 && origOff == 0) {
                origOff = ReadTiff32(entry + 8, littleEndian);
                origCnt = cnt;
            } else if (tag == 0x9004 && digiOff == 0) {
                digiOff = ReadTiff32(entry + 8, littleEndian);
                digiCnt = cnt;
            }
        }
        if (origOff != 0) {
            if (int64_t t = readAsciiAt(origOff, origCnt); t != 0) return t;
        }
        if (digiOff != 0) {
            if (int64_t t = readAsciiAt(digiOff, digiCnt); t != 0) return t;
        }
    }

    if (dtModifyOff != 0) {
        return readAsciiAt(dtModifyOff, dtModifyCnt);
    }
    return 0;
}

// Streaming RIFF chunk scanner for WebP: skips VP8/VP8L pixel payloads with O(1) seek.
int64_t ReadWebpCaptureTimeStreaming(FILE* fp) {
    uint8_t hdr[12];
    if (fread(hdr, 1, 12, fp) != 12) return 0;
    if (std::memcmp(hdr, "RIFF", 4) != 0 || std::memcmp(hdr + 8, "WEBP", 4) != 0) return 0;

    int64_t xmpTime = 0;
    std::vector<uint8_t> buf;
    uint8_t ch[8];
    while (fread(ch, 1, 8, fp) == 8) {
        const uint32_t sz = ReadLe32(ch + 4);
        const uint64_t padded = static_cast<uint64_t>(sz) + (sz & 1u);
        const bool isExif = (std::memcmp(ch, "EXIF", 4) == 0);
        const bool isXmp = (!isExif && xmpTime == 0 && std::memcmp(ch, "XMP ", 4) == 0);
        if ((isExif || isXmp) && sz > 0 && sz <= 2u * 1024u * 1024u) {
            buf.resize(sz);
            if (fread(buf.data(), 1, sz, fp) != sz) break;
            if (sz & 1u) _fseeki64(fp, 1, SEEK_CUR);
            if (isExif) {
                if (int64_t t = ParseTiffOrExifCaptureTime(buf); t != 0) return t;
            } else {
                xmpTime = ParseXmpCaptureTime(std::string_view(
                    reinterpret_cast<const char*>(buf.data()), buf.size()));
            }
        } else {
            if (_fseeki64(fp, static_cast<__int64>(padded), SEEK_CUR) != 0) break;
        }
    }
    return xmpTime;
}

// Streaming PNG chunk scanner: skips IDAT payloads with O(1) seek.
int64_t ReadPngCaptureTimeStreaming(FILE* fp) {
    static constexpr uint8_t kPngSig[8] = { 0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A };
    uint8_t sig[8];
    if (fread(sig, 1, 8, fp) != 8 || std::memcmp(sig, kPngSig, 8) != 0) return 0;

    int64_t xmpTime = 0;
    std::vector<uint8_t> buf;
    uint8_t ch[8];
    while (fread(ch, 1, 8, fp) == 8) {
        const uint32_t len = ReadBe32(ch);
        const uint8_t* type = ch + 4;
        if (std::memcmp(type, "IEND", 4) == 0) break;
        const bool isExif = (std::memcmp(type, "eXIf", 4) == 0);
        const bool isItxt = (!isExif && xmpTime == 0 && std::memcmp(type, "iTXt", 4) == 0);
        if ((isExif || isItxt) && len > 0 && len <= 2u * 1024u * 1024u) {
            buf.resize(len);
            if (fread(buf.data(), 1, len, fp) != len) break;
            _fseeki64(fp, 4, SEEK_CUR); // skip CRC
            if (isExif) {
                if (int64_t t = ParseTiffOrExifCaptureTime(buf); t != 0) return t;
            } else {
                static constexpr std::string_view kXmpKw = "XML:com.adobe.xmp";
                if (buf.size() > kXmpKw.size() + 5 &&
                    std::memcmp(buf.data(), kXmpKw.data(), kXmpKw.size()) == 0 &&
                    buf[kXmpKw.size()] == 0 && buf[kXmpKw.size() + 1] == 0) {
                    size_t off = kXmpKw.size() + 3;
                    while (off < buf.size() && buf[off] != 0) ++off;
                    if (off < buf.size()) ++off;
                    while (off < buf.size() && buf[off] != 0) ++off;
                    if (off < buf.size()) ++off;
                    if (off < buf.size()) {
                        xmpTime = ParseXmpCaptureTime(std::string_view(
                            reinterpret_cast<const char*>(buf.data() + off), buf.size() - off));
                    }
                }
            }
        } else {
            if (_fseeki64(fp, static_cast<__int64>(len) + 4, SEEK_CUR) != 0) break;
        }
    }
    return xmpTime;
}

// Streaming ISOBMFF (HEIC/HEIF/HIF/AVIF) scanner: reads 'meta' box and seeks directly to Exif/XMP item.
int64_t ReadIsobmffCaptureTimeStreaming(FILE* fp) {
    _fseeki64(fp, 0, SEEK_END);
    const __int64 fileSizeSigned = _ftelli64(fp);
    if (fileSizeSigned < 16) return 0;
    const uint64_t fileSize = static_cast<uint64_t>(fileSizeSigned);
    _fseeki64(fp, 0, SEEK_SET);

    uint64_t pos = 0;
    while (pos + 8 <= fileSize) {
        uint8_t hdr[16];
        if (_fseeki64(fp, static_cast<__int64>(pos), SEEK_SET) != 0) break;
        if (fread(hdr, 1, 8, fp) != 8) break;
        uint64_t boxSize = ReadBe32(hdr);
        uint64_t hdrLen = 8;
        if (boxSize == 1) {
            if (fread(hdr + 8, 1, 8, fp) != 8) break;
            boxSize = ReadBe64(hdr + 8);
            hdrLen = 16;
        } else if (boxSize == 0) {
            boxSize = fileSize - pos;
        }
        if (boxSize < hdrLen || boxSize > fileSize - pos) break;

        if (std::memcmp(hdr + 4, "meta", 4) == 0) {
            std::vector<uint8_t> metaBox;
            if (!ReadFileSpanAt(fp, pos, boxSize, metaBox)) break;
            QuickView::Rating::IsobmffMetaLocations loc{};
            if (!QuickView::Rating::ParseIsobmffMetaLocations(metaBox, loc)) break;

            std::vector<uint8_t> itemBuf;
            auto readItem = [&](uint64_t off, uint64_t len, bool inIdat) -> std::span<const uint8_t> {
                if (len == 0) return {};
                if (inIdat) {
                    if (off > loc.idatLength || len > loc.idatLength - off) return {};
                    const uint64_t metaRel = loc.idatOffsetInMeta + off;
                    if (metaRel > metaBox.size() || len > metaBox.size() - metaRel) return {};
                    return std::span<const uint8_t>(metaBox.data() + metaRel, static_cast<size_t>(len));
                }
                if (!ReadFileSpanAt(fp, off, len, itemBuf)) return {};
                return itemBuf;
            };

            if (loc.hasExif) {
                const auto exifSpan = readItem(loc.exifOffset, loc.exifLength, loc.exifInIdat);
                if (int64_t t = ParseIsoExifCaptureTime(exifSpan); t != 0) return t;
            }
            if (loc.hasXmp) {
                const auto xmpSpan = readItem(loc.xmpOffset, loc.xmpLength, loc.xmpInIdat);
                if (!xmpSpan.empty()) {
                    if (int64_t t = ParseXmpCaptureTime(std::string_view(
                            reinterpret_cast<const char*>(xmpSpan.data()), xmpSpan.size())); t != 0) {
                        return t;
                    }
                }
            }
            break;
        }
        pos += boxSize;
    }
    return 0;
}

// Streaming JXL container scanner: skips codestream boxes with O(1) seek.
int64_t ReadJxlCaptureTimeStreaming(FILE* fp) {
    static constexpr uint8_t kJxlSig[12] = {
        0x00, 0x00, 0x00, 0x0C, 'J', 'X', 'L', ' ', 0x0D, 0x0A, 0x87, 0x0A
    };
    _fseeki64(fp, 0, SEEK_END);
    const __int64 fileSizeSigned = _ftelli64(fp);
    if (fileSizeSigned < 20) return 0;
    const uint64_t fileSize = static_cast<uint64_t>(fileSizeSigned);
    _fseeki64(fp, 0, SEEK_SET);

    uint8_t sig[12];
    if (fread(sig, 1, 12, fp) != 12 || std::memcmp(sig, kJxlSig, 12) != 0) return 0;

    int64_t xmpTime = 0;
    std::vector<uint8_t> buf;
    uint64_t pos = 12;
    while (pos + 8 <= fileSize) {
        uint8_t hdr[16];
        if (_fseeki64(fp, static_cast<__int64>(pos), SEEK_SET) != 0) break;
        if (fread(hdr, 1, 8, fp) != 8) break;
        uint64_t boxSize = ReadBe32(hdr);
        uint64_t hdrLen = 8;
        if (boxSize == 1) {
            if (fread(hdr + 8, 1, 8, fp) != 8) break;
            boxSize = ReadBe64(hdr + 8);
            hdrLen = 16;
        } else if (boxSize == 0) {
            boxSize = fileSize - pos;
        }
        if (boxSize < hdrLen || boxSize > fileSize - pos) break;

        const uint64_t payloadLen = boxSize - hdrLen;
        const bool isExif = (std::memcmp(hdr + 4, "Exif", 4) == 0);
        const bool isXml = (!isExif && xmpTime == 0 && std::memcmp(hdr + 4, "xml ", 4) == 0);
        const bool isBrob = (!isExif && !isXml && std::memcmp(hdr + 4, "brob", 4) == 0 && payloadLen > 4);
        if (isExif || isXml) {
            if (ReadFileSpanAt(fp, pos + hdrLen, payloadLen, buf)) {
                if (isExif) {
                    if (int64_t t = ParseIsoExifCaptureTime(buf); t != 0) return t;
                } else {
                    xmpTime = ParseXmpCaptureTime(std::string_view(
                        reinterpret_cast<const char*>(buf.data()), buf.size()));
                }
            }
        } else if (isBrob) {
            // Peek the 4-byte real box type before reading potentially large brob payloads (e.g. jumb/IPTC)
            uint8_t realType[4];
            if (_fseeki64(fp, static_cast<__int64>(pos + hdrLen), SEEK_SET) == 0 &&
                fread(realType, 1, 4, fp) == 4) {
                const bool brobExif = (std::memcmp(realType, "Exif", 4) == 0);
                const bool brobXml = (!brobExif && xmpTime == 0 && std::memcmp(realType, "xml ", 4) == 0);
                if ((brobExif || brobXml) &&
                    ReadFileSpanAt(fp, pos + hdrLen + 4, payloadLen - 4, buf)) {
                    const auto decomp = QuickView::Rating::DecompressBrotliBounded(buf);
                    if (!decomp.empty()) {
                        if (brobExif) {
                            if (int64_t t = ParseIsoExifCaptureTime(decomp); t != 0) return t;
                        } else {
                            xmpTime = ParseXmpCaptureTime(std::string_view(
                                reinterpret_cast<const char*>(decomp.data()), decomp.size()));
                        }
                    }
                }
            }
        }
        pos += boxSize;
    }
    return xmpTime;
}

} // namespace

int64_t FileNavigator::ExtractCaptureTimeFromBytes(std::wstring_view ext,
                                                   std::span<const uint8_t> bytes) {
    if (bytes.empty()) return 0;

    if (QuickView::ExtEqualsIgnoreCase(ext, L".jpg") ||
        QuickView::ExtEqualsIgnoreCase(ext, L".jpeg") ||
        QuickView::ExtEqualsIgnoreCase(ext, L".jpe") ||
        QuickView::ExtEqualsIgnoreCase(ext, L".jfif")) {
        return ParseJpegCaptureTimeBytes(bytes);
    }
    if (QuickView::ExtEqualsIgnoreCase(ext, L".webp")) {
        return ParseWebpCaptureTimeBytes(bytes);
    }
    if (QuickView::ExtEqualsIgnoreCase(ext, L".png")) {
        return ParsePngCaptureTimeBytes(bytes);
    }
    if (QuickView::ExtEqualsIgnoreCase(ext, L".heic") ||
        QuickView::ExtEqualsIgnoreCase(ext, L".heif") ||
        QuickView::ExtEqualsIgnoreCase(ext, L".hif") ||
        QuickView::ExtEqualsIgnoreCase(ext, L".avif")) {
        return ParseIsobmffCaptureTimeBytes(bytes);
    }
    if (QuickView::ExtEqualsIgnoreCase(ext, L".jxl")) {
        return ParseJxlCaptureTimeBytes(bytes);
    }
    if (QuickView::ExtEqualsIgnoreCase(ext, L".tif") ||
        QuickView::ExtEqualsIgnoreCase(ext, L".tiff")) {
        return ParseTiffOrExifCaptureTime(bytes);
    }
    return 0;
}

// [RAW+JPEG Pairing] Fast, WIC-free capture time reader for rendered formats.
// Uses streaming container chunk/box seeks so metadata at EOF (common in WebP,
// TIFF, and HEIF) is found in sub-millisecond time without decoding pixels.
static int64_t ReadRenderedCaptureTime(const std::wstring& path) {
    FILE* fp = nullptr;
    _wfopen_s(&fp, path.c_str(), L"rb");
    if (!fp) return 0;

    struct FileCloser {
        FILE* f;
        ~FileCloser() { if (f) fclose(f); }
    } closer{ fp };

    const std::wstring_view ext = QuickView::ExtensionOf(path);
    if (QuickView::ExtEqualsIgnoreCase(ext, L".webp")) {
        return ReadWebpCaptureTimeStreaming(fp);
    }
    if (QuickView::ExtEqualsIgnoreCase(ext, L".png")) {
        return ReadPngCaptureTimeStreaming(fp);
    }
    if (QuickView::ExtEqualsIgnoreCase(ext, L".heic") ||
        QuickView::ExtEqualsIgnoreCase(ext, L".heif") ||
        QuickView::ExtEqualsIgnoreCase(ext, L".hif") ||
        QuickView::ExtEqualsIgnoreCase(ext, L".avif")) {
        return ReadIsobmffCaptureTimeStreaming(fp);
    }
    if (QuickView::ExtEqualsIgnoreCase(ext, L".jxl")) {
        return ReadJxlCaptureTimeStreaming(fp);
    }
    if (QuickView::ExtEqualsIgnoreCase(ext, L".jpg") ||
        QuickView::ExtEqualsIgnoreCase(ext, L".jpeg") ||
        QuickView::ExtEqualsIgnoreCase(ext, L".jpe") ||
        QuickView::ExtEqualsIgnoreCase(ext, L".jfif")) {
        return ReadJpegCaptureTimeStreaming(fp);
    }
    if (QuickView::ExtEqualsIgnoreCase(ext, L".tif") ||
        QuickView::ExtEqualsIgnoreCase(ext, L".tiff")) {
        return ReadTiffCaptureTimeStreaming(fp);
    }
    return 0;
}

void FileNavigator::StartPairVerification() {
    if (!m_hwnd || m_pairedRaws.empty() || m_watchedDir.empty()) return;

    const RawPairPolicy policy = CurrentPairPolicy();
    if (policy.verifyMode == PairVerifyMode::NameOnly) return;

    // Snapshot the pairs that still need a capture-time check in O(N)
    struct VerifyItem {
        std::wstring renderedPath;
        std::wstring rawPath;
        ImageID renderedId = 0;
    };
    std::vector<VerifyItem> todo;
    todo.reserve(m_pairedRaws.size());
    {
        std::lock_guard<std::mutex> lock(m_verifyMutex);
        const size_t n = (std::min)(m_ids.size(), m_files.size());
        for (size_t i = 0; i < n; ++i) {
            const ImageID renderedId = m_ids[i];
            auto it = m_pairedRaws.find(renderedId);
            if (it == m_pairedRaws.end()) continue;
            if (m_verifyDone.find(renderedId) != m_verifyDone.end()) continue;
            todo.push_back({ m_files[i], it->second.path, renderedId });
        }
    }
    if (todo.empty()) return;

    StopPairVerification();
    const uint32_t gen = ++m_verifyGeneration;
    const std::wstring watchedDir = m_watchedDir;
    const bool documentOnlyScan = m_documentOnlyScan;
    const HWND hwnd = m_hwnd;
    std::unordered_set<ImageID> localUnpaired;
    {
        std::lock_guard<std::mutex> lock(m_verifyMutex);
        localUnpaired = m_verifyUnpaired;
    }

    auto* token = new (std::nothrow) PairVerifyToken();
    if (!token) return;
    {
        auto& reg = GetVerifyRegistry();
        std::lock_guard<std::mutex> regLock(reg.mutex);
        auto it = reg.map.find(this);
        if (it != reg.map.end()) {
            PairVerifyToken* oldTok = it->second;
            oldTok->cancelled.store(true, std::memory_order_release);
            it->second = token;
            oldTok->Release();
        } else {
            reg.map.emplace(this, token);
        }
    }

    m_verifyThread = std::thread([self = this, token, gen, watchedDir, documentOnlyScan, hwnd,
                                  policy,
                                  localUnpaired = std::move(localUnpaired),
                                  todo = std::move(todo)]() mutable {
        (void)gen;
        struct TokenGuard {
            PairVerifyToken* tok;
            ~TokenGuard() { if (tok) tok->Release(); }
        } guard{ token };

        std::vector<ImageID> checkedIds;
        std::vector<ImageID> newUnpairedIds;
        checkedIds.reserve(todo.size());

        bool anyUnpaired = false;
        for (const auto& item : todo) {
            if (token->cancelled.load(std::memory_order_acquire)) return;

            // Never pull OneDrive/iCloud cloud-only files during background RAW+JPEG verification.
            const DWORD rAttrs = GetFileAttributesW(item.renderedPath.c_str());
            const DWORD wAttrs = GetFileAttributesW(item.rawPath.c_str());
            if (QuickView::ThumbIpc::IsCloudPlaceholderAttributes(rAttrs) ||
                QuickView::ThumbIpc::IsCloudPlaceholderAttributes(wAttrs)) {
                checkedIds.push_back(item.renderedId);
                continue;
            }

            // Rendered side: fast streaming container/EXIF parser first (covers
            // JPEG, WebP, PNG, HEIC/HEIF/HIF/AVIF, JXL, TIFF without WIC),
            // falling back to WIC only when unreadable.
            const auto fallbackReader = s_captureTimeFallback.load(std::memory_order_acquire);
            int64_t tRendered = ReadRenderedCaptureTime(item.renderedPath);
            if (tRendered == 0 && fallbackReader) {
                tRendered = fallbackReader(item.renderedPath.c_str());
            }

            if (token->cancelled.load(std::memory_order_acquire)) return;

            // Short-circuit when rendered capture time is unavailable:
            // Relaxed never fails (keep pair without opening RAW via LibRaw),
            // Strict always fails (split pair without opening RAW via LibRaw).
            if (tRendered == 0) {
                checkedIds.push_back(item.renderedId);
                if (policy.verifyMode == PairVerifyMode::Strict) {
                    newUnpairedIds.push_back(item.renderedId);
                    localUnpaired.insert(item.renderedId);
                    anyUnpaired = true;
                }
                continue;
            }

            // RAW side: always the fallback reader (LibRaw branch)
            const int64_t tRaw = fallbackReader ? fallbackReader(item.rawPath.c_str()) : 0;

            if (token->cancelled.load(std::memory_order_acquire)) return;
            checkedIds.push_back(item.renderedId);
            if (PairVerificationFails(tRendered, tRaw, policy.verifyMode)) {
                newUnpairedIds.push_back(item.renderedId);
                localUnpaired.insert(item.renderedId);
                anyUnpaired = true;
            }
        }
        if (token->cancelled.load(std::memory_order_acquire)) return;

        // If any pairs mismatched, rescan the folder snapshot strictly off-object
        // (zero access to FileNavigator members while detached/running).
        bool hasScanResult = false;
        DirectoryScanResult result;
        if (anyUnpaired) {
            std::vector<SortEntry> entries;
            std::vector<SortEntry> containerEntries;
            if (!CollectFolderEntriesWithCancel(watchedDir, documentOnlyScan,
                                                &token->cancelled, nullptr,
                                                entries, &containerEntries)) {
                return;
            }

            int sortOrder = g_runtime.SortOrder;
            bool sortDesc = g_runtime.SortDescending;
            if (sortOrder == 0) {
                struct ScopedStaCom {
                    bool owned = false;
                    ScopedStaCom() noexcept {
                        owned = SUCCEEDED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED));
                    }
                    ~ScopedStaCom() noexcept {
                        if (owned) CoUninitialize();
                    }
                } comGuard;

                int mapped = 1;
                bool mappedDesc = sortDesc;
                if (ResolveExplorerSortColumn(watchedDir, mapped, mappedDesc)) {
                    sortOrder = mapped;
                    sortDesc = mappedDesc;
                } else {
                    sortOrder = 1;
                }
            }

            if (sortOrder == 3) {
                for (auto& e : entries) {
                    if (token->cancelled.load(std::memory_order_acquire)) return;
                    const std::wstring_view ext = QuickView::ExtensionOf(e.p);
                    const bool isJpegExif =
                        QuickView::ExtEqualsIgnoreCase(ext, L".jpg") ||
                        QuickView::ExtEqualsIgnoreCase(ext, L".jpeg") ||
                        QuickView::ExtEqualsIgnoreCase(ext, L".jpe") ||
                        QuickView::ExtEqualsIgnoreCase(ext, L".jfif");
                    if (!isJpegExif) continue;
                    FILE* fp = nullptr;
                    _wfopen_s(&fp, e.p.c_str(), L"rb");
                    if (!fp) continue;
                    unsigned char buf[65536];
                    size_t bytes = fread(buf, 1, sizeof(buf), fp);
                    fclose(fp);
                    if (bytes == 0) continue;
                    easyexif::EXIFInfo info;
                    if (info.parseFrom(buf, (unsigned)bytes) == PARSE_EXIF_SUCCESS) {
                        e.exifDate = info.DateTimeOriginal;
                    }
                }
            }

            if (token->cancelled.load(std::memory_order_acquire)) return;
            SortEntries(entries, sortOrder, sortDesc);

            if (g_config.PairRawJpeg) {
                ApplyRawJpegPairing(entries, result.pairedRaws,
                                    localUnpaired.empty() ? nullptr : &localUnpaired,
                                    policy);
            }

            if (!containerEntries.empty()) {
                SortEntries(containerEntries, sortOrder, sortDesc);
                result.dirContainers = BuildInterleavedContainers(entries, containerEntries, sortOrder, sortDesc);
            }

            result.files.reserve(entries.size());
            result.sizes.reserve(entries.size());
            for (auto& e : entries) {
                result.files.push_back(std::move(e.p));
                result.sizes.push_back(e.s);
            }
            result.ids.reserve(result.files.size());
            for (const auto& f : result.files) {
                result.ids.push_back(ComputePathHash(f));
            }
            hasScanResult = true;
        }

        bool shouldNotify = false;
        {
            auto& reg = GetVerifyRegistry();
            std::lock_guard<std::mutex> regLock(reg.mutex);
            auto it = reg.map.find(self);
            if (it == reg.map.end() || it->second != token ||
                token->cancelled.load(std::memory_order_acquire)) {
                return;
            }
            {
                std::lock_guard<std::mutex> lock(self->m_verifyMutex);
                for (ImageID id : checkedIds) self->m_verifyDone.insert(id);
                for (ImageID id : newUnpairedIds) self->m_verifyUnpaired.insert(id);
            }
            if (hasScanResult) {
                std::lock_guard<std::mutex> lock(self->m_scanResultMutex);
                self->m_pendingScanResult = std::move(result);
                shouldNotify = true;
            }
        }
        if (shouldNotify && hwnd && IsWindow(hwnd)) {
            PostMessageW(hwnd, WM_NAVIGATOR_DIR_CHANGED, 0, 0);
        }
    });
}

void FileNavigator::StopPairVerification(bool forceSync) {
    ++m_verifyGeneration; // cancel the running pass, if any
    PairVerifyToken* oldTok = nullptr;
    {
        auto& reg = GetVerifyRegistry();
        std::lock_guard<std::mutex> regLock(reg.mutex);
        auto it = reg.map.find(this);
        if (it != reg.map.end()) {
            oldTok = it->second;
            oldTok->cancelled.store(true, std::memory_order_release);
            reg.map.erase(it);
        }
    }
    if (oldTok) {
        oldTok->Release();
    }
    if (m_verifyThread.joinable()) {
        if (forceSync) {
            m_verifyThread.join();
        } else {
            m_verifyThread.detach();
        }
    }
}

void FileNavigator::ResetPairVerificationCache() {
    StopPairVerification();
    std::lock_guard<std::mutex> lock(m_verifyMutex);
    m_verifyDone.clear();
    m_verifyUnpaired.clear();
}

FileNavigator::RawPairPolicy FileNavigator::RawPairPolicy::Default() {
    RawPairPolicy p;
    p.extensions.reserve(QuickView::RENDERED_PAIR_EXTENSIONS.size());
    for (const auto ext : QuickView::RENDERED_PAIR_EXTENSIONS) {
        p.extensions.emplace_back(ext);
    }
    p.matchAnyImage = false;
    p.verifyMode = PairVerifyMode::Strict;
    p.multiMatchMode = PairMultiMatchMode::StrictSingle;
    return p;
}

std::wstring FileNavigator::RawPairPolicy::NormalizeExtensionsCsv(std::wstring_view csv) {
    std::vector<std::wstring> tokens;
    size_t pos = 0;
    while (pos < csv.size()) {
        while (pos < csv.size() && (csv[pos] == L',' || csv[pos] == L';' || csv[pos] == L' ' || csv[pos] == L'\t')) {
            ++pos;
        }
        if (pos >= csv.size()) break;
        const size_t start = pos;
        while (pos < csv.size() && csv[pos] != L',' && csv[pos] != L';' && csv[pos] != L' ' && csv[pos] != L'\t') {
            ++pos;
        }
        std::wstring_view tok = csv.substr(start, pos - start);
        if (tok.empty()) continue;

        std::wstring norm;
        if (tok == L"*") {
            norm = L"*";
        } else {
            if (tok.front() != L'.') norm.push_back(L'.');
            for (wchar_t ch : tok) {
                norm.push_back(static_cast<wchar_t>(std::towlower(ch)));
            }
            if (norm.size() <= 1) continue; // ignore bare "."
        }

        if (std::find(tokens.begin(), tokens.end(), norm) == tokens.end()) {
            tokens.push_back(std::move(norm));
        }
    }

    std::wstring out;
    for (size_t i = 0; i < tokens.size(); ++i) {
        if (i > 0) out.push_back(L',');
        out.append(tokens[i]);
    }
    return out;
}

FileNavigator::RawPairPolicy FileNavigator::RawPairPolicy::FromConfig(std::wstring_view csv,
                                                                      int verifyMode,
                                                                      int multiMatchMode) {
    RawPairPolicy p;
    const std::wstring norm = NormalizeExtensionsCsv(csv);
    size_t pos = 0;
    while (pos < norm.size()) {
        size_t comma = norm.find(L',', pos);
        if (comma == std::wstring::npos) comma = norm.size();
        const std::wstring_view tok(norm.data() + pos, comma - pos);
        if (tok == L"*") {
            p.matchAnyImage = true;
        } else if (!tok.empty() && !QuickView::IsRawExtension(tok)) {
            p.extensions.emplace_back(tok);
        }
        pos = (comma < norm.size()) ? (comma + 1) : norm.size();
    }

    if (verifyMode == static_cast<int>(PairVerifyMode::Relaxed)) {
        p.verifyMode = PairVerifyMode::Relaxed;
    } else if (verifyMode == static_cast<int>(PairVerifyMode::NameOnly)) {
        p.verifyMode = PairVerifyMode::NameOnly;
    } else {
        p.verifyMode = PairVerifyMode::Strict;
    }

    p.multiMatchMode = (multiMatchMode == static_cast<int>(PairMultiMatchMode::PickByPriority))
        ? PairMultiMatchMode::PickByPriority
        : PairMultiMatchMode::StrictSingle;
    return p;
}

bool FileNavigator::RawPairPolicy::MatchesRendered(std::wstring_view ext) const {
    if (ext.empty() || QuickView::IsRawExtension(ext)) return false;
    if (matchAnyImage) {
        return QuickView::IsPlaylistImageExtension(ext) ||
               QuickView::PluginHost::Instance().IsPluginImageExtension(ext);
    }
    for (const auto& allowed : extensions) {
        if (QuickView::ExtEqualsIgnoreCase(ext, allowed)) return true;
    }
    return false;
}

int FileNavigator::RawPairPolicy::PriorityOf(std::wstring_view ext) const {
    if (ext.empty() || QuickView::IsRawExtension(ext)) return (std::numeric_limits<int>::max)();
    for (size_t i = 0; i < extensions.size(); ++i) {
        if (QuickView::ExtEqualsIgnoreCase(ext, extensions[i])) {
            return static_cast<int>(i);
        }
    }
    if (matchAnyImage && (QuickView::IsPlaylistImageExtension(ext) ||
                          QuickView::PluginHost::Instance().IsPluginImageExtension(ext))) {
        static constexpr std::array<std::wstring_view, 11> kFallbackOrder = {
            L".jpg", L".jpeg", L".heic", L".heif", L".hif",
            L".webp", L".avif", L".jxl", L".png", L".tif", L".tiff"
        };
        for (size_t i = 0; i < kFallbackOrder.size(); ++i) {
            if (QuickView::ExtEqualsIgnoreCase(ext, kFallbackOrder[i])) {
                return 1000 + static_cast<int>(i);
            }
        }
        return 2000;
    }
    return (std::numeric_limits<int>::max)();
}

void FileNavigator::ApplyRawJpegPairing(std::vector<SortEntry>& entries,
                                        std::unordered_map<ImageID, PairedRaw>& outPairedRaws,
                                        const std::unordered_set<ImageID>* skipRendered,
                                        const RawPairPolicy& policy) {
    outPairedRaws.clear();
    if (policy.Empty() || entries.size() < 2) return;

    // Early exit: pairing is only possible when the folder mixes camera RAWs
    // with matching rendered stills. One cheap in-memory pass, no I/O.
    bool anyRaw = false, anyRendered = false;
    for (const auto& e : entries) {
        anyRaw = anyRaw || QuickView::IsRawExtension(e.t);
        anyRendered = anyRendered || policy.MatchesRendered(e.t);
        if (anyRaw && anyRendered) break;
    }
    if (!anyRaw || !anyRendered) return;

    // DOD: flat contiguous candidate array with zero per-file wstring allocations
    // and zero unordered_map node allocations.
    struct PairCandidate {
        uint64_t stemHash;
        uint32_t entryIdx;
        uint32_t stemOffset;
        uint32_t stemLen;
        int prio;
        bool isRaw;
    };

    auto hashStemCi = [](const wchar_t* data, size_t len) noexcept -> uint64_t {
        uint64_t h = 14695981039346656037ULL;
        for (size_t i = 0; i < len; ++i) {
            wchar_t c = data[i];
            // Fast ASCII lowercase avoids CRT locale lookup on hot path
            if (c >= L'A' && c <= L'Z') {
                c = static_cast<wchar_t>(c + (L'a' - L'A'));
            } else if (c >= 0x80) {
                c = static_cast<wchar_t>(std::towlower(c));
            }
            h ^= static_cast<uint64_t>(static_cast<uint16_t>(c));
            h *= 1099511628211ULL;
        }
        return h;
    };

    std::vector<PairCandidate> cands;
    cands.reserve(entries.size());
    for (uint32_t i = 0; i < static_cast<uint32_t>(entries.size()); ++i) {
        const auto& e = entries[i];
        const bool isRaw = QuickView::IsRawExtension(e.t);
        const bool isRendered = !isRaw && policy.MatchesRendered(e.t);
        if (!isRaw && !isRendered) continue;

        const size_t sep = e.p.find_last_of(L"\\/");
        const size_t start = (sep == std::wstring::npos) ? 0 : sep + 1;
        const size_t stemLen = (e.p.size() >= start + e.t.size()) ? (e.p.size() - start - e.t.size()) : 0;
        if (stemLen == 0) continue;

        cands.push_back(PairCandidate{
            hashStemCi(e.p.data() + start, stemLen),
            i,
            static_cast<uint32_t>(start),
            static_cast<uint32_t>(stemLen),
            isRaw ? 0 : policy.PriorityOf(e.t),
            isRaw
        });
    }
    if (cands.size() < 2) return;

    std::sort(cands.begin(), cands.end(), [](const PairCandidate& a, const PairCandidate& b) noexcept {
        return a.stemHash < b.stemHash;
    });

    auto stemsEqualCi = [&](const PairCandidate& a, const PairCandidate& b) noexcept -> bool {
        if (a.stemLen != b.stemLen) return false;
        return _wcsnicmp(entries[a.entryIdx].p.data() + a.stemOffset,
                         entries[b.entryIdx].p.data() + b.stemOffset,
                         a.stemLen) == 0;
    };

    std::vector<uint8_t> hide(entries.size(), 0);
    std::vector<uint8_t> bucketVisited;

    auto tryFoldGroup = [&](int rawIdx, int renderedIdx, int rawCount, int renderedCount) {
        if (rawCount != 1) return;
        if (policy.multiMatchMode == PairMultiMatchMode::StrictSingle) {
            if (renderedCount != 1) return;
        } else {
            if (renderedCount < 1 || renderedIdx < 0) return;
        }
        const SortEntry& raw = entries[rawIdx];
        const SortEntry& rendered = entries[renderedIdx];
        const ImageID renderedId = ComputePathHash(rendered.p);
        if (skipRendered && skipRendered->find(renderedId) != skipRendered->end()) return;
        outPairedRaws.emplace(renderedId, PairedRaw{ raw.p, raw.s, ComputePathHash(raw.p) });
        hide[rawIdx] = 1;
    };

    const size_t total = cands.size();
    for (size_t i = 0; i < total; ) {
        size_t j = i + 1;
        while (j < total && cands[j].stemHash == cands[i].stemHash) ++j;
        const size_t span = j - i;

        if (span == 2) {
            // Common fast path: exactly 2 candidates share this stemHash
            const auto& a = cands[i];
            const auto& b = cands[i + 1];
            if (a.isRaw != b.isRaw && stemsEqualCi(a, b)) {
                const int rawIdx = a.isRaw ? static_cast<int>(a.entryIdx) : static_cast<int>(b.entryIdx);
                const int renIdx = a.isRaw ? static_cast<int>(b.entryIdx) : static_cast<int>(a.entryIdx);
                tryFoldGroup(rawIdx, renIdx, 1, 1);
            }
        } else if (span > 2) {
            // Multiple candidates share stemHash (multi-preview or rare 64-bit hash collision)
            bucketVisited.assign(span, 0);
            for (size_t a = 0; a < span; ++a) {
                if (bucketVisited[a]) continue;
                int rawIdx = -1;
                int renderedIdx = -1;
                int bestRenderedPrio = (std::numeric_limits<int>::max)();
                int rawCount = 0;
                int renderedCount = 0;

                for (size_t b = a; b < span; ++b) {
                    if (bucketVisited[b]) continue;
                    if (b != a && !stemsEqualCi(cands[i + a], cands[i + b])) continue;
                    bucketVisited[b] = 1;
                    const auto& c = cands[i + b];
                    if (c.isRaw) {
                        ++rawCount;
                        rawIdx = static_cast<int>(c.entryIdx);
                    } else {
                        ++renderedCount;
                        // In PickByPriority mode, skip previously verification-failed rendered candidates
                        // so the next highest-priority matching preview can be paired instead.
                        if (policy.multiMatchMode == PairMultiMatchMode::PickByPriority && skipRendered) {
                            const ImageID candId = ComputePathHash(entries[c.entryIdx].p);
                            if (skipRendered->find(candId) != skipRendered->end()) {
                                continue;
                            }
                        }
                        if (renderedIdx < 0 || c.prio < bestRenderedPrio ||
                            (c.prio == bestRenderedPrio &&
                             _wcsicmp(entries[c.entryIdx].p.c_str(), entries[renderedIdx].p.c_str()) < 0)) {
                            bestRenderedPrio = c.prio;
                            renderedIdx = static_cast<int>(c.entryIdx);
                        }
                    }
                }
                tryFoldGroup(rawIdx, renderedIdx, rawCount, renderedCount);
            }
        }
        i = j;
    }
    if (outPairedRaws.empty()) return;

    // Drop the hidden RAW entries, preserving sort order.
    std::vector<SortEntry> kept;
    kept.reserve(entries.size() - outPairedRaws.size());
    for (size_t i = 0; i < entries.size(); ++i) {
        if (!hide[i]) kept.push_back(std::move(entries[i]));
    }
    entries = std::move(kept);
}

bool FileNavigator::ResolveExplorerSortColumn(const std::wstring& targetDir, int& sortOrder, bool& sortDesc) {
    ExplorerFolderView view;
    if (!view.Open(targetDir)) return false;
    return view.GetSortColumn(sortOrder, sortDesc);
}

void FileNavigator::SortEntries(std::vector<SortEntry>& entries, int sortOrder, bool sortDesc, const std::wstring& dirPath) {
    // Helper to get pointer to null-terminated file/entry name substring to avoid dynamic allocations
    auto getSortNamePtr = [](const std::wstring& path) -> LPCWSTR {
        size_t lastPipe = path.find_last_of(L'|');
        if (lastPipe != std::wstring::npos) {
            return path.c_str() + lastPipe + 1;
        }
        size_t lastSlash = path.find_last_of(L"\\/");
        if (lastSlash != std::wstring::npos) {
            return path.c_str() + lastSlash + 1;
        }
        return path.c_str();
    };

    // Auto: adopt Explorer's sort *column* (one COM query). Never walk the
    // folder's item list — that is O(files) shell binds and freezes 40k+ dirs.
    if (sortOrder == 0) {
        int mapped = 1;
        bool mappedDesc = sortDesc;
        if (!dirPath.empty() && ResolveExplorerSortColumn(dirPath, mapped, mappedDesc)) {
            sortOrder = mapped;
            sortDesc = mappedDesc;
        } else {
            sortOrder = 1;
        }
    }

    std::sort(entries.begin(), entries.end(), [sortOrder, sortDesc, &getSortNamePtr](const SortEntry& a, const SortEntry& b){
        int cmp = 0;
        LPCWSTR nameA = getSortNamePtr(a.p);
        LPCWSTR nameB = getSortNamePtr(b.p);
        switch (sortOrder) {
            case 0: // leftover Auto — treat as name
            case 1: // Name
                cmp = StrCmpLogicalW(nameA, nameB);
                break;
            case 2: // Modified
                if (a.m < b.m) cmp = -1;
                else if (a.m > b.m) cmp = 1;
                else cmp = StrCmpLogicalW(nameA, nameB); // Fallback
                break;
            case 3: // Date Taken
                if (a.exifDate.empty() && !b.exifDate.empty()) cmp = 1; // Empty goes last
                else if (!a.exifDate.empty() && b.exifDate.empty()) cmp = -1;
                else {
                    cmp = a.exifDate.compare(b.exifDate);
                    if (cmp == 0) cmp = StrCmpLogicalW(nameA, nameB);
                }
                break;
            case 4: // Size
                if (a.s < b.s) cmp = -1;
                else if (a.s > b.s) cmp = 1;
                else cmp = StrCmpLogicalW(nameA, nameB);
                break;
            case 5: // Type
                cmp = StrCmpLogicalW(a.t.c_str(), b.t.c_str());
                if (cmp == 0) cmp = StrCmpLogicalW(nameA, nameB);
                break;
        }

        if (sortDesc) return cmp > 0;
        return cmp < 0;
    });
}

std::wstring_view FileNavigator::GetPhysicalHostPath(std::wstring_view vfsPath) {
    auto pos = vfsPath.find(L'|');
    if (pos != std::wstring_view::npos) {
        return vfsPath.substr(0, pos);
    }
    return vfsPath;
}

std::wstring FileNavigator::FormatCrossFolderMessage(bool next, std::wstring_view targetPath) {
    std::wstring_view containerName;
    const std::wstring_view physical = GetPhysicalHostPath(targetPath);
    if (physical.size() < targetPath.size() || QuickView::IsArchivePath(physical)) {
        // Archive VFS virtual path or direct archive path: display the archive filename
        containerName = QuickView::FileNameView(physical);
    } else {
        // Standard image path inside a folder: display the parent folder name
        containerName = QuickView::FileNameView(QuickView::ParentPathView(physical));
    }
    std::wstring msg;
    msg.reserve(containerName.size() + 24);
    if (next) {
        msg.append(L">>> Entering [");
        msg.append(containerName);
        msg.append(L"] >>>");
    } else {
        msg.append(L"<<< Entering [");
        msg.append(containerName);
        msg.append(L"] <<<");
    }
    return msg;
}

void FileNavigator::ResolveSortParamsGuarded(const std::wstring& dirPath, int& sortOrder, bool& sortDesc) const {
    sortOrder = g_runtime.SortOrder;
    sortDesc = g_runtime.SortDescending;
    if (sortOrder == 0) {
        int mapped = 1;
        bool mappedDesc = sortDesc;
        // Guard cross-process Explorer COM RPC against STA re-entrancy (fix d3e531b)
        ScopedExplorerComGuard comGuard(m_inExplorerComCall);
        if (comGuard.acquired && !dirPath.empty() && ResolveExplorerSortColumn(dirPath, mapped, mappedDesc)) {
            sortOrder = mapped;
            sortDesc = mappedDesc;
        } else {
            sortOrder = 1;
        }
    }
}

namespace {

constexpr bool IsJpegExifExtension(std::wstring_view ext) noexcept {
    return QuickView::ExtEqualsIgnoreCase(ext, L".jpg") ||
           QuickView::ExtEqualsIgnoreCase(ext, L".jpeg") ||
           QuickView::ExtEqualsIgnoreCase(ext, L".jpe") ||
           QuickView::ExtEqualsIgnoreCase(ext, L".jfif");
}

int CompareImageMeta(
    const wchar_t* nameA, uintmax_t sizeA, uint64_t mtimeA, const std::wstring& extA, const std::string& exifA,
    const wchar_t* nameB, uintmax_t sizeB, uint64_t mtimeB, const std::wstring& extB, const std::string& exifB,
    int sortOrder, bool sortDesc) {
    int cmp = 0;
    switch (sortOrder) {
        case 0:
        case 1:
            cmp = StrCmpLogicalW(nameA, nameB);
            break;
        case 2:
            if (mtimeA < mtimeB) cmp = -1;
            else if (mtimeA > mtimeB) cmp = 1;
            else cmp = StrCmpLogicalW(nameA, nameB);
            break;
        case 3:
            if (exifA.empty() && !exifB.empty()) cmp = 1;
            else if (!exifA.empty() && exifB.empty()) cmp = -1;
            else {
                cmp = exifA.compare(exifB);
                if (cmp == 0) cmp = StrCmpLogicalW(nameA, nameB);
            }
            break;
        case 4:
            if (sizeA < sizeB) cmp = -1;
            else if (sizeA > sizeB) cmp = 1;
            else cmp = StrCmpLogicalW(nameA, nameB);
            break;
        case 5:
            cmp = StrCmpLogicalW(extA.c_str(), extB.c_str());
            if (cmp == 0) cmp = StrCmpLogicalW(nameA, nameB);
            break;
        default:
            cmp = StrCmpLogicalW(nameA, nameB);
            break;
    }
    return sortDesc ? -cmp : cmp;
}

std::string ReadExifDateTakenFast(const std::wstring& filePath) {
    FILE* fp = nullptr;
    _wfopen_s(&fp, filePath.c_str(), L"rb");
    if (!fp) return {};
    unsigned char buf[65536];
    const size_t bytes = fread(buf, 1, sizeof(buf), fp);
    fclose(fp);
    if (bytes == 0) return {};
    easyexif::EXIFInfo info;
    if (info.parseFrom(buf, static_cast<unsigned>(bytes)) == PARSE_EXIF_SUCCESS) {
        return info.DateTimeOriginal;
    }
    return {};
}

} // namespace

std::vector<FileNavigator::InterleavedContainer> FileNavigator::BuildInterleavedContainers(
    const std::vector<SortEntry>& sortedFiles,
    const std::vector<SortEntry>& sortedContainers,
    int sortOrder,
    bool sortDesc) {
    std::vector<InterleavedContainer> out;
    if (sortedContainers.empty()) return out;
    out.reserve(sortedContainers.size());

    auto getNamePtr = [](const std::wstring& path) -> const wchar_t* {
        const size_t lastPipe = path.find_last_of(L'|');
        if (lastPipe != std::wstring::npos) return path.c_str() + lastPipe + 1;
        const size_t lastSlash = path.find_last_of(L"\\/");
        if (lastSlash != std::wstring::npos) return path.c_str() + lastSlash + 1;
        return path.c_str();
    };

    // O(F + C) merge matching SortEntries comparator so container slots stay exact for all sort modes
    size_t fileIdx = 0;
    const size_t fileCount = sortedFiles.size();
    for (const auto& ce : sortedContainers) {
        const wchar_t* cName = getNamePtr(ce.p);
        while (fileIdx < fileCount) {
            const auto& fe = sortedFiles[fileIdx];
            const int cmp = CompareImageMeta(
                getNamePtr(fe.p), fe.s, fe.m, fe.t, fe.exifDate,
                cName, ce.s, ce.m, ce.t, ce.exifDate,
                sortOrder, sortDesc);
            if (cmp < 0) {
                ++fileIdx;
            } else {
                break;
            }
        }
        out.push_back(InterleavedContainer{ static_cast<int>(fileIdx), ce.p });
    }
    return out;
}

std::wstring FileNavigator::PickEdgeImageInFolder(const std::wstring& dirPath, bool wantLast, int sortOrder, bool sortDesc) {
    if (dirPath.empty()) return {};
    const std::wstring pattern = QuickView::JoinPath(dirPath, L"*");
    WIN32_FIND_DATAW ffd{};
    HANDLE hFind = FindFirstFileExW(pattern.c_str(), FindExInfoBasic, &ffd, FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
    if (hFind == INVALID_HANDLE_VALUE) return {};

    // Never stall the UI thread reading EXIF from thousands of files (fix #241 / 40k folders):
    // for DateTaken sort, cap synchronous EXIF probing to small folders (<= 64 files) and fall back
    // to free NTFS mtime ordering for large folders; the background watcher computes full EXIF order.
    constexpr size_t kSyncExifFileLimit = 64;
    struct SmallExifCand {
        std::wstring name;
        uintmax_t size = 0;
        uint64_t mtime = 0;
        bool isJpeg = false;
    };
    std::vector<SmallExifCand> exifCands;
    bool exifOverflowed = false;
    if (sortOrder == 3) {
        exifCands.reserve(kSyncExifFileLimit);
    }

    const int fastSortOrder = (sortOrder == 3) ? 2 : ((sortOrder == 0) ? 1 : sortOrder);

    bool hasBest = false;
    std::wstring bestName;
    uintmax_t bestSize = 0;
    uint64_t bestMtime = 0;
    std::wstring bestExt;

    std::wstring extLowerBuf;
    extLowerBuf.reserve(16);
    static const std::string kEmptyExif;

    do {
        if (ffd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;

        const std::wstring_view name(ffd.cFileName);
        const std::wstring_view ext = QuickView::ExtensionOf(name);
        if (!QuickView::IsPlaylistImageExtension(ext) &&
            !QuickView::PluginHost::Instance().IsPluginImageExtension(ext)) {
            continue;
        }

        const uintmax_t size = (static_cast<uintmax_t>(ffd.nFileSizeHigh) << 32) | ffd.nFileSizeLow;
        const uint64_t mtime = QuickView::FileTimePartsToTicks(ffd.ftLastWriteTime.dwLowDateTime, ffd.ftLastWriteTime.dwHighDateTime);

        if (sortOrder == 3 && !exifOverflowed) {
            if (exifCands.size() < kSyncExifFileLimit) {
                exifCands.push_back(SmallExifCand{ std::wstring(name), size, mtime, IsJpegExifExtension(ext) });
            } else {
                exifOverflowed = true;
                exifCands.clear();
            }
        }

        extLowerBuf.clear();
        if (fastSortOrder == 5) {
            for (wchar_t c : ext) extLowerBuf.push_back(QuickView::ToLowerAscii(c));
        }

        if (!hasBest) {
            hasBest = true;
            bestName.assign(name);
            bestSize = size;
            bestMtime = mtime;
            bestExt = extLowerBuf;
        } else {
            const int cmp = CompareImageMeta(
                ffd.cFileName, size, mtime, extLowerBuf, kEmptyExif,
                bestName.c_str(), bestSize, bestMtime, bestExt, kEmptyExif,
                fastSortOrder, sortDesc);
            const bool isBetter = wantLast ? (cmp > 0) : (cmp < 0);
            if (isBetter) {
                bestName.assign(name);
                bestSize = size;
                bestMtime = mtime;
                bestExt = extLowerBuf;
            }
        }
    } while (FindNextFileW(hFind, &ffd));
    FindClose(hFind);

    if (!hasBest) return {};

    // Small folder under DateTaken sort: refine winner using EXIF on JPEG candidates only
    if (sortOrder == 3 && !exifOverflowed && !exifCands.empty()) {
        bool hasExifBest = false;
        std::wstring exifBestName;
        uintmax_t exifBestSize = 0;
        uint64_t exifBestMtime = 0;
        std::string exifBestDate;
        static const std::wstring kEmptyExt;

        for (const auto& c : exifCands) {
            std::string curDate = c.isJpeg ? ReadExifDateTakenFast(QuickView::JoinPath(dirPath, c.name)) : std::string{};
            if (!hasExifBest) {
                hasExifBest = true;
                exifBestName = c.name;
                exifBestSize = c.size;
                exifBestMtime = c.mtime;
                exifBestDate = std::move(curDate);
            } else {
                const int cmp = CompareImageMeta(
                    c.name.c_str(), c.size, c.mtime, kEmptyExt, curDate,
                    exifBestName.c_str(), exifBestSize, exifBestMtime, kEmptyExt, exifBestDate,
                    3, sortDesc);
                const bool isBetter = wantLast ? (cmp > 0) : (cmp < 0);
                if (isBetter) {
                    exifBestName = c.name;
                    exifBestSize = c.size;
                    exifBestMtime = c.mtime;
                    exifBestDate = std::move(curDate);
                }
            }
        }
        if (hasExifBest) {
            bestName = std::move(exifBestName);
        }
    }

    std::wstring result = QuickView::JoinPath(dirPath, bestName);
    // Respect RAW+JPEG pairing so landing on a paired RAW opens its rendered sibling directly
    if (g_config.PairRawJpeg && QuickView::IsRawExtension(QuickView::ExtensionOf(bestName))) {
        std::wstring rendered = UniqueRenderedSibling(result, CurrentPairPolicy());
        if (!rendered.empty()) {
            return rendered;
        }
    }
    return result;
}

std::wstring FileNavigator::PickEdgeImageInArchive(const std::wstring& archivePath, bool wantLast) {
    if (archivePath.empty()) return {};
    const DWORD attrs = GetFileAttributesW(archivePath.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES || QuickView::ThumbIpc::IsCloudPlaceholderAttributes(attrs)) {
        return {};
    }

    std::unique_ptr<QuickView::IArchive> archive;
    const std::wstring_view archExt = QuickView::ExtensionOf(archivePath);
    if (QuickView::ExtEqualsIgnoreCase(archExt, L".cbr") || QuickView::ExtEqualsIgnoreCase(archExt, L".rar")) {
        archive = std::make_unique<QuickView::RarArchive>(archivePath);
    } else {
        archive = std::make_unique<QuickView::ZipArchive>(archivePath);
    }
    if (!archive || !archive->IsValid()) return {};

    int sortOrder = g_runtime.SortOrder;
    bool sortDesc = g_runtime.SortDescending;
    if (g_config.SortArchivesByNameAscending) {
        sortOrder = 1;
        sortDesc = false;
    } else if (sortOrder == 0 || sortOrder == 3) {
        sortOrder = 1;
    }

    const size_t numEntries = archive->GetEntryCount();
    bool hasBest = false;
    size_t bestIdx = 0;
    std::wstring bestName;
    uintmax_t bestSize = 0;
    std::wstring bestExt;

    std::wstring extWide;
    extWide.reserve(16);

    for (size_t i = 0; i < numEntries; ++i) {
        const std::string_view nameView = archive->GetEntryNameView(i);
        const size_t lastDot = nameView.find_last_of('.');
        if (lastDot == std::string_view::npos) continue;
        const size_t lastSep = nameView.find_last_of("/\\");
        if (lastSep != std::string_view::npos && lastSep > lastDot) continue;

        const std::string_view extUtf8 = nameView.substr(lastDot);
        extWide.clear();
        for (char c : extUtf8) {
            extWide.push_back(QuickView::ToLowerAscii(static_cast<wchar_t>(static_cast<uint8_t>(c))));
        }

        if (!QuickView::IsPlaylistImageExtension(extWide) &&
            !QuickView::PluginHost::Instance().IsPluginImageExtension(extWide)) {
            continue;
        }

        std::wstring entryName = archive->GetEntryName(i);
        const uintmax_t entrySize = archive->GetEntry(i).uncompSize;

        if (!hasBest) {
            hasBest = true;
            bestIdx = i;
            bestName = std::move(entryName);
            bestSize = entrySize;
            bestExt = extWide;
        } else {
            static const std::string kEmptyExif;
            const int cmp = CompareImageMeta(
                entryName.c_str(), entrySize, 0, extWide, kEmptyExif,
                bestName.c_str(), bestSize, 0, bestExt, kEmptyExif,
                sortOrder, sortDesc);
            const bool isBetter = wantLast ? (cmp > 0) : (cmp < 0);
            if (isBetter) {
                bestIdx = i;
                bestName = std::move(entryName);
                bestSize = entrySize;
                bestExt = extWide;
            }
        }
    }

    if (!hasBest) return {};
    return archivePath + L"|" + std::to_wstring(bestIdx) + L"|" + bestName;
}

std::wstring FileNavigator::FindAdjacentEntryInDir(
    std::wstring_view parentDir,
    std::wstring_view currentEntryName,
    bool includeImages,
    bool next,
    bool wantLastImage,
    bool allowLoop) const {
    if (parentDir.empty()) return {};

    const std::wstring pattern = QuickView::JoinPath(parentDir, L"*");
    WIN32_FIND_DATAW ffd{};
    HANDLE hFind = FindFirstFileExW(pattern.c_str(), FindExInfoBasic, &ffd, FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
    if (hFind == INVALID_HANDLE_VALUE) return {};

    struct DirEntry {
        std::wstring name;     // Relative name only (avoid per-item full path allocations)
        uint64_t mtime = 0;
        uintmax_t size = 0;
        std::wstring extLower;
        bool isDir = false;
        bool isArchive = false;
    };

    std::vector<DirEntry> candidates;
    candidates.reserve(64);

    bool foundCurrent = false;
    DirEntry currentEntry;

    do {
        if (ffd.cFileName[0] == L'.' &&
            (ffd.cFileName[1] == L'\0' || (ffd.cFileName[1] == L'.' && ffd.cFileName[2] == L'\0'))) {
            continue;
        }

        const bool isDir = (ffd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
        const std::wstring_view name(ffd.cFileName);
        const bool isCurrentMatch = !currentEntryName.empty() && !foundCurrent &&
            name.size() == currentEntryName.size() &&
            _wcsnicmp(name.data(), currentEntryName.data(), name.size()) == 0;

        std::wstring_view ext;
        bool isArchive = false;
        if (!isDir) {
            ext = QuickView::ExtensionOf(name);
            isArchive = QuickView::IsArchiveExtension(ext);
            if (!isArchive && !isCurrentMatch) {
                if (!includeImages) continue;
                if (!QuickView::IsPlaylistImageExtension(ext) &&
                    !QuickView::PluginHost::Instance().IsPluginImageExtension(ext)) {
                    continue;
                }
            }
        }

        DirEntry entry;
        entry.name.assign(name);
        entry.mtime = QuickView::FileTimePartsToTicks(ffd.ftLastWriteTime.dwLowDateTime, ffd.ftLastWriteTime.dwHighDateTime);
        entry.size = isDir ? 0 : ((static_cast<uintmax_t>(ffd.nFileSizeHigh) << 32) | ffd.nFileSizeLow);
        entry.isDir = isDir;
        entry.isArchive = isArchive;
        if (!isDir) {
            entry.extLower.reserve(ext.size());
            for (wchar_t c : ext) entry.extLower.push_back(QuickView::ToLowerAscii(c));
        }

        if (isCurrentMatch) {
            foundCurrent = true;
            currentEntry = std::move(entry);
            continue; // Exclude current entry itself from candidates
        }

        candidates.push_back(std::move(entry));
    } while (FindNextFileW(hFind, &ffd));
    FindClose(hFind);

    if (candidates.empty()) return {};

    int sortOrder = 1;
    bool sortDesc = false;
    ResolveSortParamsGuarded(std::wstring(parentDir), sortOrder, sortDesc);

    if (!currentEntryName.empty() && !foundCurrent) {
        currentEntry.name.assign(currentEntryName);
        const std::wstring_view curExt = QuickView::ExtensionOf(currentEntryName);
        currentEntry.isArchive = QuickView::IsArchiveExtension(curExt);
        currentEntry.isDir = curExt.empty();
        if (!curExt.empty()) {
            for (wchar_t c : curExt) currentEntry.extLower.push_back(QuickView::ToLowerAscii(c));
        }
    }

    auto compareEntries = [sortOrder, sortDesc](const DirEntry& a, const DirEntry& b) {
        int cmp = 0;
        switch (sortOrder) {
            case 0:
            case 1:
            case 3:
                cmp = StrCmpLogicalW(a.name.c_str(), b.name.c_str());
                break;
            case 2:
                if (a.mtime < b.mtime) cmp = -1;
                else if (a.mtime > b.mtime) cmp = 1;
                else cmp = StrCmpLogicalW(a.name.c_str(), b.name.c_str());
                break;
            case 4:
                if (a.size < b.size) cmp = -1;
                else if (a.size > b.size) cmp = 1;
                else cmp = StrCmpLogicalW(a.name.c_str(), b.name.c_str());
                break;
            case 5:
                cmp = StrCmpLogicalW(a.extLower.c_str(), b.extLower.c_str());
                if (cmp == 0) cmp = StrCmpLogicalW(a.name.c_str(), b.name.c_str());
                break;
            default:
                cmp = StrCmpLogicalW(a.name.c_str(), b.name.c_str());
                break;
        }
        if (cmp == 0) cmp = _wcsicmp(a.name.c_str(), b.name.c_str());
        return sortDesc ? -cmp : cmp;
    };

    auto comesBefore = [&compareEntries, next](const DirEntry& a, const DirEntry& b) {
        const int cmp = compareEntries(a, b);
        return next ? (cmp < 0) : (cmp > 0);
    };

    auto heapCmp = [&comesBefore](const DirEntry& a, const DirEntry& b) {
        return comesBefore(b, a);
    };

    std::vector<DirEntry> primary;
    std::vector<DirEntry> wrap;

    if (currentEntryName.empty()) {
        primary = std::move(candidates);
    } else {
        primary.reserve(candidates.size());
        if (allowLoop) wrap.reserve(candidates.size());
        for (auto& c : candidates) {
            if (comesBefore(currentEntry, c)) {
                primary.push_back(std::move(c));
            } else if (allowLoop) {
                wrap.push_back(std::move(c));
            }
        }
    }

    auto probeHeap = [&](std::vector<DirEntry>& heap) -> std::wstring {
        if (heap.empty()) return {};
        // O(N) Floyd heapify + O(K log N) lazy pop avoids full O(N log N) sort
        std::make_heap(heap.begin(), heap.end(), heapCmp);
        while (!heap.empty()) {
            std::pop_heap(heap.begin(), heap.end(), heapCmp);
            DirEntry cand = std::move(heap.back());
            heap.pop_back();

            const std::wstring candPath = QuickView::JoinPath(parentDir, cand.name);
            if (!cand.isDir && !cand.isArchive) {
                return candPath; // Plain image sibling
            }
            // Inherit resolved parent sort order for child folder probing (zero extra Explorer COM RPC)
            std::wstring picked = cand.isDir
                ? PickEdgeImageInFolder(candPath, wantLastImage, sortOrder, sortDesc)
                : PickEdgeImageInArchive(candPath, wantLastImage);
            if (!picked.empty()) {
                return picked;
            }
        }
        return {};
    };

    std::wstring result = probeHeap(primary);
    if (!result.empty()) return result;

    if (allowLoop && !wrap.empty()) {
        return probeHeap(wrap);
    }
    return {};
}

std::wstring FileNavigator::FindContainerBetweenFiles(int fromIndex, int toIndex, bool next) const {
    if (m_dirContainers.empty()) return {};
    if (fromIndex < 0 || fromIndex >= (int)m_files.size() || toIndex < 0 || toIndex >= (int)m_files.size()) return {};

    // Slot index in m_files where containers sitting strictly between fromIndex and toIndex reside:
    // forward (from -> from+1): containers placed before `toIndex`
    // backward (from -> from-1): containers placed before `fromIndex`
    const int targetSlot = next ? toIndex : fromIndex;

    auto itBegin = std::lower_bound(
        m_dirContainers.begin(), m_dirContainers.end(), targetSlot,
        [](const InterleavedContainer& c, int slot) { return c.beforeFileIndex < slot; });
    if (itBegin == m_dirContainers.end() || itBegin->beforeFileIndex != targetSlot) {
        return {};
    }
    auto itEnd = itBegin;
    while (itEnd != m_dirContainers.end() && itEnd->beforeFileIndex == targetSlot) {
        ++itEnd;
    }

    int sortOrder = 1;
    bool sortDesc = false;
    ResolveSortParamsGuarded(m_watchedDir, sortOrder, sortDesc);

    const bool wantLast = !next;
    if (next) {
        for (auto it = itBegin; it != itEnd; ++it) {
            const std::wstring& cand = it->path;
            const bool isArchive = QuickView::IsArchivePath(cand);
            std::wstring picked = isArchive
                ? PickEdgeImageInArchive(cand, wantLast)
                : PickEdgeImageInFolder(cand, wantLast, sortOrder, sortDesc);
            if (!picked.empty()) return picked;
        }
    } else {
        for (auto it = itEnd; it != itBegin;) {
            --it;
            const std::wstring& cand = it->path;
            const bool isArchive = QuickView::IsArchivePath(cand);
            std::wstring picked = isArchive
                ? PickEdgeImageInArchive(cand, wantLast)
                : PickEdgeImageInFolder(cand, wantLast, sortOrder, sortDesc);
            if (!picked.empty()) return picked;
        }
    }
    return {};
}

std::wstring FileNavigator::FindAdjacentSiblingFolder(bool next) {
    // Honeyview `]` / `[` semantics: always open the first image of the target sibling container
    return FindAdjacentSiblingFolderWithEdge(next, /*wantLastImage=*/false);
}

std::wstring FileNavigator::FindAdjacentSiblingFolderWithEdge(bool next, bool wantLastImage) {
    std::wstring currentPath = CurrentVisiblePath();
    std::wstring currentContainer;

    if (!currentPath.empty()) {
        const std::wstring_view physical = GetPhysicalHostPath(currentPath);
        const bool isArchiveHost = (m_archive != nullptr) || QuickView::IsArchivePath(physical);
        if (isArchiveHost) {
            currentContainer.assign(physical);
        } else {
            currentContainer.assign(QuickView::ParentPathView(physical));
        }
    } else if (!m_archivePath.empty()) {
        currentContainer = m_archivePath;
    } else if (!m_watchedDir.empty()) {
        currentContainer = m_watchedDir;
    } else {
        return {};
    }

    // Strip trailing backslash for non-root paths so ParentPathView / FileNameView behave consistently
    while (currentContainer.size() > 3 && (currentContainer.back() == L'\\' || currentContainer.back() == L'/')) {
        currentContainer.pop_back();
    }

    const std::wstring_view grandparentDir = QuickView::ParentPathView(currentContainer);
    if (grandparentDir.empty() || grandparentDir == currentContainer) {
        return {};
    }

    const std::wstring_view currentContainerName = QuickView::FileNameView(currentContainer);
    if (currentContainerName.empty()) return {};

    std::wstring target = FindAdjacentEntryInDir(
        grandparentDir,
        currentContainerName,
        /*includeImages=*/false,
        next,
        wantLastImage,
        g_runtime.NavLoop);

    if (!target.empty()) {
        m_crossFolderMessage = FormatCrossFolderMessage(next, target);
    }
    return target;
}

std::wstring FileNavigator::FindAdjacentFolderImage(bool next) {
    std::wstring currentFile = CurrentVisiblePath();
    if (currentFile.empty()) return L"";

    const std::wstring_view physical = GetPhysicalHostPath(currentFile);
    const std::wstring_view parentDir = QuickView::ParentPathView(physical);
    const std::wstring_view currentName = QuickView::FileNameView(physical);
    if (parentDir.empty() || parentDir == physical || currentName.empty()) return L"";

    // Traverse within the current directory's siblings (images, subfolders, archives)
    // without escaping upward into unrelated parent sibling trees.
    return FindAdjacentEntryInDir(
        parentDir,
        currentName,
        /*includeImages=*/true,
        next,
        /*wantLastImage=*/!next,
        g_runtime.NavLoop);
}

FileNavigator::DirectoryScanResult FileNavigator::PerformDirectoryScan() {
    DirectoryScanResult result;
    std::vector<SortEntry> entries;
    std::vector<SortEntry> containerEntries;
    if (!CollectFolderEntries(m_watchedDir, entries, &containerEntries)) {
        return result; // cancelled
    }

    int sortOrder = g_runtime.SortOrder;
    bool sortDesc = g_runtime.SortDescending;
    if (sortOrder == 0) {
        int mapped = 1;
        bool mappedDesc = sortDesc;
        if (ResolveExplorerSortColumn(m_watchedDir, mapped, mappedDesc)) {
            sortOrder = mapped;
            sortDesc = mappedDesc;
        } else {
            sortOrder = 1;
        }
    }

    if (sortOrder == 3) {
        for (auto& e : entries) {
            if (ScanCancelled()) return {};
            // easyexif only parses JPEG; skip non-JPEG files to avoid redundant 64KB reads
            if (!IsJpegExifExtension(QuickView::ExtensionOf(e.p))) continue;
            FILE* fp = nullptr;
            _wfopen_s(&fp, e.p.c_str(), L"rb");
            if (!fp) continue;
            unsigned char buf[65536];
            size_t bytes = fread(buf, 1, sizeof(buf), fp);
            fclose(fp);
            if (bytes == 0) continue;
            easyexif::EXIFInfo info;
            if (info.parseFrom(buf, (unsigned)bytes) == PARSE_EXIF_SUCCESS) {
                e.exifDate = info.DateTimeOriginal;
            }
        }
    }

    if (ScanCancelled()) return {};
    SortEntries(entries, sortOrder, sortDesc);

    // [RAW+JPEG Pairing] Same fold as Initialize (watcher rescan path)
    if (g_config.PairRawJpeg) {
        std::unordered_set<ImageID> skip;
        {
            std::lock_guard<std::mutex> lock(m_verifyMutex);
            skip = m_verifyUnpaired;
        }
        ApplyRawJpegPairing(entries, result.pairedRaws, skip.empty() ? nullptr : &skip, CurrentPairPolicy());
    }

    if (!containerEntries.empty()) {
        SortEntries(containerEntries, sortOrder, sortDesc);
        result.dirContainers = BuildInterleavedContainers(entries, containerEntries, sortOrder, sortDesc);
    }

    result.files.clear();
    result.sizes.clear();
    result.files.reserve(entries.size());
    result.sizes.reserve(entries.size());
    for (auto& e : entries) {
        result.files.push_back(std::move(e.p));
        result.sizes.push_back(e.s);
    }

    result.ids.reserve(result.files.size());
    for (const auto& f : result.files) {
        result.ids.push_back(ComputePathHash(f));
    }

    return result;
}

void FileNavigator::WatcherThreadProc() {
    const HRESULT comHr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);

    auto publishScan = [this]() {
        if (ScanCancelled()) return;
        auto scanResult = PerformDirectoryScan();
        if (ScanCancelled()) return;
        if (scanResult.files.empty() && !QuickView::PathExists(m_watchedDir.c_str())) return;
        // An empty folder is a valid result (publish it). A cancelled scan
        // returns a default-constructed result; ScanCancelled already bailed.
        {
            std::lock_guard<std::mutex> lock(m_scanResultMutex);
            m_pendingScanResult = std::move(scanResult);
        }
        if (m_hwnd) PostMessageW(m_hwnd, WM_NAVIGATOR_DIR_CHANGED, 0, 0);
    };

    // Probe live Explorer window off the UI thread first; fall back to names-only directory scan if unavailable
    if (m_needExplorerBind.load() && !ScanCancelled()) {
        ExplorerBindResult bindRes;
        if (ProbeExplorerView(m_watchedDir, m_initialBindPath, m_initialBindPath, bindRes)) {
            if (!ScanCancelled()) {
                {
                    std::lock_guard<std::mutex> lock(m_scanResultMutex);
                    m_pendingExplorerBind = std::move(bindRes);
                }
                if (m_hwnd) PostMessageW(m_hwnd, WM_NAVIGATOR_DIR_CHANGED, 0, 0);
            }
            m_needExplorerBind.store(false);
        } else if (!ScanCancelled()) {
            m_needInitialScan.store(true);
            m_needExplorerBind.store(false);
            publishScan();
        } else {
            m_needExplorerBind.store(false);
        }
    } else if (m_needInitialScan.load()) {
        publishScan();
    }

    HANDLE hNotify = FindFirstChangeNotificationW(
        m_watchedDir.c_str(),
        FALSE,                          // Non-recursive (current directory only)
        FILE_NOTIFY_CHANGE_FILE_NAME    // File create, delete, rename only
    );
    if (hNotify == INVALID_HANDLE_VALUE) {
        if (SUCCEEDED(comHr)) CoUninitialize();
        return;
    }

    HANDLE handles[2] = { hNotify, m_hCancelEvent };

    while (true) {
        DWORD wait = WaitForMultipleObjects(2, handles, FALSE, INFINITE);
        if (wait == WAIT_OBJECT_0 + 1) break;  // Cancel event signaled
        if (wait != WAIT_OBJECT_0) break;       // Error or abandoned

        // === Coalescing / Debounce Loop (300ms) ===
        // Drain all rapid-fire events until 300ms of silence
        bool cancelled = false;
        while (true) {
            if (!FindNextChangeNotification(hNotify)) {
                cancelled = true; // Directory removed or device ejected
                break;
            }
            DWORD r = WaitForMultipleObjects(2, handles, FALSE, 300);
            if (r == WAIT_OBJECT_0 + 1) { cancelled = true; break; } // Cancel
            if (r == WAIT_TIMEOUT) break; // 300ms silence — proceed to scan
            if (r != WAIT_OBJECT_0) { cancelled = true; break; } // Error
            // r == WAIT_OBJECT_0: more changes arrived, loop again (reset timer)
        }
        if (cancelled) break;

        // [Ratings] Writing a sidecar creates a file in this very folder, and
        // rescanning because of our own write would be pure waste: an .xmp is
        // not in the playlist, so neither the list nor the pairing can change.
        // The notification carries no file name, so the only usable signal is
        // that we wrote something a moment ago.
        const auto selfProbe = s_selfWriteProbe.load(std::memory_order_acquire);
        if (selfProbe && selfProbe()) {
            if (!FindNextChangeNotification(hNotify)) break;
            continue;
        }

        // Materialized playlists rescan; Explorer cursor just refreshes ItemCount.
        if (m_playlistReady.load() || m_needInitialScan.load()) {
            publishScan();
        } else if (m_hwnd) {
            PostMessageW(m_hwnd, WM_NAVIGATOR_DIR_CHANGED, NAVIGATOR_EXPLORER_REFRESH, 0);
        }

        // Re-arm for next batch of changes
        if (!FindNextChangeNotification(hNotify)) break; // Directory gone
    }

    FindCloseChangeNotification(hNotify);
    if (SUCCEEDED(comHr)) CoUninitialize();
}

void FileNavigator::StartDirectoryWatcher(const std::wstring& dirPath) {
    StopDirectoryWatcher();
    m_watchedDir = dirPath;

    // Create manual-reset event (initially non-signaled) for graceful shutdown
    m_hCancelEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!m_hCancelEvent) return;

    m_watcherThread = std::thread(&FileNavigator::WatcherThreadProc, this);
}

void FileNavigator::StopDirectoryWatcher() {
    if (m_hCancelEvent) {
        SetEvent(m_hCancelEvent); // Signal cancellation
    }
    if (m_watcherThread.joinable()) {
        m_watcherThread.join();   // Wait for clean exit
    }
    if (m_hCancelEvent) {
        CloseHandle(m_hCancelEvent);
        m_hCancelEvent = nullptr;
    }
    // Discard any unprocessed result
    std::lock_guard<std::mutex> lock(m_scanResultMutex);
    m_pendingScanResult.reset();
    m_pendingExplorerBind.reset();
    m_needExplorerBind.store(false);
}
