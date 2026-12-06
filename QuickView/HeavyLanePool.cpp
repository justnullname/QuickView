#include "HeavyLanePool.h"
#include "QuickViewETW.h"
static constexpr const char* CURRENT_MODULE = "HeavyLanePool";
#include "ImageEngine.h"
#include "ImageLoaderSimd.h"
#include "TileManager.h"
#include "ToolProcessProtocol.h"
#include "AsyncJob.h"
#include <condition_variable>
#include <semaphore>
#include <algorithm>
#include <limits>
#include <new>
#include "AnimationDecoder.h"
#include <turbojpeg.h>
#include <chrono>
#include <winioctl.h>


namespace {
    struct AuxLayerReadyCtx {
        HeavyLanePool* pool;
        std::wstring path;
        ImageID id;
        PaneSlot targetSlot;
        uint64_t generationId;
    };

    struct MmfDeleterCtx {
        void* mapView;
        HANDLE hMap;
    };

    struct SharedPtrCtx {
        std::shared_ptr<uint8_t[]> ptr;
    };
}


using namespace QuickView;

namespace {
bool IsCopyOnlyLoaderName(const std::wstring& loaderName) {
    return loaderName.contains(L"LODCache Slice") ||
           loaderName.contains(L"Zero-Copy") ||
           loaderName.contains(L"RAM Copy") ||
           loaderName.contains(L"MMF Copy");
}

bool HasPngActlChunkBeforeIdat(const uint8_t* data, size_t size) noexcept {
    if (!data || size < 33) return false; // 8B PNG signature + minimal 25B IHDR chunk
    static constexpr uint8_t kPngSig[8] = { 0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A };
    if (memcmp(data, kPngSig, 8) != 0) return false;

    auto readU32BE = [](const uint8_t* p) -> uint32_t {
        return (static_cast<uint32_t>(p[0]) << 24) |
               (static_cast<uint32_t>(p[1]) << 16) |
               (static_cast<uint32_t>(p[2]) << 8) |
               static_cast<uint32_t>(p[3]);
    };

    size_t offset = 8;
    while (offset + 12 <= size) {
        const uint32_t chunkLen = readU32BE(data + offset);
        const uint32_t chunkType = readU32BE(data + offset + 4);
        if (chunkType == 0x6163544Cu) { // acTL
            return true;
        }
        if (chunkType == 0x49444154u || chunkType == 0x49454E44u) { // IDAT or IEND
            return false;
        }
        if (static_cast<size_t>(chunkLen) > size - offset - 12) {
            return false;
        }
        offset += 12 + static_cast<size_t>(chunkLen);
    }
    return false;
}
}

// ============================================================================
// HeavyLanePool Implementation
// ============================================================================

HeavyLanePool::HeavyLanePool(ImageEngine* parent, CImageLoader* loader,
                             TripleArenaPool* pool, const EngineConfig& config)
    : m_parent(parent)
    , m_loader(loader)
    , m_pool(pool)
    , m_config(config)
    , m_cap(config.maxHeavyWorkers)
    , m_ioSemaphore(config.maxHeavyWorkers) // Dynamic Initial Limit (Full Concurrency)
    , m_ioLimit(config.maxHeavyWorkers)
{
    // Pre-allocate worker slots
    m_workers.resize(m_cap);
    const size_t queueReserve = static_cast<size_t>(std::max(512, m_cap * 128));
    m_pendingJobs.reserve(queueReserve);
    m_deferredTileJobs.reserve(queueReserve / 2);
    m_inFlightTiles.reserve(queueReserve);
    
    // [Phase 4] Create Job Object for zombie prevention.
    // JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE: when this handle is closed
    // (including if main process crashes), OS auto-kills all assigned processes.
    m_workerJobObject = CreateJobObjectW(nullptr, nullptr);
    if (m_workerJobObject) {
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION jeli = {};
        jeli.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        SetInformationJobObject(m_workerJobObject, JobObjectExtendedLimitInformation,
                                &jeli, sizeof(jeli));
    }
    
    // Start shrinker thread (manages dynamic scaling in Standard Mode)
    m_shrinker = std::jthread([this](std::stop_token st) {
        ShrinkerLoop(st);
    });
    
    // [Phase 5] Start GC thread (low priority background cleanup)
    m_gcThread = std::jthread([this](std::stop_token st) {
        GCThreadFunc(st);
    });
}
// Helper to dynamically adjust semaphore limit
void HeavyLanePool::UpdateIOLimit(int newLimit) {
    // [Optimization] Lock-free check first to avoid contention during fast scrolling
    if (newLimit == m_ioLimit.load(std::memory_order_relaxed)) return;
    
    std::lock_guard lock(m_ioMutex); // [Fix Bug #85] Atomic limit update
    int currentLimit = m_ioLimit.load(std::memory_order_relaxed);
    if (newLimit == currentLimit) return;
    
    int delta = newLimit - currentLimit;
    if (delta > 0) {
        m_ioSemaphore.release(delta);
    } else {
        // Non-blocking shrink avoids stalling submit path when workers still hold permits.
        // We shrink as much as currently available and converge on subsequent updates.
        int reduced = 0;
        for (int i = 0; i < -delta; ++i) {
            if (!m_ioSemaphore.try_acquire()) break;
            reduced++;
        }
        newLimit = currentLimit - reduced;
    }
    m_ioLimit.store(newLimit, std::memory_order_relaxed);
    
    QV_LOG("Pool_IOLimit",
        TraceLoggingInt32((int)m_ioLimit, "IOLimit"),
        TraceLoggingBool(newLimit > 2, "IsSSD"));
}

void HeavyLanePool::SetTitanMode(bool enabled, int srcW, int srcH, const std::wstring& format, ImageID activeId, bool hasPluginTileRegion) {
    m_isTitanMode.store(enabled, std::memory_order_relaxed);
    m_activeTitanImageId.store(activeId, std::memory_order_relaxed);
    m_titanSrcW = srcW;
    m_titanSrcH = srcH;
    m_titanFormat.store(QuickView::ParseTitanFormat(format), std::memory_order_relaxed);
    m_titanHasPluginTileRegion.store(enabled && hasPluginTileRegion, std::memory_order_release);
    if (enabled) {
        // Titan image switch must always clear per-image decode state.
        // Baseline cache hit is concurrency-only optimization and must not
        // bypass LOD/master cache reset between different files of same dimensions.
        ResetBenchState();

        // [Baseline Cache] Check if we've seen this image size before
        if (srcW > 0 && srcH > 0) {
            uint64_t dimHash = MakeBaselineCacheKey(srcW, srcH, QuickView::ParseTitanFormat(format));
            auto it = m_baselineCache.find(dimHash);
            if (it != m_baselineCache.end()) {
                // Cache HIT — skip PENDING phase, apply stored result directly
                m_benchPhase = BenchPhase::DECIDED;
                m_baselineMPS = it->second.mps;
                
                // Re-apply memory-aware concurrency (RAM may have changed)
                ApplyBaselineConcurrency(it->second.mps, srcW, srcH, it->second.isProgressive);
                
                QV_LOG("Baseline_CacheHit",
                    TraceLoggingFloat64(it->second.mps, "MPS"),
                    TraceLoggingInt32(m_concurrencyLimit.load(), "Threads"),
                    TraceLoggingInt32(srcW, "SrcWidth"),
                    TraceLoggingInt32(srcH, "SrcHeight"));
                
                TryExpand();
                return;
            }
        }

        // Cache MISS — standard PENDING flow
        // Initial concurrency = 2 for the base layer decode phase.
        SetConcurrencyLimit(2);
        TryExpand(); 
    } else {
        // Leaving Titan mode: reset to standard elastic behavior
        m_benchPhase = BenchPhase::IDLE;
        SetConcurrencyLimit(0); // 0 = Unlimited (elastic)
        StopMasterWarmup();
        ResetMasterBackingStore();
    }
}

void HeavyLanePool::SetConcurrencyLimit(int limit) {
    m_concurrencyLimit = limit;
    // We don't need to force shrink here; WorkerLoop checks limit before starting work.
    // however, if we GROW the limit, we must wake up sleeping workers so they can check the new limit rule.
    // AND we must potentially spawn new workers if we were enforcing a strict count.
    TryExpand(); 
    m_poolCv.notify_all();
    
    QV_LOG("Pool_ConcurrencyLimit",
        TraceLoggingInt32(limit, "Limit"));
}

void HeavyLanePool::SetUseThreadLocalHandle(bool use) {
    m_useThreadLocalHandle = use;
}

// [Baseline Benchmark] Reset state for a new Titan image
// [Baseline Benchmark] Reset state for a new Titan image
void HeavyLanePool::ResetBenchState() {
    m_benchPhase = BenchPhase::PENDING;
    m_baselineMPS = 0.0;
    
    // [Dynamic Regulation] Reset regulator
    {
        std::lock_guard lock(m_regulatorMutex);
        m_regulator = RegulatorState();
        m_regulator.lastAdjustmentTime = std::chrono::steady_clock::now();
    }
    m_baselineCap = 0;
    
    // [Phase 5] Fire-and-forget: move heavy resources into a TrashBag (nanoseconds)
    TrashBag bag;
    {
        std::lock_guard lock(m_lodCacheMutex);
        bag.lodCache = std::move(m_lodCache);
        m_lodCache = {};
        bag.masterCache = std::move(m_masterLOD0Cache);
        m_masterLOD0Cache = {};
    }
    if (bag.lodCache.pixels || bag.masterCache.pixels) {
        EnqueueTrash(std::move(bag));
    }

    // [Fix] Safely stop warmup thread and retire associated backing store under mutex protection
    StopMasterWarmup();
    PurgeDeferredJobs(false, PaneSlot::Primary, false, 0);

    m_isProgressiveJPEG.store(false, std::memory_order_relaxed);
    m_isProgressiveJXL = false;
    m_lodCacheFailCount.store(0); // [B4] Reset fail counter on new image

    // IO type is set during Submit() via UpdateIOLimit
    QV_LOG("Baseline_Reset",
        TraceLoggingString("Phase5 Async GC", "Action"),
        TraceLoggingInt32(2, "InitialThreads"));
}

// [Baseline Benchmark] Record performance from base layer decode
void HeavyLanePool::RecordBaselineSample(double outPixels, double decodeMs, int srcWidth, int srcHeight, bool isProgressiveJPEG) {
    if (decodeMs < 1.0) decodeMs = 1.0; // Safety floor: avoid divide-by-zero
    
    // Calculate single-thread decode throughput (MP/s)
    double decodeMPS = (outPixels / 1000000.0) / (decodeMs / 1000.0);
    m_baselineMPS = decodeMPS;
    
    QV_LOG("Baseline_Sample",
        TraceLoggingFloat64(decodeMPS, "MPS"),
        TraceLoggingFloat64(outPixels / 1000000.0, "Megapixels"),
        TraceLoggingFloat64(decodeMs, "DecodeMs"),
        TraceLoggingInt32(srcWidth, "SrcWidth"),
        TraceLoggingInt32(srcHeight, "SrcHeight"),
        TraceLoggingBool(isProgressiveJPEG, "IsProgressive"));
    
    ApplyBaselineConcurrency(decodeMPS, srcWidth, srcHeight, isProgressiveJPEG);
}

// [Baseline Benchmark] Apply dynamic concurrency using log2-scaled continuous function
// + Memory-aware clamping to prevent OOM on ultra-large images
void HeavyLanePool::ApplyBaselineConcurrency(double decodeMPS, int srcWidth, int srcHeight, bool isProgressiveJPEG) {
    // Physical cores (hyperthreading halved)
    int physicalCores = (int)std::thread::hardware_concurrency() / 2;
    if (physicalCores < 2) physicalCores = 2;
    
    // Log2 continuous scaling:
    //   log2(1 MP/s)  = 0.0  → minimum threads
    //   log2(16 MP/s) = 4.0  → maximum threads (realistic single-thread JPEG ceiling)
    //   Normalized to [0, 1] then mapped to [2, physicalCores - 1]
    double logPerf = log2(std::max(decodeMPS, 1.0));
    double normalized = std::clamp(logPerf / 4.0, 0.0, 1.0); // 4.0 = log2(16), realistic top-tier
    
    int maxThreads = physicalCores - 1; // Leave 1 core for UI thread
    int bestThreads = 2 + (int)(normalized * (maxThreads - 2));
    
    // IO-aware adjustment
    bool isSSD = m_baselineIsSSD.load();
    if (isSSD) {
        bestThreads = std::min(bestThreads + 1, maxThreads);
    } else {
        bestThreads = std::min(bestThreads, 4);
    }
    
    // ========================================================================
    // [Memory-Aware] Clamp by available physical RAM
    // 
    // Progressive JPEG: libjpeg-turbo must buffer ALL DCT coefficients
    // in memory before outputting any scanlines. Per decompressor instance:
    //   srcPixels / 64 (MCUs) * 3 components * 64 coefficients * 2 bytes
    //   = srcPixels * 6 bytes
    //
    // Example: 1200MP progressive JPEG = 7.2 GB per decompressor.
    //          6 threads x 7.2 GB = 43.2 GB → OOM on 32GB system!
    //
    // Sequential (baseline) JPEG needs ~srcWidth * 48 bytes (much smaller).
    // We use the progressive estimate as worst-case since we can't determine
    // the JPEG type at this stage.
    // ========================================================================
    int memoryLimitThreads = bestThreads; // Default: no constraint
    if (srcWidth > 0 && srcHeight > 0) {
        MEMORYSTATUSEX memInfo = {};
        memInfo.dwLength = sizeof(memInfo);
        if (GlobalMemoryStatusEx(&memInfo)) {
            DWORDLONG availableRAM = memInfo.ullAvailPhys;
            
            // Per-thread memory estimate: srcPixels * 6 bytes (progressive JPEG worst-case)
            // Plus 50MB overhead for TJ internal state, output buffers, etc.
            int64_t srcPixels = (int64_t)srcWidth * srcHeight;
            
            // [Fix] Titan Mode Memory Logic (Corrected)
            // WARNING: Do NOT use 512*512 here! While tiles are small (512x512),
            // TurboJPEG region decode on PROGRESSIVE JPEG must buffer ALL DCT
            // coefficients for the ENTIRE image (~srcPixels * 6 bytes) before
            // extracting any region. This is a fundamental JPEG limitation.
            //
            // For BASELINE JPEG, region decode is efficient — only MCU row buffers
            // are needed (~srcWidth * 96 bytes per decompressor).
            //
            // Using runtime detection to pick the right multiplier:
            //   Progressive: srcPixels * 6 (~7.2 GB/thread for 1200MP)
            //   Baseline:    srcWidth * 96 (~3.8 MB/thread for 40000px wide)
            size_t perThreadMemory;
            if (isProgressiveJPEG) {
                // Progressive: full DCT coefficient buffer per decompressor
                perThreadMemory = (size_t)(srcPixels * 6) + 50ULL * 1024 * 1024;
            } else {
                // Baseline: MCU row buffers + TJ internal state + output tile + file scan overhead
                // srcWidth * MCU_height(16) * components(3) * sizeof(sample)(2) = srcWidth * 96
                // Plus generous overhead for TJ internals and output buffers
                perThreadMemory = (size_t)srcWidth * 96 + 200ULL * 1024 * 1024;
            }
            
            // Reserve 2GB for OS + UI + base layer + page cache
            DWORDLONG reservedRAM = 2ULL * 1024 * 1024 * 1024;
            DWORDLONG usableRAM = (availableRAM > reservedRAM) ? (availableRAM - reservedRAM) : 0;
            
            memoryLimitThreads = (perThreadMemory > 0) ? (int)(usableRAM / perThreadMemory) : 2;
            memoryLimitThreads = std::max(memoryLimitThreads, 2); // Floor: at least 2
            
            QV_LOG("Pool_MemoryBudget",
                TraceLoggingFloat64((double)availableRAM / (1024.0 * 1024 * 1024), "AvailGB"),
                TraceLoggingFloat64((double)perThreadMemory / (1024.0 * 1024 * 1024), "PerThreadGB"),
                TraceLoggingInt32(srcWidth, "SrcWidth"),
                TraceLoggingInt32(srcHeight, "SrcHeight"),
                TraceLoggingInt32(memoryLimitThreads, "MaxThreads"));
        }
    }
    
    // Apply memory constraint
    bestThreads = std::min(bestThreads, memoryLimitThreads);
    
    // Final clamp
    bestThreads = std::clamp(bestThreads, 2, m_cap);
    
    // [Dynamic Regulation] Set the CAP, but start conservative
    m_baselineCap = bestThreads;
    
    // [Perf] Titan Tiles are tiny (512x512 = ~1MB/thread). No need to ramp up gradually.
    // Start at full capacity immediately — Regulator will throttle DOWN if needed.
    int initialLimit = bestThreads;
    
    QV_LOG("Baseline_Result",
        TraceLoggingFloat64(decodeMPS, "MPS"),
        TraceLoggingInt32(bestThreads, "CapThreads"),
        TraceLoggingInt32(initialLimit, "InitialLimit"));
    
    m_benchPhase = BenchPhase::DECIDED;
    SetConcurrencyLimit(initialLimit);
    
    // [Baseline Cache] Store result for future re-visits
    {
        uint64_t dimHash = MakeBaselineCacheKey(srcWidth, srcHeight, m_titanFormat.load());
        m_baselineCache[dimHash] = { decodeMPS, bestThreads, isProgressiveJPEG };
    }
}

void HeavyLanePool::UpdateConcurrency(int decodeMs, std::chrono::steady_clock::time_point startTime) {
    if (!m_isTitanMode) return;
    
    std::lock_guard lock(m_regulatorMutex);
    
    // [Cooldown] Ignore samples that started before the last adjustment
    if (startTime < m_regulator.lastAdjustmentTime) return;

    // EMA (Exponential Moving Average)
    // Alpha = 0.2 (Fast reaction)
    if (m_regulator.sampleCount == 0) {
        m_regulator.avgLatency = (double)decodeMs;
    } else {
        m_regulator.avgLatency = m_regulator.avgLatency * 0.8 + (double)decodeMs * 0.2;
    }
    m_regulator.sampleCount++;
    
    // Thresholds
    // [Perf] Titan Tile region decode is inherently slow (~3s for 200MP JPEG).
    // Old thresholds (4500/1200) caused permanent lock at initial concurrency
    // because avgLatency (~3000ms) was always between thresholds → never UP/DOWN.
    const double kHighLatencyThreshold = 8000.0; // 8s → truly congested (OOM/thrashing)
    const double kLowLatencyThreshold = 5000.0;  // 5s → normal for large JPEG region decode
    const int kConsecutiveRequired = 3;          // Hysteresis
    
    int currentLimit = m_concurrencyLimit.load();
    
    if (m_regulator.avgLatency > kHighLatencyThreshold) {
        m_regulator.consecutiveHighLatency++;
        m_regulator.consecutiveLowLatency = 0;
        
        if (m_regulator.consecutiveHighLatency >= kConsecutiveRequired) {
            // DOWN-THROTTLE
            if (currentLimit > 2) {
                int newLimit = currentLimit - 1;
                SetConcurrencyLimit(newLimit);
                m_regulator.lastAdjustmentTime = std::chrono::steady_clock::now();
                m_regulator.consecutiveHighLatency = 0;
                // Reset EMA to avoid double-triggering
                double oldLatency = m_regulator.avgLatency;
                m_regulator.avgLatency = 0;
                m_regulator.sampleCount = 0;
                
                QV_LOG("Regulator_Adjust",
                    TraceLoggingString("ThrottleDown", "Action"),
                    TraceLoggingFloat64(oldLatency, "LatencyMs"),
                    TraceLoggingInt32(newLimit, "NewLimit"));
            }
        }
    } else if (m_regulator.avgLatency < kLowLatencyThreshold) {
        m_regulator.consecutiveLowLatency++;
        m_regulator.consecutiveHighLatency = 0;
        
        if (m_regulator.consecutiveLowLatency >= kConsecutiveRequired) {
            // UP-THROTTLE
            // Only scales up to BaselineCap
            if (currentLimit < m_baselineCap) {
                int newLimit = currentLimit + 1;
                SetConcurrencyLimit(newLimit);
                m_regulator.lastAdjustmentTime = std::chrono::steady_clock::now();
                m_regulator.consecutiveLowLatency = 0;
                // Reset EMA to avoid double-triggering
                double oldLatency = m_regulator.avgLatency;
                m_regulator.avgLatency = 0;
                m_regulator.sampleCount = 0;
                
                QV_LOG("Regulator_Adjust",
                    TraceLoggingString("ThrottleUp", "Action"),
                    TraceLoggingFloat64(oldLatency, "LatencyMs"),
                    TraceLoggingInt32(newLimit, "NewLimit"));
            }
        }
    } else {
        // Stable region
        m_regulator.consecutiveHighLatency = 0;
        m_regulator.consecutiveLowLatency = 0;
    }
}

void HeavyLanePool::Flush() {
    {
        std::lock_guard lock(m_poolMutex);

        // [Fix] Fix Leaked Active Count
        // We must count how many tile jobs are being discarded
        int discardedTiles = 0;
        for (const auto& job : m_pendingJobs) {
            if (job.type == JobType::Tile) discardedTiles++;
        }
        if (discardedTiles > 0) {
            m_activeTileJobs.fetch_sub(discardedTiles);
        }

        m_pendingJobs.clear(); // O(1) with vector
        m_inFlightTiles.clear(); // [Dedup] Reset in-flight tracking
        // Increment generation to invalidate any in-flight jobs that haven't started processing
        m_generationID.fetch_add(1);
        // We don't need to notify workers; existing workers will wake up, check GenID, and skip.
    }

    PurgeDeferredJobs(false, PaneSlot::Primary, false, 0);
}

HeavyLanePool::~HeavyLanePool() {
    // Signal all workers to stop
    {
        std::lock_guard lock(m_poolMutex);
        m_pendingJobs.clear();
    }
    
    // Stop shrinker first
    m_shrinker.request_stop();
    m_poolCv.notify_all();
    if (m_shrinker.joinable()) m_shrinker.join();
    
    // [Fast Exit] Detach all workers immediately
    // We do NOT wait for tiles to finish.
    DetachAll();
    
    // [Safety] Release IO Semaphore to wake up any workers blocked on acquire()
    m_ioSemaphore.release(m_cap);
    StopMasterWarmup();
    
    // [Phase 5] Stop GC thread BEFORE destroying resources it might reference
    m_gcThread.request_stop();
    m_gcCv.notify_all();
    if (m_gcThread.joinable()) m_gcThread.join();
    // Drain any remaining trash synchronously
    for (auto& bag : m_gcQueue) {
        // TrashBag destructors handle cleanup via MasterBackingStore RAII
        (void)bag;
    }
    m_gcQueue.clear();
    
    ResetMasterBackingStore();
    
    // [Phase 4.1] Clean up active worker process handle
    for (auto& w : m_workers) {
        if (w.activeWorkerProcess) {
            CloseHandle(w.activeWorkerProcess);
            w.activeWorkerProcess = nullptr;
        }
    }
    // [Phase 4] Close Job Object (triggers KILL_ON_JOB_CLOSE for any lingering workers)
    if (m_workerJobObject) {
        CloseHandle(m_workerJobObject);
        m_workerJobObject = nullptr;
    }
}

void HeavyLanePool::DetachAll() {
    for (auto& w : m_workers) {
        if (w.thread.joinable()) {
            w.stopSource.request_stop();      // Signal job stop
            w.threadStopSource.request_stop(); // Signal thread loop stop
            w.thread.detach();                // [Fast Exit] Let OS reclaim resources
        }
    }
}

void HeavyLanePool::ShrinkMemory() {
    m_tileMemory.Shrink();
}

// ============================================================================
// Task Submission
// ============================================================================

void HeavyLanePool::Submit(const std::wstring& path, ImageID imageId, std::shared_ptr<QuickView::MappedFile> mmf, PaneSlot targetSlot, uint64_t generationId, bool decodeScaledBase, bool allowFakeBase, int srcW, int srcH, QuickView::TitanFormat titanFmt) {
    // [Hardware] Update IO throttling based on target drive
    bool isSSD = SystemInfo::IsSolidStateDrive(path);
    UpdateIOLimit(isSSD ? m_cap : 2);
    
    // [Baseline Benchmark] Record IO type for concurrency adjustment
    m_baselineIsSSD = isSSD;

    // [Phase-2] Start background master warmup for giant non-ROI formats.
    // [Revision 2] Trigger ONLY for the active primary image. Prefetch/Left-pane jobs
    // are prohibited from destroying current Titan resources.
    if (targetSlot == PaneSlot::Primary &&
        m_isTitanMode.load(std::memory_order_relaxed) &&
        imageId == m_activeTitanImageId.load(std::memory_order_relaxed)) {
        // Probe JPEG progressive mode up front (<0.05ms header parse, zero disk I/O)
        // so ShouldWarmupMasterBacking() can distinguish Baseline vs Progressive JPEG.
        const auto activeFmt = (titanFmt != QuickView::TitanFormat::Unknown)
            ? titanFmt : m_titanFormat.load(std::memory_order_relaxed);
        if (activeFmt == QuickView::TitanFormat::JPEG && mmf && mmf->IsValid()) {
            bool isProg = false;
            tjhandle probe = tj3Init(TJINIT_DECOMPRESS);
            if (probe) {
                if (tj3DecompressHeader(probe, mmf->data(), mmf->size()) == 0) {
                    isProg = (tj3Get(probe, TJPARAM_PROGRESSIVE) == 1);
                }
                tj3Destroy(probe);
            }
            m_isProgressiveJPEG.store(isProg, std::memory_order_release);
        }
        EnsureMasterWarmup(path, imageId, mmf, targetSlot, generationId);
    }

    std::lock_guard lock(m_poolMutex);
    
    // Non-Titan: full decode only (JPEG upgrade path removed). Titan: scaled base layer.
    const bool useScaled = (targetSlot == PaneSlot::Primary && m_isTitanMode) || decodeScaledBase;
    bool isFull = !useScaled;

    // [Dedup] Prevent redundant decoding jobs in the pending queue
    if (!useScaled) {
        for (const auto& existing : m_pendingJobs) {
        if (existing.type == JobType::Standard && existing.imageId == imageId && existing.targetSlot == targetSlot) {
                // If the generation is old, we could update it. But simple dedup is fine.
                // Just return if we already have it pending.
                return;
            }
        }
    }

    JobInfo job;
    job.type = JobType::Standard;
    job.path = path;
    job.imageId = imageId;
    job.targetSlot = targetSlot;
    job.generationId = generationId;
    job.submitTime = std::chrono::steady_clock::now();
    job.mmf = mmf;
    job.targetHdrHeadroomStops = m_targetHdrHeadroomStops.load(std::memory_order_relaxed);
    job.targetPrimaries = m_targetPrimaries.load(std::memory_order_relaxed);
    job.isFullDecode = isFull;
    job.decodeScaledBase = decodeScaledBase;
    job.allowFakeBase = allowFakeBase;
    job.srcW = srcW;
    job.srcH = srcH;
    job.titanFormat = titanFmt;
    job.priority = 200; 
    job.genID = m_generationID.load(); // [Smart Pull] Stamp Generation
    
    m_pendingJobs.push_back(job);
    std::push_heap(m_pendingJobs.begin(), m_pendingJobs.end()); // O(log N)

    TryExpand();
    m_poolCv.notify_all(); // [Fix] notify_all required
}

void HeavyLanePool::SubmitFullDecode(const std::wstring& path, ImageID imageId, std::shared_ptr<QuickView::MappedFile> mmf, PaneSlot targetSlot, uint64_t generationId) {
    std::lock_guard lock(m_poolMutex);

    for (auto& existing : m_pendingJobs) {
        if (existing.type == JobType::Standard && existing.isFullDecode &&
            existing.imageId == imageId && existing.targetSlot == targetSlot) {
            if (existing.generationId != generationId) {
                existing.generationId = generationId;
                existing.targetHdrHeadroomStops = m_targetHdrHeadroomStops.load(std::memory_order_relaxed);
                existing.targetPrimaries = m_targetPrimaries.load(std::memory_order_relaxed);
                existing.genID = m_generationID.load();
            }
            return;
        }
    }

    JobInfo job;
    job.type = JobType::Standard;
    job.path = path;
    job.imageId = imageId;
    job.targetSlot = targetSlot;
    job.generationId = generationId;
    job.submitTime = std::chrono::steady_clock::now();
    job.mmf = mmf; 
    job.targetHdrHeadroomStops = m_targetHdrHeadroomStops.load(std::memory_order_relaxed);
    job.targetPrimaries = m_targetPrimaries.load(std::memory_order_relaxed);
    job.isFullDecode = true; 
    job.priority = 150; 
    job.genID = m_generationID.load();
    
    m_pendingJobs.push_back(job);
    std::push_heap(m_pendingJobs.begin(), m_pendingJobs.end());

    TryExpand();
    m_poolCv.notify_all();
}

void HeavyLanePool::SubmitTile(const std::wstring& path, ImageID imageId, std::shared_ptr<QuickView::MappedFile> mmf, TileCoord coord, RegionRequest region, int priority) {
    std::lock_guard lock(m_poolMutex);
    
    // [Dedup] Check if tile is already in-flight for the current image and generation
    const uint32_t currentGen = m_generationID.load();
    uint64_t tileHash = MakeTileHash(coord.col, coord.row, coord.lod);
    if (!TryInsertInFlightTileLocked(tileHash, imageId, currentGen)) {
        return; // Already queued or running
    }

    JobInfo job;
    job.type = JobType::Tile;
    job.path = path;
    job.imageId = imageId;
    job.submitTime = std::chrono::steady_clock::now();
    job.mmf = mmf; 
    job.targetHdrHeadroomStops = m_targetHdrHeadroomStops.load(std::memory_order_relaxed);
    job.tileCoord = coord;
    job.region = region;
    job.priority = priority; 
    job.genID = currentGen; // [Smart Pull]
    
    m_pendingJobs.push_back(job);
    std::push_heap(m_pendingJobs.begin(), m_pendingJobs.end());
    
    TryExpand();
    m_activeTileJobs.fetch_add(1);
    m_poolCv.notify_all(); // [Fix] notify_all required for filtered pool
}

void HeavyLanePool::SubmitPriorityTileBatch(const std::wstring& path, ImageID imageId, std::shared_ptr<QuickView::MappedFile> mmf, const std::vector<TilePriorityRequest>& batch) {
    if (batch.empty()) return;
    
    // [Optimization] IO Limit is already set in Submit() - skip per-batch probing.
    
    std::lock_guard lock(m_poolMutex);
    uint32_t currentGen = m_generationID.load();
    
    int addedCount = 0;
    m_pendingJobs.reserve(m_pendingJobs.size() + batch.size());
    m_inFlightTiles.reserve(m_inFlightTiles.size() + batch.size());
    for (const auto& item : batch) {
        // [Dedup] Skip if this tile is already queued or being decoded for this image & generation
        uint64_t tileHash = MakeTileHash(item.coord.col, item.coord.row, item.coord.lod);
        if (!TryInsertInFlightTileLocked(tileHash, imageId, currentGen)) {
            continue; // Already in-flight, skip duplicate
        }
        
        JobInfo job;
        job.type = JobType::Tile;
        job.path = path;
        job.imageId = imageId;
        job.mmf = mmf;
        job.targetHdrHeadroomStops = m_targetHdrHeadroomStops.load(std::memory_order_relaxed);
        job.submitTime = std::chrono::steady_clock::now();
        job.tileCoord = item.coord;
        job.region = item.region;
        job.priority = item.priority;
        job.genID = currentGen;
        m_pendingJobs.push_back(job);
        addedCount++;
    }
    
    if (addedCount == 0) return;
    
    // Bulk re-heapify (faster than individual push_heap)
    std::make_heap(m_pendingJobs.begin(), m_pendingJobs.end());
    
    TryExpand();
    m_activeTileJobs.fetch_add(addedCount);
    m_poolCv.notify_all();
}

// [Titan Engine] Batch Submission for MacroTiles
void HeavyLanePool::SubmitTileBatch(const std::wstring& path, ImageID imageId, std::shared_ptr<QuickView::MappedFile> mmf, const std::vector<std::pair<QuickView::TileCoord, QuickView::RegionRequest>>& batch, int priority) {
    if (batch.empty()) return;

    // [Optimization] IO Limit is already set in Submit() - skip per-batch probing.

    std::lock_guard lock(m_poolMutex);
    uint32_t currentGen = m_generationID.load();
    int addedCount = 0;

    m_pendingJobs.reserve(m_pendingJobs.size() + batch.size());
    m_inFlightTiles.reserve(m_inFlightTiles.size() + batch.size());

    for (const auto& item : batch) {
        uint64_t tileHash = MakeTileHash(item.first.col, item.first.row, item.first.lod);
        if (!TryInsertInFlightTileLocked(tileHash, imageId, currentGen)) {
            continue;
        }

        JobInfo job;
        job.type = JobType::Tile;
        job.path = path;
        job.imageId = imageId;
        job.submitTime = std::chrono::steady_clock::now();
        job.mmf = mmf;
        job.targetHdrHeadroomStops = m_targetHdrHeadroomStops.load(std::memory_order_relaxed);
        
        job.tileCoord = item.first;
        job.region = item.second;
        job.priority = priority; // All share same priority
        
        job.genID = currentGen;
        m_pendingJobs.push_back(job);
        addedCount++;
    }

    if (addedCount == 0) return;

    // Bulk re-heapify
    std::make_heap(m_pendingJobs.begin(), m_pendingJobs.end());

    TryExpand();
    m_activeTileJobs.fetch_add(addedCount);
    m_poolCv.notify_all();
}
// ============================================================================
// Cancellation
// ============================================================================

void HeavyLanePool::CancelOthers(ImageID currentId, PaneSlot targetSlot) {
    {
        std::lock_guard lock(m_poolMutex);
        
        // 1. Clear Job Queue of non-matching IDs
        auto it = m_pendingJobs.begin();
        int removedTiles = 0;
        while (it != m_pendingJobs.end()) {
            if (it->targetSlot == targetSlot && it->imageId != currentId) {
                if (it->type == JobType::Tile) {
                    removedTiles++;
                    // [Dedup] Remove from in-flight map only if tag matches this job
                    EraseInFlightTileLocked(MakeTileHash(it->tileCoord.col, it->tileCoord.row, it->tileCoord.lod), it->imageId, it->genID);
                }
                it = m_pendingJobs.erase(it);
                m_cancelCount++;
            } else {
                ++it;
            }
        }
        if (removedTiles > 0) m_activeTileJobs.fetch_sub(removedTiles);
        
        // 2. Stop BUSY workers working on old IDs in the same slot
        for (auto& w : m_workers) {
            if (w.state == WorkerState::BUSY && w.currentSlot == targetSlot && w.currentId != currentId) {
                w.stopSource.request_stop();
                // [Phase 4.1] Kill any active subprocess for this worker immediately
                if (w.activeWorkerProcess) {
                    TerminateProcess(w.activeWorkerProcess, static_cast<UINT>(E_ABORT));
                    // Do not close handle here, the thread's wait loop will close it or we close it on reuse
                }
            }
        }
    }

    PurgeDeferredJobs(true, targetSlot, true, currentId);

    // 3. Immediately abort any master warmup belonging to the old primary image
    if (targetSlot == PaneSlot::Primary &&
        m_masterWarmupRunning.load(std::memory_order_relaxed) &&
        m_masterWarmupImageId.load(std::memory_order_relaxed) != currentId) {
        StopMasterWarmup();
    }
}

void HeavyLanePool::CancelSlot(PaneSlot targetSlot) {
    {
        std::lock_guard lock(m_poolMutex);
        auto it = m_pendingJobs.begin();
        int removedTiles = 0;
        while (it != m_pendingJobs.end()) {
            if (it->targetSlot == targetSlot) {
                if (it->type == JobType::Tile) {
                    removedTiles++;
                    EraseInFlightTileLocked(MakeTileHash(it->tileCoord.col, it->tileCoord.row, it->tileCoord.lod), it->imageId, it->genID);
                }
                it = m_pendingJobs.erase(it);
                m_cancelCount++;
            } else {
                ++it;
            }
        }
        if (removedTiles > 0) m_activeTileJobs.fetch_sub(removedTiles);
        for (auto& w : m_workers) {
            if (w.state == WorkerState::BUSY && w.currentSlot == targetSlot) {
                w.stopSource.request_stop();
                if (w.activeWorkerProcess) {
                    TerminateProcess(w.activeWorkerProcess, static_cast<UINT>(E_ABORT));
                }
            }
        }
    }
    PurgeDeferredJobs(true, targetSlot, false, 0);
    if (targetSlot == PaneSlot::Primary) {
        StopMasterWarmup();
    }
}

void HeavyLanePool::CancelAll() {
    {
        std::lock_guard lock(m_poolMutex);
        
        int discardedTiles = 0;
        for (const auto& job : m_pendingJobs) {
            if (job.type == JobType::Tile) discardedTiles++;
        }
        if (discardedTiles > 0) m_activeTileJobs.fetch_sub(discardedTiles);
        
        m_pendingJobs.clear();
        m_inFlightTiles.clear(); // [Dedup] Reset in-flight tracking
        for (auto& w : m_workers) {
            w.stopSource.request_stop();
            if (w.activeWorkerProcess) {
                TerminateProcess(w.activeWorkerProcess, static_cast<UINT>(E_ABORT));
            }
        }
    }

    PurgeDeferredJobs(false, PaneSlot::Primary, false, 0);
    StopMasterWarmup();
}

// ============================================================================
// Worker Loop
// ============================================================================

void HeavyLanePool::FinishLODCacheBuildAndResume(ImageID imageId, bool succeeded, bool countFailure) {
    std::vector<JobInfo> toResume;
    std::vector<JobInfo> staleJobs;
    {
        // Hold m_deferredMutex while clearing m_lodCacheBuilding and draining m_deferredTileJobs
        // so deferring workers double-checking m_lodCacheBuilding under m_deferredMutex never lose a wakeup.
        std::lock_guard lock(m_deferredMutex);
        m_lodCacheBuilding.store(false, std::memory_order_release);
        if (!succeeded && countFailure) {
            m_lodCacheFailCount.fetch_add(1, std::memory_order_relaxed);
        }
        for (auto& job : m_deferredTileJobs) {
            if (job.imageId == imageId) {
                toResume.push_back(std::move(job));
            } else {
                staleJobs.push_back(std::move(job));
            }
        }
        m_deferredTileJobs.clear();
    }

    {
        // Brief lock ensures any waiter checking m_lodCacheBuilding under m_lodCacheMutex has entered wait_for.
        std::lock_guard condLock(m_lodCacheMutex);
    }
    m_lodCacheCond.notify_all();

    if (!toResume.empty() || !staleJobs.empty()) {
        std::lock_guard lock(m_poolMutex);
        for (const auto& stale : staleJobs) {
            if (stale.type == JobType::Tile) {
                EraseInFlightTileLocked(MakeTileHash(stale.tileCoord.col, stale.tileCoord.row, stale.tileCoord.lod), stale.imageId, stale.genID);
            }
        }
        if (!toResume.empty()) {
            const int resumeCount = static_cast<int>(toResume.size());
            for (auto& job : toResume) {
                m_pendingJobs.push_back(std::move(job));
            }
            std::make_heap(m_pendingJobs.begin(), m_pendingJobs.end());
            TryExpand();
            m_activeTileJobs.fetch_add(resumeCount);
            m_poolCv.notify_all();

            QV_LOG("Pool_ResumeDeferred",
                TraceLoggingUInt64(static_cast<uint64_t>(resumeCount), "Count"),
                TraceLoggingUInt64(imageId, "ImageID"));
        }
    }
}

void HeavyLanePool::PurgeDeferredJobs(bool filterBySlot, PaneSlot targetSlot, bool keepMatchingImageId, ImageID keepImageId) {
    std::vector<JobInfo> dropped;
    {
        std::lock_guard lock(m_deferredMutex);
        auto it = m_deferredTileJobs.begin();
        while (it != m_deferredTileJobs.end()) {
            const bool slotMatches = !filterBySlot || (it->targetSlot == targetSlot);
            const bool idMatchesDrop = !keepMatchingImageId || (it->imageId != keepImageId);
            if (slotMatches && idMatchesDrop) {
                dropped.push_back(std::move(*it));
                it = m_deferredTileJobs.erase(it);
            } else {
                ++it;
            }
        }
    }

    if (!dropped.empty()) {
        std::lock_guard lock(m_poolMutex);
        for (const auto& job : dropped) {
            if (job.type == JobType::Tile) {
                EraseInFlightTileLocked(MakeTileHash(job.tileCoord.col, job.tileCoord.row, job.tileCoord.lod), job.imageId, job.genID);
            }
        }
    }
}

void HeavyLanePool::WorkerLoop(int workerId, std::stop_token st) {
    // Initialize COM for background codecs (WIC for HEIC/TIFF etc.)
    struct ComInitScope {
        bool succeeded = false;
        ComInitScope() {
            succeeded = SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED));
        }
        ~ComInitScope() {
            if (succeeded) CoUninitialize();
        }
    } comScope;

    Worker& self = m_workers[workerId];
    
    QV_LOG("Worker_Lifecycle",
        TraceLoggingString("Started", "Action"),
        TraceLoggingInt32(workerId, "WorkerId"));
    
    while (!st.stop_requested()) {
        JobInfo job;
        [[maybe_unused]] bool taken = false;

        // Wait for job
        {
            std::unique_lock lock(m_poolMutex);
            m_poolCv.wait(lock, [&] {
                // In Titan Mode, we persist even if empty (until stop_requested)
                // But generally we wait until there IS a job or stop is requested.
                // [Fix] Enforce Concurrency Limit at Wakeup
                // High-index workers (e.g. 7) should NOT take jobs if limit is low (e.g. 4).
                int limit = m_concurrencyLimit.load();
                bool allowed = (limit == 0 || workerId < limit);
                
                return st.stop_requested() || (!m_pendingJobs.empty() && allowed);
            });
            
            if (st.stop_requested()) break;
            if (m_pendingJobs.empty()) continue; // Spurious wake
            
            // Take job (Heap Pop)
            std::pop_heap(m_pendingJobs.begin(), m_pendingJobs.end());
            job = m_pendingJobs.back();
            m_pendingJobs.pop_back();
            
            taken = true;
            
            // [Smart Pull] Check 1: Generation ID
            // If job is from an old generation (before Flush), assert it's dead.
            if (job.genID != m_generationID.load()) {
                if (job.type == JobType::Tile) {
                    m_activeTileJobs.fetch_sub(1);
                    // [Dedup] Already under m_poolMutex
                    EraseInFlightTileLocked(MakeTileHash(job.tileCoord.col, job.tileCoord.row, job.tileCoord.lod), job.imageId, job.genID);
                }
                continue;
            }

            self.currentPath = job.path;
            self.currentId = job.imageId;  // [ImageID]
            self.currentSlot = job.targetSlot;
            self.stopSource = std::stop_source();  // Fresh stop source for this job
            self.state = WorkerState::BUSY;
            m_busyCount.fetch_add(1);
        }

        // [Titan Guard] Pool Throttling
        // Deprecated: Loop now enforces admission at the Condition Variable.
        // Also, TryExpand aggressively kills excess workers if limit drops.
        // So we don't need to yield here.


        // [Smart Pull] Check 2: Visibility & State (Only for Tiles)
        // Check if tile is still valid (not reset by Zoom or scrolled away)
        if (job.type == JobType::Tile) {
             if (auto tm = m_parent->GetTileManager()) {
                 // 1. Check Layer State (Zoom Cancellation)
                 // Use direct layer access for speed and atomic check
                 if (auto layer = tm->GetLayer(job.tileCoord.lod)) {
                     // If state is Empty (UNLOADED), it means it was evicted or reset. Abort.
                     if (layer->GetState(job.tileCoord.col, job.tileCoord.row) == QuickView::TileStateCode::Empty) {
                         m_busyCount.fetch_sub(1);
                         m_activeTileJobs.fetch_sub(1);
                         { std::lock_guard dlock(m_poolMutex); EraseInFlightTileLocked(MakeTileHash(job.tileCoord.col, job.tileCoord.row, job.tileCoord.lod), job.imageId, job.genID); }
                         self.state = WorkerState::STANDBY;
                         continue;
                     }
                 }

                 // 2. Check Visibility (Viewport Intersection)
                 auto key = TileKey::From(job.tileCoord.col, job.tileCoord.row, job.tileCoord.lod);
                 if (!tm->IsVisible(key)) {
                     // Not visible anymore -> Must notify Manager to reset state!
                     tm->OnTileCancelled(key);
                     
                     m_busyCount.fetch_sub(1);
                     m_activeTileJobs.fetch_sub(1); 
                     { std::lock_guard dlock(m_poolMutex); EraseInFlightTileLocked(MakeTileHash(job.tileCoord.col, job.tileCoord.row, job.tileCoord.lod), job.imageId, job.genID); }
                     self.state = WorkerState::STANDBY;
                     continue;
                 }
             }
        }
        
        // Perform decode
        [[maybe_unused]] auto t0 = std::chrono::steady_clock::now();
        
        // [Fix Bug #85] RAII-based IO permit management
        // Ensures permit is always released even on cancellation, early return, or exception.
        ScopedIOSlot ioSlot(m_ioSemaphore, !m_isTitanMode);

        // [Safety] Post-Acquire Check
        // We might have waited 1-2 seconds to get here. Check if still needed.
        bool stillValid = !st.stop_requested();
        if (stillValid && job.type == JobType::Tile) {
             if (auto tm = m_parent->GetTileManager()) {
                 // 1. Check Layer State (Zoom Cancellation)
                 if (auto layer = tm->GetLayer(job.tileCoord.lod)) {
                     if (layer->GetState(job.tileCoord.col, job.tileCoord.row) == QuickView::TileStateCode::Empty) {
                         stillValid = false;
                     }
                 }
                 // 2. Check Visibility (Viewport Intersection)
                 if (stillValid) {
                     auto key = TileKey::From(job.tileCoord.col, job.tileCoord.row, job.tileCoord.lod);
                     if (!tm->IsVisible(key)) {
                         stillValid = false;
                         tm->OnTileCancelled(key); // [Fix Gaps] Reset status
                     }
                 }
             }
        }

        if (!stillValid) {
            m_busyCount.fetch_sub(1);
            m_activeTileJobs.fetch_sub(1); 
            { std::lock_guard dlock(m_poolMutex); EraseInFlightTileLocked(MakeTileHash(job.tileCoord.col, job.tileCoord.row, job.tileCoord.lod), job.imageId, job.genID); }
            self.state = WorkerState::STANDBY;
            continue;
        }

        // Pass the whole job info
        PerformDecode(workerId, job, st, &self.loaderName);
        
        // ioSlot released automatically here

        auto t1 = std::chrono::steady_clock::now();
        
        // Decode complete
        m_busyCount.fetch_sub(1);
        self.lastActiveTime = t1;
        self.isFullDecode = job.isFullDecode; // Save decode mode
        
        // [User Feedback] Decision: become hot-spare or destroy?
        if (ShouldBecomeHotSpare(workerId)) {
            self.state = WorkerState::STANDBY;
        } else {
            // Will be cleaned up by shrinker
            self.state = WorkerState::DRAINING;
            break;
        }
    }
    
    // Cleanup
    {
        std::lock_guard lock(m_poolMutex);
        self.state = WorkerState::SLEEPING;
        m_activeCount.fetch_sub(1);
        
        // [Fix Bug #85] Break the Race Condition. 
        // If this worker is exiting due to cancellation, but new jobs arrived 
        // while it was BUSY, we must wake a replacement worker to carry on.
        if (!m_pendingJobs.empty()) {
            TryExpand();
        }
    }
}

// ============================================================================
// Pool Expansion / Shrinking
// ============================================================================

void HeavyLanePool::TryExpand() {
    // [Optimization] Aggressive Expansion Strategy
    
    // [Titan Mode] Logic: Pre-heat EXACTLY the needed number of threads
    // If Limit is 4, we spawn Workers 0-3. We do NOT spawn 4-13.
    // This reduces contention and ensures "notify_all" targets valid workers.
    if (m_isTitanMode) {
        int limit = m_concurrencyLimit.load();
        int targetFn = (limit > 0) ? limit : m_cap;
        
        // Safety: clamp to physical capacity
        if (targetFn > m_cap) targetFn = m_cap;

        for (int i = 0; i < m_cap; ++i) {
             if (i < targetFn) {
                 // Spawn/Preheat if needed
                 if (m_workers[i].state == WorkerState::SLEEPING) {
                      // [Fix] Must clean up old thread before reuse — destroying a joinable
                      // std::thread calls std::terminate(). Use detach() instead of join()
                      // because TryExpand runs on UI thread and join() would block rendering.
                      // Worker is already SLEEPING (WorkerLoop exited), detach is safe.
                      if (m_workers[i].thread.joinable()) {
                          m_workers[i].thread.detach();
                      }
                      m_workers[i].threadStopSource = std::stop_source();
                      m_workers[i].thread = std::thread([this, i](std::stop_token st) {
                        WorkerLoop(i, st);
                      }, m_workers[i].threadStopSource.get_token());
                      m_workers[i].state = WorkerState::STANDBY;
                      m_workers[i].lastActiveTime = std::chrono::steady_clock::now();
                      m_activeCount.fetch_add(1);
                  }
             } else {
                 // [Titan Strict] Kill Excess Workers (i >= Target)
                 // If we switched from 14 -> 2, we must kill 12.
                 if (m_workers[i].state != WorkerState::SLEEPING) {
                     // [Fast Exit] Signal thread stop
                     m_workers[i].threadStopSource.request_stop();
                     m_poolCv.notify_all();
                     // We detach or join? 
                     // HeavyLanePool owns them, so we must join if we want to reuse the slot?
                     // Actually, if we just request_stop, it will exit loop and become SLEEPING.
                     // But we need to join it to clean up the std::thread object before reusing?
                     // Yes. But we are in TryExpand (called from Submit). Joining here might block UI.
                     // Better strategy: Let Shrinker handle cleanup? 
                     // Or just Detach here if we want instant kill.
                     // For Titan mode switching, Detach is safest to avoid lag.
                     if (m_workers[i].thread.joinable()) {
                         m_workers[i].thread.detach(); 
                     }
                     m_workers[i].state = WorkerState::SLEEPING; // Reset slot
                     m_activeCount.fetch_sub(1);
                 }
             }
        }
        return;
    }

    // Maintain (Active Workers == Pending Jobs + 1 Hot Spare)
    // Limits: Cannot exceed m_cap.
    
    int pending = (int)m_pendingJobs.size();
    int idle = 0;
    
    // Count current state
    for (const auto& w : m_workers) {
        if (w.state == WorkerState::STANDBY) idle++;
    }
    
    // We want enough workers to cover all pending jobs, PLUS one extra for immediate response
    // if a new high-priority job comes in during this batch.
    int targetIdle = 1; 
    
    // If (idle < pending + 1), try to spawn more.
    
    // [User Request] Remove artificial hardcap (e.g. 8). Use full m_cap (CPU-2).
    int effectiveCap = m_cap;

    // Iterate and fill slots until satisfied or full
    for (int i = 0; i < effectiveCap; ++i) {
        if (idle >= pending + targetIdle) break; // Have enough coverage
        
        if (m_workers[i].state == WorkerState::SLEEPING) {
            // Found a slot! Spawn.
            // [Fast Exit] Use std::thread with explicit stop_source
            // [Fix] Must clean up old thread before reuse — destroying a joinable
            // std::thread calls std::terminate(). Use detach() (not join) to avoid
            // blocking the UI thread. Worker is SLEEPING so detach is safe.
            if (m_workers[i].thread.joinable()) {
                m_workers[i].thread.detach();
            }
            m_workers[i].threadStopSource = std::stop_source();
            m_workers[i].thread = std::thread([this, i](std::stop_token st) {
                WorkerLoop(i, st);
            }, m_workers[i].threadStopSource.get_token());
            
            m_workers[i].state = WorkerState::STANDBY;
            m_workers[i].lastActiveTime = std::chrono::steady_clock::now();
            
            m_activeCount.fetch_add(1);
            idle++; // Now we have one more idle worker
        }
    }
}

void HeavyLanePool::ShrinkerLoop(std::stop_token st) {
    while (!st.stop_requested()) {
        // Run every 1 second
        std::this_thread::sleep_for(std::chrono::seconds(1));
        if (st.stop_requested()) break;
        
        // [Titan Mode] Disable shrinking. Threads are persistent.
        if (m_isTitanMode) continue;

        std::lock_guard lock(m_poolMutex);
        auto now = std::chrono::steady_clock::now();
        
        // Timeout for hot-spares (e.g., 5 seconds)
        const auto timeout = std::chrono::seconds(5);
        
        // We always want to keep AT LEAST 1 worker alive (if cap > 0)
        [[maybe_unused]] int stayAliveCount = 0;
        
        for (int i = 0; i < m_cap; ++i) {
            if (m_workers[i].state == WorkerState::STANDBY) {
                // If this is the FIRST STANDBY/BUSY worker, don't kill it (keep as hot-spare)
                // Actually, let's keep one worker Slot 0 alive if possible.
                if (i == 0) {
                    stayAliveCount++;
                    continue; 
                }
                
                if (now - m_workers[i].lastActiveTime > timeout) {
                    // Signal stop via threadStopSource
                    m_workers[i].threadStopSource.request_stop(); 
                    
                    // Notify to wake up the CV wait in WorkerLoop
                    m_poolCv.notify_all();
                    
                    // We detach immediately to reclaim slot? No, let it exit gracefully.
                    // But we need to join it eventually.
                    // Simplified: just detach.
                    if (m_workers[i].thread.joinable()) {
                        m_workers[i].thread.detach();
                    }
                    m_workers[i].state = WorkerState::SLEEPING;
                    m_activeCount.fetch_sub(1);
                }
            }
        }
    }
}

bool HeavyLanePool::ShouldBecomeHotSpare([[maybe_unused]] int workerId) {
    // Decision logic:
    // 1. Total active workers should not exceed some "baseline" if idle for too long.
    // 2. But if we JUST finished a job, we usually stay STANDBY for at least a few seconds.
    // The shrinker thread handles the actual timeout.
    // [Titan] If ThreadLocalHandle disabled, destroy thread to release memory?
    // User requirement: "Disable reuse, use and release immediately".
    // [Fix] In Titan Mode (Defense), we MUST keep the thread alive (STANDBY) 
    // to handle the next tile efficiently. The "Disable Reuse" logic applies to 
    // internal codec handles (handled by LoadJpegRegion_V3 stack allocation), 
    // not the OS thread itself.
    // So we always return true here to let the worker go back to Sleep/Wait.
    if (m_isTitanMode) return true;

    if (!m_useThreadLocalHandle) {
        // Legacy mode check... usually we still want to keep thread.
        // But let's trust m_isTitanMode override relative logic.
    }
    
    // Here we just return true unless we are shutting down.
    return true; 
}

void HeavyLanePool::PerformDecode(int workerId, const JobInfo& job, std::stop_token st, std::wstring* outLoaderName) {
    // [Safety] RAII Decrement for Tile Jobs + Dedup Cleanup
    struct TileJobGuard {
        HeavyLanePool* pool;
        QuickView::TileCoord coord;
        ImageID imageId;
        uint32_t genId;
        bool isTile;
        bool deferred = false; // [Phase 4.1] E_PENDING flag
        ~TileJobGuard() {
            if (isTile) {
                pool->m_activeTileJobs.fetch_sub(1);
                if (!deferred) {
                    std::lock_guard dlock(pool->m_poolMutex);
                    pool->EraseInFlightTileLocked(MakeTileHash(coord.col, coord.row, coord.lod), imageId, genId);
                }
            }
        }
    } guard{ this, job.tileCoord, job.imageId, job.genID, job.type == JobType::Tile };

    if (job.path.empty()) {
        if (job.type == JobType::Tile) {
            if (auto tm = m_parent->GetTileManager()) {
                tm->OnTileCancelled(TileKey::From(job.tileCoord.col, job.tileCoord.row, job.tileCoord.lod));
            }
        }
        return;
    }
    
    auto start = std::chrono::high_resolution_clock::now();

    // Access worker to check stopSource
    Worker& self = m_workers[workerId]; 
    
    struct CancelCtx { std::stop_token* st; std::stop_source* src; };
    CancelCtx cancelCtx = { &st, &self.stopSource };
    QuickView::SimplePredicate cancelPred;
    cancelPred.ctx = &cancelCtx;
    cancelPred.pfn = [](void* c) -> bool {
        auto* cc = static_cast<CancelCtx*>(c);
        return cc->st->stop_requested() || cc->src->stop_requested();
    };

    if (cancelPred()) {
        if (job.type == JobType::Tile) {
            if (auto tm = m_parent->GetTileManager()) {
                tm->OnTileCancelled(TileKey::From(job.tileCoord.col, job.tileCoord.row, job.tileCoord.lod));
            }
        }
        return;
    }

    // [Phase 4.1] Bug 3: Visibility Culling - Drop stale jobs instantly
    if (job.type == JobType::Tile) {
        if (auto tm = m_parent->GetTileManager()) {
            auto* layer = tm->GetLayer(job.tileCoord.lod);
            if (layer) {
                auto state = layer->GetState(job.tileCoord.col, job.tileCoord.row);
                if (state != QuickView::TileStateCode::Queued && state != QuickView::TileStateCode::Loading) {
                    m_cancelCount++;
                    return; // Guard auto-handles cleanup, NO OnTileCancelled ping
                }
            }
        }
    }

    QuickView::RawImageFrame rawFrame;
    std::wstring loaderName;
    CImageLoader::ImageMetadata meta;
    HRESULT hr = E_FAIL;
    
    auto decodeStart = std::chrono::high_resolution_clock::now();

         if (job.type == JobType::Standard) {
              // --- Standard Decode (Full/Scaled) ---
              const bool useScaledBase = !job.isFullDecode && ((job.targetSlot == PaneSlot::Primary && m_isTitanMode) || job.decodeScaledBase);
              int targetW = 0, targetH = 0;
              if (!job.isFullDecode) {
                   int screenW = GetSystemMetrics(SM_CXSCREEN);
                   int screenH = GetSystemMetrics(SM_CYSCREEN);
                   int effSrcW = (job.srcW > 0) ? job.srcW : m_titanSrcW;
                   int effSrcH = (job.srcH > 0) ? job.srcH : m_titanSrcH;
                   if (effSrcW > 0 && effSrcH > 0) {
                       QuickView::ComputeTitanBaseLayerSize(effSrcW, effSrcH, screenW, screenH, targetW, targetH);
                   }
               }

              bool animProbed = false;
              auto tryHijackMmfAnimation = [&]() -> bool {
                  if (animProbed || !job.mmf || !job.mmf->IsValid()) return false;
                  animProbed = true;
                  const uint8_t* d = job.mmf->data();
                  size_t sz = job.mmf->size();
                  std::unique_ptr<IAnimationDecoder> animDecoder;

                  // Magic-byte format detection (mirrors DetectFormatFromContent)
                  if (sz >= 12 && memcmp(d, "RIFF", 4) == 0 && memcmp(d + 8, "WEBP", 4) == 0)
                      animDecoder = CreateWebPAnimator();
                  else if (sz >= 6 && (memcmp(d, "GIF87a", 6) == 0 || memcmp(d, "GIF89a", 6) == 0))
                      animDecoder = CreateWuffsAnimator();
                  else if (sz >= 8 && d[0] == 0x89 && d[1] == 'P' && d[2] == 'N' && d[3] == 'G') {
                      if (HasPngActlChunkBeforeIdat(d, sz)) {
                          animDecoder = CreateWuffsAnimator();
                      }
                  }
                  else if (sz >= 2 && d[0] == 0xFF && d[1] == 0x0A)
                      animDecoder = CreateJxlAnimator(); // JXL naked codestream
                  else if (sz >= 12 && d[0] == 0 && d[1] == 0 && d[2] == 0 && d[3] == 0x0C &&
                           d[4] == 'J' && d[5] == 'X' && d[6] == 'L' && d[7] == ' ')
                      animDecoder = CreateJxlAnimator(); // JXL ISOBMFF container
                  else if (sz >= 12 && (memcmp(d + 4, "ftypavif", 8) == 0 || memcmp(d + 4, "ftypavis", 8) == 0))
                      animDecoder = CreateAvifAnimator(); // AVIF / AVIS container

                  if (animDecoder && animDecoder->Initialize(job.mmf, PixelFormat::BGRA8888) && animDecoder->IsAnimated()) {
                      auto firstFrame = animDecoder->GetNextFrame();
                      if (firstFrame && firstFrame->pixels) {
                          rawFrame.pixels = firstFrame->pixels;
                          rawFrame.width = firstFrame->width;
                          rawFrame.height = firstFrame->height;
                          rawFrame.stride = firstFrame->stride;
                          rawFrame.format = firstFrame->format;
                          rawFrame.quality = QuickView::DecodeQuality::Full;
                          rawFrame.exifOrientation = firstFrame->exifOrientation;
                          rawFrame.iccProfile = std::move(firstFrame->iccProfile);
                          rawFrame.colorInfo = firstFrame->colorInfo;
                          rawFrame.hdrMetadata = firstFrame->hdrMetadata;
                          rawFrame.dpiX = firstFrame->dpiX;
                          rawFrame.dpiY = firstFrame->dpiY;
                          rawFrame.frameMeta = firstFrame->frameMeta;
                          rawFrame.memoryDeleter = std::move(firstFrame->memoryDeleter);
                          firstFrame->pixels = nullptr;
                          firstFrame->memoryDeleter.Clear();

                          rawFrame.animator = std::move(animDecoder);
                          meta.Width = rawFrame.width;
                          meta.Height = rawFrame.height;
                          meta.ExifOrientation = rawFrame.exifOrientation;
                          meta.colorInfo = rawFrame.colorInfo;
                          meta.hdrMetadata = rawFrame.hdrMetadata;
                          if (!rawFrame.iccProfile.empty()) {
                              meta.HasEmbeddedColorProfile = true;
                              meta.iccProfileData.assign(rawFrame.iccProfile.begin(), rawFrame.iccProfile.end());
                          }

                          hr = S_OK;
                          loaderName = L"Animator (MMF)";
                          QV_LOG("Anim_Probe", TraceLoggingString("Hijacked to Animator", "Action"));
                          return true;
                      }
                  }
                  return false;
              };

              // [Phase 3] Titan Mode: Route Base Layer to killable subprocess unless file is animated
              if (useScaledBase && targetW > 0 && targetH > 0) {
                   tryHijackMmfAnimation();
              }
              if (FAILED(hr) && useScaledBase && targetW > 0 && targetH > 0) {
                   bool expectsMasterCache = (job.targetSlot == PaneSlot::Primary && m_isTitanMode) && ShouldWarmupMasterBacking();
                   bool warmupResolved = false;

                   if (expectsMasterCache && m_masterWarmupImageId.load(std::memory_order_acquire) == job.imageId) {
                        QV_LOG("Worker_Route", TraceLoggingString("Phase4 WaitMasterWarmup", "Action"));
                        std::unique_lock<std::mutex> waitLock(m_lodCacheMutex);
                        while (!m_masterWarmupReady.load(std::memory_order_acquire)) {
                            if (cancelPred()) {
                                return; // abort
                            }
                            m_lodCacheCond.wait_for(waitLock, std::chrono::milliseconds(100));
                            if (m_masterWarmupImageId.load(std::memory_order_acquire) != job.imageId) {
                                break;
                            }
                        }
                        waitLock.unlock();

                        const uint8_t* masterView = nullptr;
                        int mW = 0, mH = 0, mS = 0;
                        QuickView::PixelColorMetadata masterColorMeta;
                        std::unique_lock<std::mutex> masterLock;
                        if (AcquireMasterBackingView(job.imageId, &masterView, &mW, &mH, &mS, masterLock, &masterColorMeta)) {
                            size_t dstStride = (size_t)targetW * 4;
                            size_t dstSize = dstStride * targetH;
                            uint8_t* dstBuf = (uint8_t*)_aligned_malloc(dstSize, 64);
                            
                            if (dstBuf) {
                                ImageLoaderSimd::ResizeBilinear(masterView, mW, mH, mS,
                                                          dstBuf, targetW, targetH, (int)dstStride);
                                
                                rawFrame.pixels = dstBuf;
                                rawFrame.width = targetW;
                                rawFrame.height = targetH;
                                rawFrame.stride = (int)dstStride;
                                rawFrame.format = QuickView::PixelFormat::BGRA8888;
                                rawFrame.memoryDeleter = QuickView::MemoryDeleter::FromAlignedFree();
                                rawFrame.srcWidth = mW;   // [v10.1] Preserve original resolution
                                rawFrame.srcHeight = mH;  // for cache-hit metadata recovery
                                QuickView::ApplyColorMetadata(rawFrame, masterColorMeta, true);
                                
                                meta.Width = mW;
                                meta.Height = mH;
                                meta.ExifOrientation = rawFrame.exifOrientation;
                                meta.colorInfo = rawFrame.colorInfo;
                                meta.hdrMetadata = rawFrame.hdrMetadata;
                                if (!rawFrame.iccProfile.empty()) {
                                    meta.HasEmbeddedColorProfile = true;
                                }

                                loaderName = L"MasterWarmup(MMF)";
                                hr = S_OK;
                                warmupResolved = true;
                                QV_LOG("Worker_Route", TraceLoggingString("Phase4 ResolvedViaMasterWarmup", "Action"));
                            }
                        }
                   }

                   if (!warmupResolved) {
                        QV_LOG("Worker_Route", TraceLoggingString("Phase3 TitanBaseLayer DecodeWorker", "Action"));
                       hr = LaunchDecodeWorker(self, job, targetW, targetH, rawFrame, meta, cancelPred, false, !job.allowFakeBase);
                       if (SUCCEEDED(hr)) {
                           loaderName = (rawFrame.width <= 1 && rawFrame.height <= 1 &&
                                         (meta.Width > 2 || meta.Height > 2))
                               ? L"DecodeWorker (Fake Base)"
                               : L"DecodeWorker";
                       } else if (hr == E_ABORT) {
                           // Cancelled by user switching — normal flow
                           return;
                       }
                       // On failure, fall through to inline decode below
                   }
              }

              // Inline decode (non-Titan, or subprocess fallback)
              if (FAILED(hr)) {
              // [Optimization] Use MMF if available (Zero-Copy)
              // Only use memory loader for formats that have true Zero-Copy memory decoders (JPEG).
              // For WIC formats (TIFF, AVIF, etc), loading from MMF via SHCreateMemStream COPIES the file,
              // leading to massive memory bloat/OOM for 1GB+ large files. Pass directly to file loader instead.
              {
                  auto* ctx = new(std::nothrow) AuxLayerReadyCtx{ this, job.path, job.imageId, job.targetSlot, job.generationId };
                  if (ctx) {
                      rawFrame.onAuxLayerReady.ctx = ctx;
                      rawFrame.onAuxLayerReady.pfn = [](void* c, std::unique_ptr<QuickView::AuxLayer> aux, QuickView::GpuBlendOp op, QuickView::GpuShaderPayload payload) {
                          auto* lctx = static_cast<AuxLayerReadyCtx*>(c);
                          EngineEvent ev;
                          ev.type = EventType::AuxLayerReady;
                          ev.filePath = lctx->path;
                          ev.imageId = lctx->id;
                          ev.targetSlot = lctx->targetSlot;
                          ev.generationId = lctx->generationId;
                          ev.auxLayer = std::move(aux);
                          ev.blendOp = op;
                          ev.shaderPayload = payload;
                          lctx->pool->QueueResult(std::move(ev));
                      };
                      rawFrame.onAuxLayerReady.ctxDeleter = [](void* c) { delete static_cast<AuxLayerReadyCtx*>(c); };
                  }
              }

              const auto fmt = (job.titanFormat != QuickView::TitanFormat::Unknown) ? job.titanFormat : m_titanFormat.load();
              bool supportsMmfDecode = QuickView::SupportsTitanMemoryDecode(fmt);
              const bool inlineAllowFakeBase = job.allowFakeBase;
              const bool inlineTitanFlag = (job.targetSlot == PaneSlot::Primary) ? m_isTitanMode.load() : job.decodeScaledBase;
                                        
              if (job.mmf && job.mmf->IsValid()) {
                   // [Fix] Animation probe for MMF path: animated files need an Animator
                   // lifecycle that LoadBufferUnified cannot provide.
                   // NOTE: m_titanFormat is unreliable for non-Titan jobs (defaults to Other),
                   // so we probe magic bytes before checking supportsMmfDecode.
                   bool animResolved = tryHijackMmfAnimation();

                   QuantumArena* effectiveArena = nullptr;
                   if (!animResolved) {
                       if (supportsMmfDecode) {
                           hr = m_loader->LoadToFrameFromMemory(job.mmf->data(), job.mmf->size(), &rawFrame, effectiveArena, targetW, targetH, &loaderName, &meta, job.targetHdrHeadroomStops, job.mmf);
                           if (FAILED(hr) && hr != E_ABORT && hr != E_ACCESSDENIED) {
                               // Fallback to file if MMF decode fails
                               hr = m_loader->LoadToFrame(job.path.c_str(), &rawFrame, effectiveArena, targetW, targetH, &loaderName, cancelPred, &meta, inlineAllowFakeBase, inlineTitanFlag, job.targetHdrHeadroomStops, job.targetPrimaries, job.mmf);
                           } else if (SUCCEEDED(hr)) {
                               // MMF Decode Success -> Trigger Touch-Up Prefetch!
                               TriggerPrefetch(job.mmf);
                           }
                       } else {
                           hr = m_loader->LoadToFrame(job.path.c_str(), &rawFrame, effectiveArena, targetW, targetH, &loaderName, cancelPred, &meta, inlineAllowFakeBase, inlineTitanFlag, job.targetHdrHeadroomStops, job.targetPrimaries, job.mmf);
                       }
                   }
              } else {
                   QuantumArena* effectiveArena = nullptr;
                   hr = m_loader->LoadToFrame(job.path.c_str(), &rawFrame, effectiveArena, targetW, targetH, &loaderName, cancelPred, &meta, inlineAllowFakeBase, inlineTitanFlag, job.targetHdrHeadroomStops, job.targetPrimaries, job.mmf);
              }
              } // end FAILED(hr) inline fallback
              // [Baseline Benchmark] Measure performance from Standard (base layer) decode
              // This runs ONCE per Titan image, immediately after the base decode completes.
              // The measured throughput (MP/s) determines optimal tile thread count.
               if (job.targetSlot == PaneSlot::Primary && SUCCEEDED(hr) && m_benchPhase == BenchPhase::PENDING) {
                   auto benchEnd = std::chrono::high_resolution_clock::now();
                   int benchMs = (int)std::chrono::duration_cast<std::chrono::milliseconds>(benchEnd - decodeStart).count();
                   if (rawFrame.IsValid() && benchMs > 0) {
                       double outPixels = (double)rawFrame.width * rawFrame.height;
                       int srcWidth = (meta.Width > 0) ? (int)meta.Width : rawFrame.width * 8;
                       int srcHeight = (meta.Height > 0) ? (int)meta.Height : rawFrame.height * 8;
                       
                       // [Perf] Detect Progressive JPEG for memory-aware concurrency
                       bool isProgressiveJPEG = false;
                       if (job.mmf && job.mmf->IsValid()) {
                           tjhandle probe = tj3Init(TJINIT_DECOMPRESS);
                           if (probe) {
                               if (tj3DecompressHeader(probe, job.mmf->data(), job.mmf->size()) == 0) {
                                   isProgressiveJPEG = (tj3Get(probe, TJPARAM_PROGRESSIVE) == 1);
                               }
                               tj3Destroy(probe);
                           }
                       }
                       
                       
                       // [v8.4 Fix] If the Base Layer is a Fake 1x1, its real MP/s is 0.
                       // This would cause the auto-regulator to maliciously throttle the pool to < 3 threads, 
                       // crippling our N+1 Native Region Decoding. We simulate 100 MP/s to unlock full core usage!
                        if (loaderName.contains(L"Fake Base") ||
                            (rawFrame.width <= 1 && rawFrame.height <= 1)) {
                            QV_LOG("Baseline_FakeBase", TraceLoggingString("FakeBaseSimulate100MPS", "Action"));
                           RecordBaselineSample(10000000.0, 100.0, srcWidth, srcHeight, isProgressiveJPEG);
                       } else {
                           RecordBaselineSample(outPixels, (double)benchMs, srcWidth, srcHeight, isProgressiveJPEG);
                       }
                       m_isProgressiveJPEG.store(isProgressiveJPEG, std::memory_order_release); // [P14] Cache for LOD decode
                       
                       // [JXL] Check if base layer is a true progressive DC preview.
                       // Do not treat "Fake Base Prog" as native-region capable.
                       if (m_titanFormat.load() == QuickView::TitanFormat::JXL) {
                            if (loaderName.contains(L"Prog DC")) {
                               m_isProgressiveJXL = true;
                                QV_LOG("Pool_FormatDetect", TraceLoggingString("ProgressiveJXL NativeRegion", "Action"));
                           } else {
                               m_isProgressiveJXL = false;
                           }
                       }
                   }
               }
               else if (job.targetSlot == PaneSlot::Primary && FAILED(hr) && m_benchPhase == BenchPhase::PENDING) {
                    // [Fix] If Base Layer decode aborted (e.g. Gigapixel JXL too massive for CPU),
                    // MUST unlock concurrency so Native Region Decoding can blast through tiles!
                    // We simulate a fast decode (100MP/s) to unlock ~14 threads.
                     QV_LOG("Baseline_FakeBase", TraceLoggingString("BaseFailedSimulate100MPS", "Action"));
                    RecordBaselineSample(10000000.0, 100.0, 10000, 10000, false);
                }
         }
         else if (job.type == JobType::Tile) {
               // --- Tile Decode ---
               // [Diagnostic] Trace missing tile (4,0)
               if (job.tileCoord.col == 4 && job.tileCoord.row == 0 && job.tileCoord.lod == 3) {
                   float scale = 1.0f / (float)(1 << job.tileCoord.lod);
                   QV_LOG("Tile_Diagnostic",
                       TraceLoggingInt32(job.tileCoord.lod, "LOD"),
                       TraceLoggingInt32(job.region.srcRect.x, "RegionX"),
                       TraceLoggingInt32(job.region.srcRect.y, "RegionY"),
                       TraceLoggingInt32(job.region.srcRect.w, "RegionW"),
                       TraceLoggingInt32(job.region.srcRect.h, "RegionH"),
                       TraceLoggingFloat32(scale, "Scale"));
               }
               
               {
                   // ============================================================
                   // [P14] Single-Decode-Then-Slice: Fast Path
                   // ============================================================
                   // Check LOD cache first — O(1) memcpy slice
                   decodeStart = std::chrono::high_resolution_clock::now();
                   {
                       LODCache cacheSnap;
                       {
                           std::lock_guard lock(m_lodCacheMutex);
                           if (m_lodCache.pixels && m_lodCache.lod == job.tileCoord.lod
                               && m_lodCache.imageId == job.imageId) {
                               cacheSnap = m_lodCache;
                           }
                       }
                       if (cacheSnap.pixels) {
                           hr = SliceTileFromLODCache(cacheSnap, job, rawFrame, loaderName);
                           if (SUCCEEDED(hr)) goto tile_decode_done;
                       }
                   }
                   
                    for (bool retriedAfterNotImpl = false; ; ) {
                    // Format-aware strategy matrix:
                    // - JPEG baseline: native ROI is best.
                    // - JPEG progressive: prefer decode-once (ROI often reparses full coefficients).
                    // - WebP: LOD0 may prefer decode-once (memory-guarded); higher LOD keeps ROI.
                    // - JXL non-progressive: decode-once mandatory.
                    // - PNG/TIFF/AVIF/HEIC/etc: decode-once mandatory (no practical native ROI).
                    const auto titanFmt = m_titanFormat.load();
                    const bool isJpeg = (titanFmt == QuickView::TitanFormat::JPEG);
                    const bool isWebp = (titanFmt == QuickView::TitanFormat::WEBP);
                    const bool isJxl = (titanFmt == QuickView::TitanFormat::JXL);
                    const bool hasPluginTileRegion = m_titanHasPluginTileRegion.load(std::memory_order_acquire);
                    const bool isProgressiveJpeg = isJpeg && m_isProgressiveJPEG.load(std::memory_order_acquire);
                    const bool hasNativeRegionDecoder =
                        (isJpeg && !isProgressiveJpeg) ||
                        isWebp ||
                        (isJxl && m_isProgressiveJXL) ||
                        hasPluginTileRegion;
                    const bool canFallbackToROI =
                        isJpeg || isWebp || (isJxl && m_isProgressiveJXL) || hasPluginTileRegion;

                    bool isSingleDecodeMandatory = false;
                    if (isJxl && !m_isProgressiveJXL) {
                        isSingleDecodeMandatory = true;
                    } else if (!isJpeg && !isWebp && !isJxl && !hasPluginTileRegion) {
                        isSingleDecodeMandatory = true;
                    }

                    const bool hasMasterBacking =
                        HasMasterBackingForImage(job.imageId) ||
                        (m_masterWarmupRunning.load(std::memory_order_acquire) &&
                         m_masterWarmupImageId.load(std::memory_order_acquire) == job.imageId);
                    const bool webpSingleDecode = ShouldUseSingleDecodeForWebP(job.tileCoord.lod);
                    const bool jpegProgressiveSingleDecode =
                        isProgressiveJpeg && ShouldUseSingleDecode(job.tileCoord.lod);
                    bool wantsSingleDecode =
                        hasMasterBacking ||
                        isSingleDecodeMandatory ||
                        webpSingleDecode ||
                        jpegProgressiveSingleDecode ||
                        (m_isTitanMode && !hasNativeRegionDecoder && ShouldUseSingleDecode(job.tileCoord.lod));

                    // [Metrics] Strategy decision trace (rate-limited).
                    {
                        static std::atomic<uint64_t> s_lastStrategyLogMs{ 0 };
                        uint64_t nowMs = GetTickCount64();
                        uint64_t prev = s_lastStrategyLogMs.load(std::memory_order_relaxed);
                        if (nowMs - prev > 500 &&
                            s_lastStrategyLogMs.compare_exchange_strong(prev, nowMs, std::memory_order_relaxed)) {
                            QV_LOG("Tile_Strategy",
                                TraceLoggingInt32(job.tileCoord.lod, "LOD"),
                                TraceLoggingBool(wantsSingleDecode, "SingleDecode"),
                                TraceLoggingBool(hasNativeRegionDecoder, "NativeROI"),
                                TraceLoggingBool(isSingleDecodeMandatory, "Mandatory"),
                                TraceLoggingBool(webpSingleDecode, "WebpOnce"),
                                TraceLoggingBool(jpegProgressiveSingleDecode, "JpgProgOnce"),
                                TraceLoggingBool(m_isProgressiveJXL, "ProgressiveJXL"));
                        }
                    }

                    // Mutable flag allows graceful fallback to ROI when decode-once is advisory (not mandatory).
                    bool preferSingleDecode = wantsSingleDecode;

                    // [B4] Check fail count — give up if too many failures
                    if (preferSingleDecode && m_lodCacheFailCount.load() >= kMaxLODCacheRetries) {
                        if (!isSingleDecodeMandatory && canFallbackToROI) {
                            // Fallback path for advisory decode-once formats (e.g. WebP LOD0, progressive JPEG).
                            preferSingleDecode = false;
                        } else {
                            hr = E_FAIL;
                            loaderName = L"LOD Exhausted";
                            // Don't reset tile to Empty — mark as permanently failed
                            goto tile_decode_done;
                        }
                    }

                    // Cache miss: Try full decode + cache
                    // [v8.4] Critical Fix: If the format has a TRUE NATIVE REGION DECODER (WebP, Progressive JXL),
                    // we MUST NOT let ShouldUseSingleDecode hijack the pipeline and force an 8.6 second 
                    // single-core full decode stall! We bypass caching and go straight to High-Concurrency Region Decoding.
                    if (preferSingleDecode) {
                        for (;;) {
                            if (cancelPred()) {
                                hr = E_ABORT;
                                goto tile_decode_done;
                            }
                            if (m_lodCacheFailCount.load() >= kMaxLODCacheRetries) {
                                hr = E_FAIL;
                                break;
                            }

                            hr = FullDecodeAndCacheLOD(self, job, rawFrame, loaderName, cancelPred);
                            if (SUCCEEDED(hr)) goto tile_decode_done;

                            // [Phase 4.1] Cache is building: serialize under m_deferredMutex and double-check
                            // m_lodCacheBuilding to avoid lost wakeup if the builder just finished.
                            if (hr == E_PENDING) {
                                bool deferredNow = false;
                                {
                                    std::lock_guard lock(m_deferredMutex);
                                    if (m_lodCacheBuilding.load(std::memory_order_acquire)) {
                                        m_deferredTileJobs.push_back(job);
                                        deferredNow = true;
                                    }
                                }
                                if (deferredNow) {
                                    guard.deferred = true;
                                    return; // Return silently, guaranteed wakeup in FinishLODCacheBuildAndResume
                                }
                                LODCache retrySnap;
                                {
                                    std::lock_guard lock(m_lodCacheMutex);
                                    if (m_lodCache.pixels && m_lodCache.lod == job.tileCoord.lod
                                        && m_lodCache.imageId == job.imageId) {
                                        retrySnap = m_lodCache;
                                    }
                                }
                                if (retrySnap.pixels) {
                                    hr = SliceTileFromLODCache(retrySnap, job, rawFrame, loaderName);
                                    if (SUCCEEDED(hr)) goto tile_decode_done;
                                }
                                continue;
                            }
                            break;
                        }
                        
                        const HRESULT kBusy = HRESULT_FROM_WIN32(ERROR_BUSY);
                        if (!isSingleDecodeMandatory && canFallbackToROI &&
                            hr != kBusy && hr != E_ABORT) {
                            // Advisory decode-once failed hard (not "another builder is active").
                            // Disable further decode-once retries for this image and fall back to ROI.
                            m_lodCacheFailCount.store(kMaxLODCacheRetries);
                            preferSingleDecode = false;
                        }
                        // CAS busy: another builder is active, keep waiting for cache.
                    }
                    
                    // [B3] Wait for LOD cache builder if SingleDecode is active, then retry slice.
                    // This applies to ALL formats using SingleDecode (including progressive JPEG).
                    bool expectSingleDecode = preferSingleDecode;
                    
                    if (expectSingleDecode) {
                        // [Fix16] Event-driven wait with cancellation checks.
                        std::unique_lock<std::mutex> waitLock(m_lodCacheMutex);
                        if (m_lodCacheBuilding.load()) {
                            // [UI Fix] Mark as STANDBY while waiting so HUD doesn't show 5 red threads
                            self.state = WorkerState::STANDBY;
                            while (m_lodCacheBuilding.load()) {
                                if (cancelPred()) {
                                    self.state = WorkerState::BUSY;
                                    hr = E_ABORT;
                                    goto tile_decode_done;
                                }
                                m_lodCacheCond.wait_for(waitLock, std::chrono::milliseconds(100));
                            }
                            self.state = WorkerState::BUSY;
                        }
                        if (cancelPred()) { hr = E_ABORT; goto tile_decode_done; }

                        // [Fix1] Reset timer — exclude wait from decode metrics
                        decodeStart = std::chrono::high_resolution_clock::now();

                        // Re-check cache after waiting (mutex is held by waitLock)
                        LODCache cacheSnap;
                        if (m_lodCache.pixels && m_lodCache.lod == job.tileCoord.lod
                            && m_lodCache.imageId == job.imageId) {
                            cacheSnap = m_lodCache;
                        }
                        waitLock.unlock();
                        if (cacheSnap.pixels) {
                            hr = SliceTileFromLODCache(cacheSnap, job, rawFrame, loaderName);
                            loaderName = L"LODCache Slice"; // [UI Fix] explicitly show cache slice
                            goto tile_decode_done;
                        }
                        
                        if (!isSingleDecodeMandatory && canFallbackToROI) {
                            // Decode-once failed; degrade to native ROI so image can still sharpen.
                            expectSingleDecode = false;
                        } else {
                            // Still no cache — fail this tile (will be retried later if fail count allows)
                            hr = E_FAIL;
                            loaderName = L"LOD Cache Miss";
                            goto tile_decode_done;
                        }
                    }
                    
                    // If we reach here, we are doing per-tile decode (JPEG only).
                    
                    // ============================================================
                    // Legacy Path: Per-tile TJ Region Decode (JPEG ONLY)
                    // + [NEW] Native Region Decoding for WEBP & JXL
                    // ============================================================

                   // [Fix] Calculate Scale from LOD (Precise)
                   // Edge tiles have clipped srcRect, so dst/src ratio is WRONG (causes upscaling).
                   // LOD implies power-of-2 scale: 0=1.0, 1=0.5, 2=0.25...
                   int lod = job.tileCoord.lod;
                   float scale = 1.0f / (float)(1 << lod);
                   
                   // [Timing Fix] Start timing ONLY for the actual I/O and Decode
                   decodeStart = std::chrono::high_resolution_clock::now();

                  // Diagnostic: Start Decode / Metrics
                  QuickView::RegionRect rect = { job.region.srcRect.x, job.region.srcRect.y, job.region.srcRect.w, job.region.srcRect.h };
                  int targetTileSize = 512; // [Fix] HARDCODED TILE_SIZE (matches TileManager.h)
                  
                  // [Native Region Processing Framework]
                  if (job.mmf && job.mmf->IsValid()) {
                      // Zero-Copy Direct Memory Parsing
                      if (titanFmt == QuickView::TitanFormat::JPEG) {
                          hr = CImageLoader::LoadTileFromMemory(
                              job.mmf->data(), job.mmf->size(), 
                              rect, scale, &rawFrame, &m_tileMemory, targetTileSize, targetTileSize
                          );
                          loaderName = SUCCEEDED(hr) ? L"TurboJPEG (MMF)" : L"MMF Failed -> Fallback";
                      } else if (titanFmt == QuickView::TitanFormat::WEBP) {
                          // [Native ROI] WebP Memory Decode
                          hr = m_loader->LoadWebPRegionToFrame(
                              job.path.c_str(), rect, scale, &rawFrame, &m_tileMemory, nullptr, cancelPred, targetTileSize, targetTileSize,
                              job.mmf->data(), job.mmf->size()
                          );
                          loaderName = SUCCEEDED(hr) ? L"WebP ROI (MMF)" : L"WebP Failed -> Fallback";
                      } else if (titanFmt == QuickView::TitanFormat::JXL) {
                          // [Native ROI] JXL Memory Decode (using underlying file mapped within loader for now)
                          hr = m_loader->LoadJxlRegionToFrame(
                              job.path.c_str(), rect, scale, &rawFrame, &m_tileMemory, nullptr, cancelPred, targetTileSize, targetTileSize,
                              job.mmf->data(), job.mmf->size()
                          );
                          loaderName = SUCCEEDED(hr) ? L"JXL ROI" : L"JXL Failed -> Fallback";
                      } else {
                          hr = E_FAIL; // Unknown format in native path
                      }
                      
                      // Fallback logic
                      if (FAILED(hr)) {
                          hr = m_loader->LoadRegionToFrame(job.path.c_str(), rect, scale, &rawFrame, &m_tileMemory, nullptr /*arena*/, &loaderName, cancelPred, targetTileSize, targetTileSize);
                      }
                  } else {
                      // Fallback: File IO Path (Slow)
                      // [Titan] Use Shareable Slab Allocator
                      hr = m_loader->LoadRegionToFrame(job.path.c_str(), rect, scale, &rawFrame, &m_tileMemory, nullptr /*arena*/, &loaderName,
                         cancelPred, targetTileSize, targetTileSize);
                  }
                  if (hr == E_NOTIMPL && !retriedAfterNotImpl &&
                      m_titanHasPluginTileRegion.load(std::memory_order_acquire)) {
                      // Dynamically downgrade when a file (e.g. single-frame HEIC) declines ROI tiling
                      m_titanHasPluginTileRegion.store(false, std::memory_order_release);
                      EnsureMasterWarmup(job.path, job.imageId, job.mmf, job.targetSlot, job.generationId);
                      retriedAfterNotImpl = true;
                      continue;
                  }
                  break;
                  }
             }
              }
tile_decode_done: ; // [P14] Jump target for fast path (skip legacy TJ decode)
          auto decodeEnd = std::chrono::high_resolution_clock::now();
          int decodeMs = (int)std::chrono::duration_cast<std::chrono::milliseconds>(decodeEnd - decodeStart).count();

          
          // [Dynamic Regulation] Feedback loop
          if (job.type == JobType::Tile) {
              UpdateConcurrency((int)decodeMs, decodeStart);
          }
          auto waitMs = std::chrono::duration_cast<std::chrono::milliseconds>(decodeStart - job.submitTime).count();
          int activeWorkers = m_busyCount.load();
          
          bool isCopyOnly = false;
          if (job.type == JobType::Tile) {
              isCopyOnly = IsCopyOnlyLoaderName(loaderName) && decodeMs <= 2;
          }
          self.isCopyOnly = isCopyOnly;

          QV_LOG("Worker_Result",
              TraceLoggingInt32(workerId, "WorkerId"),
              TraceLoggingBool(SUCCEEDED(hr), "Success"),
              TraceLoggingString(job.type == JobType::Tile ? "Tile" : "Std", "JobType"),
              TraceLoggingInt32((int)decodeMs, "DecodeMs"),
              TraceLoggingInt64((int64_t)waitMs, "WaitMs"),
              TraceLoggingInt32(activeWorkers, "Concurrency"),
              TraceLoggingString(isCopyOnly ? "COPY" : "DECODE", "Mode"),
              TraceLoggingUInt32((uint32_t)hr, "HR"));
          

        
        // [Fix] Post-decode cancellation logic:
        // If decode SUCCEEDED with valid data, we MUST deliver the result for Tile jobs.
        // Discarding a completed tile causes it to stay in "Loading" state forever (the missing tile bug).
        // Only abort if decode itself was cancelled (E_ABORT) or truly failed.
        if (hr == E_ABORT) {
            m_cancelCount++;
            // Reset tile state so it can be retried
            if (job.type == JobType::Tile) {
                if (auto tm = m_parent->GetTileManager()) {
                    auto key = QuickView::TileKey::From(job.tileCoord.col, job.tileCoord.row, job.tileCoord.lod);
                    tm->OnTileCancelled(key);
                }
            }
            return;
        }
        
        if (SUCCEEDED(hr) && rawFrame.IsValid()) {
            if (outLoaderName) *outLoaderName = loaderName; 
            meta.FormatDetails = rawFrame.formatDetails;
            // [Robust Metadata] Ensure key fields are present for UI/Titan trigger logic.
            if (meta.Width == 0 || meta.Height == 0) {
                meta.Width = (UINT)rawFrame.width;
                meta.Height = (UINT)rawFrame.height;
            }
            if (meta.Format.empty() && m_titanFormat.load() != QuickView::TitanFormat::Unknown) {
                meta.Format = QuickView::TitanFormatToString(m_titanFormat.load());
            }
            // Use actual decode-path loader tag (e.g. "libjxl (Fake Base)").
            if (!loaderName.empty()) {
                meta.LoaderName = loaderName;
            }
            
            // Generate Event
            EngineEvent evt;
            evt.filePath = job.path;
            evt.imageId = job.imageId;
            evt.targetSlot = job.targetSlot;
            evt.generationId = job.generationId;
            
            if (job.type == JobType::Tile) {
                evt.type = EventType::TileReady;
                evt.tileCoord = job.tileCoord; // Pass TileCoord
                
                // [Titan] Zero-Copy Move (Frame owns Slab memory via custom deleter)
                // We do NOT copy to heap.
                evt.rawFrame = std::shared_ptr<QuickView::RawImageFrame>(
                    new QuickView::RawImageFrame(std::move(rawFrame))
                ); 
            } else {
                // Standard job: honor late cancellation (base layer can be re-requested)
                if (cancelPred()) {
                    m_cancelCount++;
                    return;
                }
                
                evt.type = EventType::FullReady;
                evt.isScaled = !job.isFullDecode && !rawFrame.animator;

                // Preserve true source dimensions on cached frames so Titan revisits retain full metadata.
                if (meta.Width > 0 && rawFrame.srcWidth <= 0) {
                    rawFrame.srcWidth = static_cast<int>(meta.Width);
                }
                if (meta.Height > 0 && rawFrame.srcHeight <= 0) {
                    rawFrame.srcHeight = static_cast<int>(meta.Height);
                }

                // Promote decoded frame to standalone heap ownership (zero-copy when deleter is set).
                const uint64_t sourceSize = (meta.FileSize > 0) ? meta.FileSize : (job.mmf ? (uint64_t)job.mmf->size() : 0);
                rawFrame.sourceFileSize = sourceSize;
                if (rawFrame.IsSvg() || rawFrame.IsWebView()) {
                    rawFrame.sourceFormat = !meta.Format.empty() ? meta.Format : L"SVG";
                } else {
                    rawFrame.sourceFormat = !meta.Format.empty() ? meta.Format : rawFrame.sourceFormat;
                }
                const size_t bufferSize = (!rawFrame.IsSvg() && !rawFrame.IsWebView()) ? rawFrame.GetBufferSize() : 0;
                auto safeFrame = rawFrame.PromoteToStandalone();
                evt.rawFrame = safeFrame;

                QV_LOG("Worker_StdJobDone",
                    TraceLoggingInt32(safeFrame ? safeFrame->width : 0, "Width"),
                    TraceLoggingInt32(safeFrame ? safeFrame->height : 0, "Height"),
                    TraceLoggingInt32(safeFrame ? safeFrame->stride : 0, "Stride"),
                    TraceLoggingUInt64((uint64_t)bufferSize, "BufferSize"));
            }

            evt.metadata = std::move(meta);
            if (evt.rawFrame) {
                if (evt.metadata.iccProfileData.empty() && !evt.rawFrame->iccProfile.empty()) {
                    evt.metadata.iccProfileData.assign(evt.rawFrame->iccProfile.begin(), evt.rawFrame->iccProfile.end());
                    evt.metadata.HasEmbeddedColorProfile = true;
                }
                QuickView::MergeColorInfo(evt.metadata.colorInfo, evt.rawFrame->colorInfo);
                if (!evt.metadata.hdrMetadata.isValid && evt.rawFrame->hdrMetadata.isValid) {
                    evt.metadata.hdrMetadata = evt.rawFrame->hdrMetadata;
                }
                if (evt.rawFrame->pageCount <= 1 && evt.metadata.PageCount > 1) {
                    evt.rawFrame->pageCount = evt.metadata.PageCount;
                    evt.rawFrame->currentPage = evt.metadata.CurrentPage;
                    evt.rawFrame->isIcoOverview = evt.metadata.IsIcoOverview;
                } else if (evt.rawFrame->pageCount > 1 && evt.metadata.PageCount <= 1) {
                    evt.metadata.PageCount = evt.rawFrame->pageCount;
                    evt.metadata.CurrentPage = evt.rawFrame->currentPage;
                    evt.metadata.IsIcoOverview = evt.rawFrame->isIcoOverview;
                }
                if (evt.rawFrame->icoFrameSummary.empty() && !evt.metadata.IcoFrameSummary.empty()) {
                    evt.rawFrame->icoFrameSummary = evt.metadata.IcoFrameSummary;
                } else if (evt.metadata.IcoFrameSummary.empty() && !evt.rawFrame->icoFrameSummary.empty()) {
                    evt.metadata.IcoFrameSummary = evt.rawFrame->icoFrameSummary;
                }
                if (evt.rawFrame->supportsVectorRoi && !evt.metadata.SupportsVectorRoi) {
                    evt.metadata.SupportsVectorRoi = true;
                } else if (evt.metadata.SupportsVectorRoi && !evt.rawFrame->supportsVectorRoi) {
                    evt.rawFrame->supportsVectorRoi = true;
                }
                if (evt.metadata.DecoderPluginId.empty() && !evt.rawFrame->decoderPluginId.empty()) {
                    evt.metadata.DecoderPluginId = evt.rawFrame->decoderPluginId;
                } else if (evt.rawFrame->decoderPluginId.empty() && !evt.metadata.DecoderPluginId.empty()) {
                    evt.rawFrame->decoderPluginId = evt.metadata.DecoderPluginId;
                }
            }
            if (evt.metadata.ColorSpace.empty() && !evt.metadata.iccProfileData.empty()) {
                evt.metadata.ColorSpace = CImageLoader::ParseICCProfileName(evt.metadata.iccProfileData.data(), evt.metadata.iccProfileData.size());
            }
            
            QueueResult(std::move(evt));
        }
        else {
            // [Fix] Handle Failure - Reset Tile State!
            // If we don't do this, TileManager thinks it's still "Loading" forever.
            if (job.type == JobType::Tile) {
                if (auto tm = m_parent->GetTileManager()) {
                    auto key = QuickView::TileKey::From(job.tileCoord.col, job.tileCoord.row, job.tileCoord.lod);
                    tm->OnTileCancelled(key); // Reset to Empty -> Retry next frame
                    
                    QV_LOG("Tile_Failed",
                        TraceLoggingInt32(job.tileCoord.col, "Col"),
                        TraceLoggingInt32(job.tileCoord.row, "Row"),
                        TraceLoggingInt32(job.tileCoord.lod, "LOD"),
                        TraceLoggingUInt32((uint32_t)hr, "HR"));
                }
            } else {
                // [HEIC Fix] Explicitly notify Engine of Standard Load Failures
                // This allows ImageEngine to capture hr=0xC00D5212 and show the prompt.
                EngineEvent evt;
                evt.type = EventType::LoadError;
                evt.filePath = job.path;
                evt.imageId = job.imageId;
                evt.targetSlot = job.targetSlot;
                evt.generationId = job.generationId;
                evt.hr = hr;
                QueueResult(std::move(evt));
            }
        }
        
        // Debug Stats Update
        {
            std::lock_guard lock(m_poolMutex);
            m_workers[workerId].lastDecodeMs = decodeMs;
        }

    
    
    self.lastTotalMs = (int)std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::high_resolution_clock::now() - start).count();
    self.lastImageId = job.imageId; 
    self.isFullDecode = job.isFullDecode; // [UI Fix] Save decode type
    self.isTileDecode = (job.type == JobType::Tile); // [UI Fix] Save tile type
    if (job.type != JobType::Tile) self.isCopyOnly = false;
    
    // Update global for HUD
    m_lastDecodeTimeMs = (double)self.lastTotalMs;
    m_lastDecodeId = job.imageId;
}

// ============================================================================
// Result Queue
// ============================================================================

void HeavyLanePool::QueueResult(EngineEvent&& evt) {
    bool shouldNotify = false;
    {
        std::lock_guard lock(m_resultMutex);
        // [Fix11] Coalesce: Only notify main thread when queue transitions empty→non-empty.
        // PollState's while-loop drains all results, so one PostMessage suffices.
        shouldNotify = m_results.empty();
        m_results.push_back(std::move(evt));
    }
    
    // Notify main thread (only on first queued item)
    if (shouldNotify && m_parent) {
        m_parent->QueueEvent(EngineEvent{});  // Trigger WM_ENGINE_EVENT
    }
}

std::optional<EngineEvent> HeavyLanePool::TryPopResult() {
    std::lock_guard lock(m_resultMutex);
    if (m_results.empty()) return std::nullopt;
    
    auto evt = std::move(m_results.front());
    m_results.pop_front();
    return evt;
}

// ============================================================================
// Stats for Debug HUD
// ============================================================================

HeavyLanePool::PoolStats HeavyLanePool::GetStats() const {
    PoolStats stats = {};
    stats.totalWorkers = static_cast<int>(m_workers.size());
    stats.cancelCount = m_cancelCount.load();
    stats.lastDecodeTimeMs = m_lastDecodeTimeMs.load();
    stats.lastDecodeId = m_lastDecodeId.load();
    // [Fix] Only report as active if it's actually running and not finished
    stats.masterWarmupActive = m_masterWarmupRunning.load(std::memory_order_relaxed) && !m_masterWarmupReady.load(std::memory_order_relaxed);
    stats.activeTileJobs = m_activeTileJobs.load();
    
    for (const auto& w : m_workers) {
        auto state = w.state;
        if (state == WorkerState::BUSY) {
            stats.busyWorkers++;
            stats.activeWorkers++;
        } else if (state == WorkerState::STANDBY) {
            stats.standbyWorkers++;
            stats.activeWorkers++;
        }
    }
    
    std::lock_guard lock(m_poolMutex);
    stats.pendingJobs = static_cast<int>(m_pendingJobs.size());
    
    return stats;
}

void HeavyLanePool::GetWorkerSnapshots(WorkerSnapshot* outBuffer, int capacity, int* outCount, ImageID currentId) const {
    if (!outBuffer || !outCount) return;
    
    std::lock_guard lock(m_poolMutex);
    int count = 0;
    
    // Return max up to capacity
    for (const auto& w : m_workers) {
        if (count >= capacity) break;
        
        WorkerSnapshot& ws = outBuffer[count];
        ws.alive = (w.state != WorkerState::SLEEPING);
        // Only expose BUSY for current image to avoid cross-image UI flicker.
        ws.busy = (w.state == WorkerState::BUSY && w.currentId == currentId);
        
        // Time logic: [Phase 9] User wants static "last duration" only
        // [Phase 10] Clear if from previous image
        // [Dual Timing] Return both decode and total times
        if (w.lastImageId == currentId) {
             ws.lastDecodeMs = w.lastDecodeMs; 
             ws.lastTotalMs = w.lastTotalMs;
             // [Phase 11] Copy Loader Name
             wcsncpy_s(ws.loaderName, w.loaderName.c_str(), 63);
             ws.isFullDecode = w.isFullDecode; // Full vs scaled decode
             ws.isTileDecode = w.isTileDecode;
             ws.isCopyOnly = w.isCopyOnly;
        } else {
             ws.lastDecodeMs = 0; // Clear old times
             ws.lastTotalMs = 0;
             ws.loaderName[0] = 0; // Clear old name
             ws.isFullDecode = false;
             ws.isTileDecode = false;
             ws.isCopyOnly = false;
        }
        
        count++;
    }
    *outCount = count;
}

bool HeavyLanePool::IsIdle() const {
    std::lock_guard lock(m_poolMutex);
    // [Fix] Background warmup is only "busy" if it's running AND not yet ready.
    bool warmingUp = m_masterWarmupRunning.load(std::memory_order_relaxed) && !m_masterWarmupReady.load(std::memory_order_relaxed);
    return m_busyCount.load() == 0 && m_pendingJobs.empty() && !warmingUp;
}

// ============================================================================
// [Optimization] Full Image Cache Implementation
// ============================================================================

void HeavyLanePool::TriggerPrefetch(std::shared_ptr<QuickView::MappedFile> mmf) {
    if (!mmf || !mmf->IsValid()) return;
    
    // [Touch-Up] Async Prefetch
    // This brings the REST of the file into valid RAM
    QuickView::PostThreadPool([mmf]() {
         // Prefetch entire file? Or just likely next region?
         // For JPEG, data is sequential. Prefetch all.
         // Windows manages the specific pages.
         mmf->Prefetch(0, mmf->size());
    });
}

// ============================================================================
// Lifecycle Safety
// ============================================================================
void HeavyLanePool::WaitForTileJobs() {
    int active = m_activeTileJobs.load();
    if (active == 0) return;

    QV_LOG("Pool_Lifecycle", TraceLoggingString("WaitForTileJobs Start", "Action"));
    
    // Spin-wait with timeout (to prevent total freeze if bug)
    auto start = std::chrono::steady_clock::now();
    while (m_activeTileJobs.load() > 0) {
        std::this_thread::yield();
        
        auto now = std::chrono::steady_clock::now();
        if (std::chrono::duration_cast<std::chrono::milliseconds>(now - start).count() > 5000) {
            QV_LOG("Pool_Lifecycle", TraceLoggingString("WaitForTileJobs TIMEOUT", "Action"));
            break;
        }
    }
}

bool HeavyLanePool::ShouldWarmupMasterBacking() const {
    if (m_titanHasPluginTileRegion.load(std::memory_order_acquire)) {
        return false;
    }
    return QuickView::ShouldWarmupMasterBackingForTitan(
        m_titanSrcW,
        m_titanSrcH,
        m_titanFormat.load(std::memory_order_acquire),
        m_isProgressiveJPEG.load(std::memory_order_acquire));
}

void HeavyLanePool::StopMasterWarmupLocked() {
    TrashBag bag;
    if (m_masterWarmupThread.joinable()) {
        m_masterWarmupThread.request_stop();
        
        // [Fix Bug #85] NO SYNC JOIN HERE! 
        // Synchronous join() blocks the main dispatcher/UI thread during rapid scrolling.
        // Instead, we move the thread ownership into a TrashBag and let GC handle it.
        bag.warmupThread = std::move(m_masterWarmupThread);
    }
    m_masterWarmupRunning.store(false, std::memory_order_release);
    m_masterWarmupImageId.store(0, std::memory_order_release);
    m_masterWarmupReady.store(false, std::memory_order_release);
    m_lodCacheCond.notify_all(); // Wake any waiters so they can re-check

    // [Safety Fix] Move the backing store associated with this thread into the trash bag.
    // This ensures the MMF view remains mapped until the thread is joined in the GC thread.
    {
        std::lock_guard lock(m_masterBackingMutex);
        if (m_masterBacking.view) {
            bag.backing = std::move(m_masterBacking);
            m_masterBacking = {}; // Ensure m_masterBacking is clear
        }
    }
    if (bag.warmupThread.joinable() || bag.backing.view) {
        EnqueueTrash(std::move(bag));
    }
}

void HeavyLanePool::StopMasterWarmup() {
    std::lock_guard lock(m_masterWarmupMutex);
    StopMasterWarmupLocked();
}

void HeavyLanePool::EnsureMasterWarmup(const std::wstring& path, ImageID imageId, std::shared_ptr<QuickView::MappedFile> mmf, PaneSlot targetSlot, uint64_t generationId) {
    if (!ShouldWarmupMasterBacking()) return;
    if (!mmf || !mmf->IsValid()) return;

    // [Revision 2] Strictly reject warmup for non-active images (Prefetch safety)
    if (imageId != m_activeTitanImageId.load(std::memory_order_relaxed)) {
        return;
    }

    std::lock_guard lock(m_masterWarmupMutex);

    // Already warming up this image.
    if (m_masterWarmupThread.joinable() &&
        m_masterWarmupImageId.load(std::memory_order_acquire) == imageId) {
        return;
    }

    StopMasterWarmupLocked();
    m_masterWarmupImageId.store(imageId, std::memory_order_release);
    m_masterWarmupReady.store(false, std::memory_order_release);
    m_masterWarmupRunning.store(true, std::memory_order_release);
    const uint32_t warmupGen = m_generationID.load(std::memory_order_acquire);

    m_masterWarmupThread = std::jthread([this, path, imageId, mmf, warmupGen, targetSlot, generationId](std::stop_token st) {
        // Only publish completion/stop for the active warmup imageId under lock so stale
        // superseded threads in TrashBag cannot corrupt a newer image's state or miss wakeups.
        struct Finalizer {
            HeavyLanePool* pool;
            ImageID targetId;
            ~Finalizer() {
                {
                    std::lock_guard lock(pool->m_lodCacheMutex);
                    if (pool->m_masterWarmupImageId.load(std::memory_order_acquire) == targetId) {
                        pool->m_masterWarmupReady.store(true, std::memory_order_release);
                        pool->m_masterWarmupRunning.store(false, std::memory_order_release);
                    }
                }
                pool->m_lodCacheCond.notify_all();
            }
        } finalizer{ this, imageId };

        // [Refix Bug #85] IO Throttling
        // Warmup tasks (especially massive JXL decodes) MUST respect concurrency limits.
        // Without this, rapid scrolling launches N parallel decodes that swamp the system.
        ScopedIOSlot ioSlot(m_ioSemaphore, true /* shouldAcquire */);
        // Keep normal thread priority because Titan Base Layer synchronously awaits warmup completion.

        if (st.stop_requested()) return;
        if (m_generationID.load(std::memory_order_acquire) != warmupGen) return;

        // [POD Cancel] Build cancel predicate from stop_token
        QuickView::SimplePredicate cancelPred;
        cancelPred.ctx = const_cast<std::stop_token*>(&st);
        cancelPred.pfn = [](void* c) -> bool { return static_cast<std::stop_token*>(c)->stop_requested(); };

        // Skip when backing store already exists for this image.
        const uint8_t* existingView = nullptr;
        int bw = 0, bh = 0, bs = 0;
        std::unique_lock<std::mutex> masterLock;
        if (AcquireMasterBackingView(imageId, &existingView, &bw, &bh, &bs, masterLock)) {
            m_masterWarmupReady.store(true, std::memory_order_release);
            m_lodCacheCond.notify_all();
            return;
        }

        // [Direct-to-MMF] Step 1: Peek image dimensions from compressed data
        // We need width/height BEFORE allocating the MMF. Use fast header-only parse.
        int imgW = m_titanSrcW;
        int imgH = m_titanSrcH;
        int imgStride = imgW * 4; // BGRA packed

        if (imgW <= 0 || imgH <= 0) {
            QV_LOG("MMF_Warmup", TraceLoggingString("Aborted UnknownDimensions", "Action"));
            return;
        }

        // Generic capability check: formats without built-in DirectToMMF memory decode
        // (e.g. plugin-decoded raster containers) skip empty-MMF DirectToMMF probe and go
        // straight to LoadToFrame heap decode + MMF MasterBackingStore persist.
        HRESULT hr = E_FAIL;
        if (!QuickView::SupportsTitanMemoryDecode(m_titanFormat.load(std::memory_order_acquire))) {
            goto fallback_heap;
        }

        // [Direct-to-MMF] Step 2: Pre-create empty MMF file
        hr = BuildMasterBackingStoreEmpty(imgW, imgH, imgStride, imageId);
        if (FAILED(hr)) {
            QV_LOG("MMF_Warmup",
                TraceLoggingString("BuildEmpty Failed", "Action"),
                TraceLoggingUInt32((uint32_t)hr, "HR"));
            // Fallback to old heap-based path
            goto fallback_heap;
        }

        if (st.stop_requested() || m_generationID.load(std::memory_order_acquire) != warmupGen) return;

        // [Direct-to-MMF] Step 3: Decode directly into MMF view — ZERO heap allocation
        {
            uint8_t* mmfView = nullptr;
            size_t mmfSize = 0;
            {
                std::lock_guard lock(m_masterBackingMutex);
                mmfView = m_masterBacking.view;
                mmfSize = m_masterBacking.sizeBytes;
            }

            if (!mmfView || mmfSize == 0) goto fallback_heap;

            int decW = 0, decH = 0, decStride = 0;
            QuickView::PixelColorMetadata decodedColorMeta;

            hr = CImageLoader::FullDecodeToMMF(mmf->data(), mmf->size(), mmfView, mmfSize,
                                               &decW, &decH, &decStride, {},
                                               cancelPred, &decodedColorMeta);
            // [Fix] pass cancellation check to FullDecodeToMMF

            if (st.stop_requested() || m_generationID.load(std::memory_order_acquire) != warmupGen) return;

            if (SUCCEEDED(hr) && decW > 0 && decH > 0) {
                // Full decode complete — commit/update the real imageId
                // (may already be set by DC callback, but this ensures final state)
                {
                    std::lock_guard lock(m_masterBackingMutex);
                    m_masterBacking.imageId = imageId;
                    m_masterBacking.width = decW;
                    m_masterBacking.height = decH;
                    m_masterBacking.stride = decStride;
                    m_masterBacking.colorMeta = std::move(decodedColorMeta);
                }

                // No memcpy, no FlushViewOfFile needed — VMM handles it
                std::lock_guard lock(m_lodCacheMutex);
                m_masterLOD0Cache = {};

                QV_LOG("MMF_Warmup",
                    TraceLoggingString("DirectToMMF Ready", "Action"),
                    TraceLoggingInt32(decW, "Width"),
                    TraceLoggingInt32(decH, "Height"));

                m_masterWarmupReady.store(true, std::memory_order_release);
                m_lodCacheCond.notify_all();
                return;
            }
        }

    fallback_heap:
        // Fallback: old heap-based FullDecodeFromMemory + BuildMasterBackingStore (memcpy)
        {
            QV_LOG("MMF_Warmup", TraceLoggingString("DirectToMMF Failed HeapFallback", "Action"));
            ResetMasterBackingStore(); // Clean up any partial empty MMF

            QuickView::RawImageFrame fullFrame;
            {
                auto* ctx = new(std::nothrow) AuxLayerReadyCtx{ this, path, imageId, targetSlot, generationId };
                if (ctx) {
                    fullFrame.onAuxLayerReady.ctx = ctx;
                    fullFrame.onAuxLayerReady.pfn = [](void* c, std::unique_ptr<QuickView::AuxLayer> aux, QuickView::GpuBlendOp op, QuickView::GpuShaderPayload payload) {
                        auto* lctx = static_cast<AuxLayerReadyCtx*>(c);
                        EngineEvent ev;
                        ev.type = EventType::AuxLayerReady;
                        ev.filePath = lctx->path;
                        ev.imageId = lctx->id;
                        ev.targetSlot = lctx->targetSlot;
                        ev.generationId = lctx->generationId;
                        ev.auxLayer = std::move(aux);
                        ev.blendOp = op;
                        ev.shaderPayload = payload;
                        lctx->pool->QueueResult(std::move(ev));
                    };
                    fullFrame.onAuxLayerReady.ctxDeleter = [](void* c) { delete static_cast<AuxLayerReadyCtx*>(c); };
                }
            }

            hr = CImageLoader::FullDecodeFromMemory(mmf->data(), mmf->size(), &fullFrame,
                                                    cancelPred);
            if ((FAILED(hr) || !fullFrame.IsValid()) && !st.stop_requested()) {
                struct WarmupCancelCtx { std::stop_token* st; std::atomic<uint32_t>* genId; uint32_t gen; };
                WarmupCancelCtx wcc = { const_cast<std::stop_token*>(&st), &m_generationID, warmupGen };
                QuickView::SimplePredicate warmupCancel;
                warmupCancel.ctx = &wcc;
                warmupCancel.pfn = [](void* c) -> bool {
                    auto* wc = static_cast<WarmupCancelCtx*>(c);
                    return wc->st->stop_requested() || wc->genId->load(std::memory_order_acquire) != wc->gen;
                };
                hr = m_loader->LoadToFrame(path.c_str(), &fullFrame, nullptr, 0, 0, nullptr, warmupCancel, nullptr, true, false, m_targetHdrHeadroomStops.load(std::memory_order_relaxed));
            }

            if (st.stop_requested()) return;
            if (m_generationID.load(std::memory_order_acquire) != warmupGen) return;
            if (FAILED(hr) || !fullFrame.IsValid()) {
                QV_LOG("MMF_Warmup",
                    TraceLoggingString("HeapFallback Failed", "Action"),
                    TraceLoggingUInt32((uint32_t)hr, "HR"));
                return;
            }
            if (fullFrame.format != QuickView::PixelFormat::BGRA8888 &&
                fullFrame.format != QuickView::PixelFormat::BGRX8888) {
                QV_LOG("MMF_Warmup",
                    TraceLoggingString("HeapFallback Non4BppSkipped", "Action"));
                return;
            }

            const QuickView::PixelColorMetadata colorMeta = QuickView::ExtractColorMetadata(fullFrame);
            hr = BuildMasterBackingStore(fullFrame.pixels, fullFrame.width, fullFrame.height, fullFrame.stride, imageId, &colorMeta);
            if (SUCCEEDED(hr)) {
                std::lock_guard lock(m_lodCacheMutex);
                m_masterLOD0Cache = {};

                QV_LOG("MMF_Warmup",
                    TraceLoggingString("HeapFallback Ready", "Action"),
                    TraceLoggingInt32(fullFrame.width, "Width"),
                    TraceLoggingInt32(fullFrame.height, "Height"));

                m_masterWarmupReady.store(true, std::memory_order_release);
                m_lodCacheCond.notify_all();
            } else {
                QV_LOG("MMF_Warmup",
                    TraceLoggingString("MMF Build Failed", "Action"),
                    TraceLoggingUInt32((uint32_t)hr, "HR"));
            }
        }
    });
}

// ============================================================================
// [Phase 5] Async Garbage Collector
// ============================================================================

void HeavyLanePool::GCThreadFunc(std::stop_token st) {
    // [Phase 5] Set low priority so GC never starves decode threads
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    QV_LOG("GC_Lifecycle", TraceLoggingString("Started BelowNormal", "Action"));
    
    std::vector<TrashBag> localBatch; // Double-buffer: swap under lock, destroy outside lock
    
    while (!st.stop_requested()) {
        // Wait for trash
        {
            std::unique_lock lock(m_gcMutex);
            m_gcCv.wait(lock, [&] { return st.stop_requested() || !m_gcQueue.empty(); });
            if (st.stop_requested() && m_gcQueue.empty()) break;
            
            // [Critical] Swap-based double buffering: hold lock for nanoseconds only
            localBatch.swap(m_gcQueue);
        }
        // Lock released. Now destroy heavy resources without blocking EnqueueTrash.
        
        if (!localBatch.empty()) {
            auto t0 = std::chrono::high_resolution_clock::now();
            int count = (int)localBatch.size();
            
            // [Fix] Safely join all threads outside of any locks before manipulating the pool
            for (auto& bag : localBatch) {
                bag.warmupThread = {};
            }
            // [MMF Pool] Recovery logic: Relinquish pooled stores instead of deleting them
            for (auto& bag : localBatch) {
                if (bag.backing.isPooled) {
                    RelinquishToPool(std::move(bag.backing));
                }
            }

            // Destruction happens here: Remaining MasterBackingStore RAII handles UnmapViewOfFile,
            // CloseHandle, DeleteFileW. LODCache shared_ptr releases pixel buffers.
            localBatch.clear();
            
            auto t1 = std::chrono::high_resolution_clock::now();
            int ms = (int)std::chrono::duration_cast<std::chrono::milliseconds>(t1 - t0).count();
            
            
            QV_LOG("GC_Collect",
                TraceLoggingInt32(count, "BagCount"),
                TraceLoggingInt32(ms, "DurationMs"));
        }
    }
    
    QV_LOG("GC_Lifecycle", TraceLoggingString("Exiting", "Action"));
}

void HeavyLanePool::EnqueueTrash(TrashBag&& bag) {
    size_t pendingCount = 0;
    {
        std::lock_guard lock(m_gcMutex);
        m_gcQueue.push_back(std::move(bag));
        pendingCount = m_gcQueue.size();
    }
    m_gcCv.notify_one();

    // [Fix Bug #85] Proactive Resource Recovery
    // If trash is accumulating faster than the BELOW_NORMAL GC thread can handle (e.g. rapid scrolling),
    // we MUST force a partial cleanup in the current thread to prevent MMF handle exhaustion.
    // [Optimization] Also trigger if physical memory is extremely low.
    bool pressure = false;
    MEMORYSTATUSEX ms{}; ms.dwLength = sizeof(ms);
    if (GlobalMemoryStatusEx(&ms)) {
        if (ms.ullAvailPhys < ms.ullTotalPhys / 10) pressure = true; // < 10% RAM left
    }

    if (pendingCount > 8 || (pressure && pendingCount > 0)) {
        std::vector<TrashBag> localBatch;
        {
            std::lock_guard lock(m_gcMutex);
            // [Safety Rule] Only synchronously reclaim pure-memory bags without active threads.
            // NEVER call join() on warmupThread from the caller/UI thread (causes 30s-1min UI freeze).
            auto it = m_gcQueue.begin();
            while (it != m_gcQueue.end()) {
                if (!it->warmupThread.joinable()) {
                    localBatch.push_back(std::move(*it));
                    it = m_gcQueue.erase(it);
                } else {
                    ++it;
                }
            }
        }
        if (!localBatch.empty()) {
            QV_LOG("GC_Lifecycle", TraceLoggingString("PureMemory SyncRecovery", "Action"));
            for (auto& bag : localBatch) {
                if (bag.backing.isPooled) {
                    RelinquishToPool(std::move(bag.backing));
                }
            }
            localBatch.clear(); // Pure memory deallocation (zero stall)
        }
    }
}

void HeavyLanePool::ResetMasterBackingStore() {
    std::lock_guard lock(m_masterBackingMutex);
    // Must cover anonymous sections (hFile == INVALID_HANDLE_VALUE) as well as file-backed.
    if (m_masterBacking.hasResources()) {
        // RelinquishToPool returns to reserve when eligible; otherwise RAII destroys.
        RelinquishToPool(std::move(m_masterBacking));
    }
}

void HeavyLanePool::RelinquishToPool(MasterBackingStore store) {
    // Ownership token is the section (hMap), not the file handle — anonymous fallback has no file.
    if (!store.isPooled || !store.hMap) {
        return; // RAII destroys non-pooled / empty stores
    }

    // [Safety] DO NOT UnmapViewOfFile here.
    // m_masterWarmupThread (libjxl runner) might still be writing to this view
    // even after we've signaled it to stop. Unmapping would cause a crash (0xc0000005).
    // Keeping it mapped is safe and makes reuse faster (no remapping on hit).

    std::lock_guard lock(m_mmfPoolMutex);
    if (m_reservePool.size() < kMasterPoolCapacity) {
        m_reservePool.push_back(std::move(store));
        QV_LOG("MMFPool_Route", TraceLoggingString("ReturnedToReserve", "Action"));
    } else {
        QV_LOG("MMFPool_Route", TraceLoggingString("ReserveFullDestroying", "Action"));
    }
}

// The fast path prefers aligned physical RAM when free memory has >= 3x headroom,
// eliminating sparse temp file NTFS allocation and hot-switch delete IO contention.
static bool ShouldUseHeapBacking(size_t allocationSize) {
    constexpr size_t kHeapFastPathLimit = QuickView::kDefaultMasterWarmupLimit;
    if (allocationSize == 0 || allocationSize > kHeapFastPathLimit) return false;

    MEMORYSTATUSEX ms{};
    ms.dwLength = sizeof(ms);
    if (!GlobalMemoryStatusEx(&ms)) return false;

    // Keep a 3x headroom for decode scratch, tile buffers, and concurrent UI.
    return allocationSize <= static_cast<size_t>(ms.ullAvailPhys / 3);
}

// Create a PAGE_READWRITE section for master BGRA pixels.
// Priority 1: Sparse temp-file MMF (no full commit charge; works with pagefile disabled).
// Priority 2: Anonymous pagefile-backed section (last resort when temp volume fails).
// On success: outMap always set; outFile may be INVALID_HANDLE_VALUE for anonymous.
// DELETE_ON_CLOSE owns temp-file lifetime — outTempPath is left empty.
static HRESULT CreateBackingStoreMapping(size_t allocationSize, const wchar_t* prefix,
                                         HANDLE& outFile, HANDLE& outMap) {
    outFile = INVALID_HANDLE_VALUE;
    outMap = nullptr;
    if (allocationSize == 0) return E_INVALIDARG;

    wchar_t tempDir[MAX_PATH] = {};
    const DWORD tempLen = GetTempPathW(MAX_PATH, tempDir);
    if (tempLen > 0 && tempLen < MAX_PATH) {
        ULARGE_INTEGER available{};
        constexpr ULONGLONG kFileSafetyReserve = 256ULL * 1024 * 1024;
        const bool hasFreeSpace = GetDiskFreeSpaceExW(tempDir, &available, nullptr, nullptr)
            && available.QuadPart >= allocationSize
            && (available.QuadPart - allocationSize) >= kFileSafetyReserve;

        if (hasFreeSpace) {
            wchar_t tempPath[MAX_PATH] = {};
            GUID guid{};
            if (FAILED(CoCreateGuid(&guid))) {
                guid.Data1 = static_cast<unsigned long>(GetTickCount64() ^ GetCurrentProcessId());
                guid.Data2 = static_cast<unsigned short>(GetCurrentThreadId());
                LARGE_INTEGER qpc{};
                QueryPerformanceCounter(&qpc);
                guid.Data3 = static_cast<unsigned short>(qpc.QuadPart);
            }
            _snwprintf_s(tempPath, _countof(tempPath), _TRUNCATE, L"%sQuickView_%s_%lu_%08lX%04X%04X.bgra",
                tempDir, prefix, GetCurrentProcessId(), guid.Data1, guid.Data2, guid.Data3);

            const DWORD flags = FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_RANDOM_ACCESS | FILE_FLAG_DELETE_ON_CLOSE;
            HANDLE hFile = CreateFileW(tempPath, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ,
                                       nullptr, CREATE_ALWAYS, flags, nullptr);
            if (hFile != INVALID_HANDLE_VALUE) {
                DWORD dwTemp = 0;
                if (!DeviceIoControl(hFile, FSCTL_SET_SPARSE, nullptr, 0, nullptr, 0, &dwTemp, nullptr)) {
                    QV_LOG("MMFPool_Route", TraceLoggingString("FSCTL_SET_SPARSE Failed", "Action"),
                        TraceLoggingUInt32(GetLastError(), "Win32Error"));
                }

                LARGE_INTEGER liSize{};
                liSize.QuadPart = static_cast<LONGLONG>(allocationSize);
                if (SetFilePointerEx(hFile, liSize, nullptr, FILE_BEGIN) && SetEndOfFile(hFile)) {
                    HANDLE hMap = CreateFileMappingW(hFile, nullptr, PAGE_READWRITE, 0, 0, nullptr);
                    if (hMap) {
                        outFile = hFile;
                        outMap = hMap;
                        return S_OK;
                    }
                }
                CloseHandle(hFile);
            }
        } else {
            QV_LOG("MMFPool_Route", TraceLoggingString("TempVolumeInsufficient", "Action"),
                TraceLoggingUInt64(allocationSize / (1024 * 1024), "RequiredMB"),
                TraceLoggingUInt64(available.QuadPart / (1024 * 1024), "AvailableMB"));
        }
    }

    // Fallback: full allocationSize is charged against the process commit limit.
    const DWORD sizeHigh = static_cast<DWORD>(allocationSize >> 32);
    const DWORD sizeLow = static_cast<DWORD>(allocationSize & 0xFFFFFFFFu);
    HANDLE hMapAnon = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE,
                                         sizeHigh, sizeLow, nullptr);
    if (hMapAnon) {
        outFile = INVALID_HANDLE_VALUE;
        outMap = hMapAnon;
        QV_LOG("MMFPool_Route", TraceLoggingString("AnonymousSectionFallback", "Action"),
            TraceLoggingUInt64(allocationSize / (1024 * 1024), "SizeMB"));
        return S_OK;
    }

    return HRESULT_FROM_WIN32(GetLastError());
}

static void CloseMappingHandles(HANDLE hFile, HANDLE hMap) {
    if (hMap) CloseHandle(hMap);
    if (hFile != INVALID_HANDLE_VALUE) CloseHandle(hFile);
}

HRESULT HeavyLanePool::BuildMasterBackingStore(const uint8_t* pixels, int width, int height, int stride, ImageID imageId,
                                              const QuickView::PixelColorMetadata* colorMeta) {
    if (!pixels || width <= 0 || height <= 0 || stride <= 0) return E_INVALIDARG;

    size_t totalBytes = (size_t)stride * (size_t)height;
    if (totalBytes == 0) return E_FAIL;

    ResetMasterBackingStore();

    if (ShouldUseHeapBacking(totalBytes)) {
        void* heap = _aligned_malloc(totalBytes, 64);
        if (!heap) return E_OUTOFMEMORY;
        memcpy(heap, pixels, totalBytes);

        MasterBackingStore store;
        store.heapBuffer = heap;
        store.view = static_cast<uint8_t*>(heap);
        store.sizeBytes = totalBytes;
        store.width = width;
        store.height = height;
        store.stride = stride;
        store.imageId = imageId;
        if (colorMeta) store.colorMeta = *colorMeta;
        {
            std::lock_guard lock(m_masterBackingMutex);
            m_masterBacking = std::move(store);
        }
        QV_LOG("MasterBacking_Route", TraceLoggingString("Heap", "Action"),
            TraceLoggingUInt64(totalBytes / (1024 * 1024), "SizeMB"));
        return S_OK;
    }

    HANDLE hFile = INVALID_HANDLE_VALUE;
    HANDLE hMap = nullptr;
    HRESULT hrMap = CreateBackingStoreMapping(totalBytes, L"master", hFile, hMap);
    if (FAILED(hrMap)) return hrMap;

    uint8_t* view = static_cast<uint8_t*>(MapViewOfFile(hMap, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, totalBytes));
    if (!view) {
        HRESULT hr = HRESULT_FROM_WIN32(GetLastError());
        CloseMappingHandles(hFile, hMap);
        return hr;
    }

    for (int y = 0; y < height; ++y) {
        const uint8_t* srcRow = pixels + (size_t)y * (size_t)stride;
        uint8_t* dstRow = view + (size_t)y * (size_t)stride;
        memcpy(dstRow, srcRow, (size_t)stride);
    }

    MasterBackingStore store;
    store.hFile = hFile;
    store.hMap = hMap;
    store.view = view;
    store.sizeBytes = totalBytes;
    store.width = width;
    store.height = height;
    store.stride = stride;
    store.imageId = imageId;
    store.isPooled = false;
    if (colorMeta) store.colorMeta = *colorMeta;

    {
        std::lock_guard lock(m_masterBackingMutex);
        m_masterBacking = std::move(store); // move-assign releases any prior resources
    }

    return S_OK;
}

bool HeavyLanePool::AcquireMasterBackingView(ImageID imageId, const uint8_t** outPixels, int* outW, int* outH, int* outStride,
                                               std::unique_lock<std::mutex>& outLock,
                                               QuickView::PixelColorMetadata* outColorMeta) {
    if (!outPixels || !outW || !outH || !outStride) return false;

    std::unique_lock lock(m_masterBackingMutex);
    if (!m_masterBacking.view || m_masterBacking.imageId != imageId) return false;

    *outPixels = m_masterBacking.view;
    *outW = m_masterBacking.width;
    *outH = m_masterBacking.height;
    *outStride = m_masterBacking.stride;
    if (outColorMeta) {
        *outColorMeta = m_masterBacking.colorMeta;
    }
    outLock = std::move(lock); // Transfer lock ownership to caller
    return true;
}

bool HeavyLanePool::HasMasterBackingForImage(ImageID imageId) const {
    if (imageId == 0) return false;
    std::lock_guard lock(m_masterBackingMutex);
    return m_masterBacking.view != nullptr && m_masterBacking.imageId == imageId;
}

// [Direct-to-MMF] Create an empty MMF backing store of the right size.
// After this call, m_masterBacking.view is a writable pointer that decoders
// (libjxl, Wuffs) can write into directly. No pixel data is copied.
// Windows VMM handles page faults → disk-backed paging automatically.
HRESULT HeavyLanePool::BuildMasterBackingStoreEmpty(int width, int height, int stride, [[maybe_unused]] ImageID imageId) {
    if (width <= 0 || height <= 0 || stride <= 0) return E_INVALIDARG;

    // Return previous buffer to pool FIRST so Step 0 can reclaim it immediately.
    ResetMasterBackingStore();

    size_t requiredBytes = (size_t)stride * (size_t)height;
    if (requiredBytes == 0) return E_FAIL;

    if (ShouldUseHeapBacking(requiredBytes)) {
        void* heap = _aligned_malloc(requiredBytes, 64);
        if (!heap) return E_OUTOFMEMORY;

        MasterBackingStore store;
        store.heapBuffer = heap;
        store.view = static_cast<uint8_t*>(heap);
        store.sizeBytes = requiredBytes;
        store.width = width;
        store.height = height;
        store.stride = stride;
        store.imageId = 0; // Sentinel: decoder has not completed.
        store.colorMeta.Clear();
        {
            std::lock_guard lock(m_masterBackingMutex);
            m_masterBacking = std::move(store);
        }
        QV_LOG("MasterBacking_Route", TraceLoggingString("Heap", "Action"),
            TraceLoggingUInt64(requiredBytes / (1024 * 1024), "SizeMB"));
        return S_OK;
    }

    // Reuse only medium-size file mappings. Large images are always exact-size
    // allocations, never oversized pool slots.
    const bool usePool = (requiredBytes > kTitanPromotionThreshold)
                      && (requiredBytes <= kMasterBackingPoolLimit);

    if (usePool) {
        MasterBackingStore candidate;
        {
            std::lock_guard lock(m_mmfPoolMutex);
            auto best = m_reservePool.end();
            for (auto it = m_reservePool.begin(); it != m_reservePool.end(); ++it) {
                if (it->hMap && it->sizeBytes >= requiredBytes
                    && (best == m_reservePool.end() || it->sizeBytes < best->sizeBytes)) {
                    best = it;
                }
            }
            if (best != m_reservePool.end()) {
                candidate = std::move(*best);
                m_reservePool.erase(best);
            }
        }

        if (candidate.hMap && candidate.sizeBytes >= requiredBytes) {
            candidate.width = width;
            candidate.height = height;
            candidate.stride = stride;
            candidate.imageId = 0; // Sentinel: NOT ready for reading
            candidate.isPooled = true;
            candidate.colorMeta.Clear();

            // Keep full-capacity mapping when present (fastest reuse path).
            if (!candidate.view) {
                candidate.view = static_cast<uint8_t*>(MapViewOfFile(
                    candidate.hMap, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, candidate.sizeBytes));
            }

            if (candidate.view) {
                // [Fix] Zero the active portion of the recycled MMF to prevent dirty alpha/stride pixels.
                // Since this physical memory was already faulted in by the previous image, ZeroMemory is very fast.
                ZeroMemory(candidate.view, requiredBytes);

                {
                    std::lock_guard lock(m_masterBackingMutex);
                    m_masterBacking = std::move(candidate);
                }

                QV_LOG("MMFPool_Reuse",
                    TraceLoggingString("BlackboardSuccess", "Action"),
                    TraceLoggingUInt64(requiredBytes / (1024 * 1024), "SizeMB"));
                return S_OK;
            }
            // Map failed: destroy candidate (do not re-pool a broken store).
            candidate.isPooled = false;
        }
    }

    const size_t allocationSize = requiredBytes;
    const size_t mapSize = allocationSize;

    HANDLE hFile = INVALID_HANDLE_VALUE;
    HANDLE hMap = nullptr;
    HRESULT hrMap = CreateBackingStoreMapping(allocationSize, L"TitanPool", hFile, hMap);
    if (FAILED(hrMap)) return hrMap;

    uint8_t* view = static_cast<uint8_t*>(MapViewOfFile(hMap, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, mapSize));
    if (!view) {
        HRESULT hr = HRESULT_FROM_WIN32(GetLastError());
        CloseMappingHandles(hFile, hMap);
        return hr;
    }
    MasterBackingStore store;
    store.hFile = hFile;
    store.hMap = hMap;
    store.view = view;
    store.sizeBytes = allocationSize;
    store.width = width;
    store.height = height;
    store.stride = stride;
    store.imageId = 0; // Sentinel
    store.isPooled = usePool;

    {
        std::lock_guard lock(m_masterBackingMutex);
        m_masterBacking = std::move(store);
    }

    QV_LOG("MMFPool_Create",
        TraceLoggingBool(usePool, "IsPooled"),
        TraceLoggingUInt64(allocationSize / (1024 * 1024), "CapacityMB"),
        TraceLoggingInt32(width, "Width"),
        TraceLoggingInt32(height, "Height"));
    return S_OK;
}


// ============================================================================
// [P14] Single-Decode-Then-Slice: Helper Functions
// ============================================================================

bool HeavyLanePool::ShouldUseSingleDecode(int lod) const {
    if (m_titanSrcW <= 0 || m_titanSrcH <= 0) return false;
    
    int scaleFactor = 1 << lod;
    int outW = (m_titanSrcW + scaleFactor - 1) / scaleFactor;
    int outH = (m_titanSrcH + scaleFactor - 1) / scaleFactor;
    size_t outputBytes = (size_t)outW * outH * 4; // BGRA output buffer
    
    // [P15] Format-aware decoder overhead estimation
    size_t decoderOverhead = 0;
    const auto singleFmt = m_titanFormat.load();
    if (singleFmt == QuickView::TitanFormat::JPEG) {
        // Progressive JPEG: TJ coefficient buffer ~srcPixels * 6
        // Baseline JPEG: ~200 MB working memory
        decoderOverhead = m_isProgressiveJPEG.load(std::memory_order_acquire)
            ? ((size_t)m_titanSrcW * m_titanSrcH * 6)
            : ((size_t)m_titanSrcW * 96 + 200 * 1024 * 1024);
    } else if (singleFmt == QuickView::TitanFormat::PNG) {
        // Wuffs PNG: streaming decode — scanline filter buffer ~width*64
        // The BGRA output buffer IS the decode target, no separate full-res copy needed.
        decoderOverhead = (size_t)m_titanSrcW * 64;
    } else if (singleFmt == QuickView::TitanFormat::JXL) {
        // libjxl: group-based decode — ~2 bytes/pixel scratch (group buffers + color transform)
        // The output buffer is separate, so peak = output + scratch
        decoderOverhead = (size_t)m_titanSrcW * m_titanSrcH * 2;
    } else {
        // Conservative default: 2 bytes/pixel scratch
        decoderOverhead = (size_t)m_titanSrcW * m_titanSrcH * 2;
    }
    
    // For non-JPEG formats at LOD>0, we decode at full resolution first
    // then software-downscale, so peak = full-res BGRA + decoder overhead
    size_t fullResBytes = (singleFmt != QuickView::TitanFormat::JPEG && lod > 0)
        ? (size_t)m_titanSrcW * m_titanSrcH * 4  // full-res decode buffer
        : outputBytes;                             // JPEG scales during decode
    
    size_t peakBytes = fullResBytes + decoderOverhead;
    
    MEMORYSTATUSEX ms{}; ms.dwLength = sizeof(ms);
    GlobalMemoryStatusEx(&ms);
    size_t available = ms.ullAvailPhys;
    
    // Peak memory must be < 50% of available RAM
    bool fits = peakBytes < (available / 2);
    
    // [Fix: PNG/StrategyB OOM] For formats that do NOT have native region decoding (like PNG), 
    // falling back to per-tile decoding means running StrategyB concurrently.
    // StrategyB will allocate the ENTIRE fullFrame for EVERY tile thread, virtually guaranteeing an OOM crash!
    // Therefore, for these formats, we MUST force Single Decode and Cache, regardless of RAM limits,
    // so it at least only decodes once and relies on OS pagefile if it exceeds Physical RAM.
    if (singleFmt == QuickView::TitanFormat::PNG || singleFmt == QuickView::TitanFormat::BMP || singleFmt == QuickView::TitanFormat::TGA || singleFmt == QuickView::TitanFormat::GIF) {
        fits = true;
    }
    
    // [Fix2] Rate-limit log: once per LOD per 2s — shared across all workers
    static std::atomic<int> lastLoggedLOD{-1};
    static std::atomic<uint64_t> lastLogTime{0};
    uint64_t nowMs = GetTickCount64();
    if (lod != lastLoggedLOD.load(std::memory_order_relaxed) || (nowMs - lastLogTime.load(std::memory_order_relaxed)) > 2000) {
        // CAS to avoid multiple threads logging simultaneously
        int expected = lastLoggedLOD.load(std::memory_order_relaxed);
        if (lod != expected || lastLoggedLOD.compare_exchange_strong(expected, lod)) {
            lastLogTime.store(nowMs, std::memory_order_relaxed);
            lastLoggedLOD.store(lod, std::memory_order_relaxed);
            QV_LOG("P14_MemoryCheck",
                TraceLoggingInt32(lod, "LOD"),
                TraceLoggingBool(fits, "Fits"),
                TraceLoggingUInt64(peakBytes / (1024*1024), "PeakMB"),
                TraceLoggingUInt64((size_t)(available / (1024*1024)), "AvailMB"));
        }
    }
    
    return fits;
}

bool HeavyLanePool::ShouldUseSingleDecodeForWebP(int lod) const {
    // Keep ROI for higher LODs (already fast); optimize the expensive LOD0 path.
    if (m_titanFormat.load() != QuickView::TitanFormat::WEBP) return false;
    if (lod != 0) return false;
    if (m_titanSrcW <= 0 || m_titanSrcH <= 0) return false;

    double requiredRamMB = ((double)m_titanSrcW * (double)m_titanSrcH * 4.0) / (1024.0 * 1024.0);

    MEMORYSTATUSEX ms{}; ms.dwLength = sizeof(ms);
    if (!GlobalMemoryStatusEx(&ms)) return false;
    double availableRamMB = (double)ms.ullAvailPhys / (1024.0 * 1024.0);

    // User policy: single decode only if full RGBA buffer is below 40% of currently available RAM.
    bool canSingleDecode = (requiredRamMB < availableRamMB * 0.40);

    // Rate-limited diagnostics.
    static std::atomic<uint64_t> s_lastLogMs{ 0 };
    uint64_t nowMs = GetTickCount64();
    uint64_t prev = s_lastLogMs.load(std::memory_order_relaxed);
    if (nowMs - prev > 1000 &&
        s_lastLogMs.compare_exchange_strong(prev, nowMs, std::memory_order_relaxed)) {
        QV_LOG("WebP_SingleDecodeGuard",
            TraceLoggingInt32(lod, "LOD"),
            TraceLoggingFloat64(requiredRamMB, "RequiredMB"),
            TraceLoggingFloat64(availableRamMB, "AvailableMB"),
            TraceLoggingBool(canSingleDecode, "CanSingleDecode"));
    }

    return canSingleDecode;
}



HRESULT HeavyLanePool::LaunchDecodeWorker(
    Worker& worker,
    const JobInfo& job,
    int targetW,
    int targetH,
    RawImageFrame& outFrame,
    CImageLoader::ImageMetadata& outMeta,
    CImageLoader::CancelPredicate checkCancel,
    bool fullDecode,
    bool noFakeBase) {

    using QuickView::ToolProcess::ComputeDecodeMapLayout;
    using QuickView::ToolProcess::DecodeResultHeader;

    if (job.path.empty()) return E_INVALIDARG;
    if (targetW <= 0 || targetH <= 0) return E_INVALIDARG;
    if (checkCancel && checkCancel()) return E_ABORT;

    // Decode output may be BGRA8 (4 bpp), RGBA16/FP16 (8 bpp), or FP32 (16 bpp) HDR frames;
    // SEC_RESERVE only reserves VA space and commits only actual payloadBytes pages.
    const uint64_t reserveBpp = 16ull;
    const uint64_t payloadBytes64 = static_cast<uint64_t>(targetW) * static_cast<uint64_t>(targetH) * reserveBpp;
    if (payloadBytes64 == 0) return E_FAIL;

    const auto layout = ComputeDecodeMapLayout(payloadBytes64);
    if (layout.totalMapBytes == 0 ||
        layout.totalMapBytes > static_cast<uint64_t>((std::numeric_limits<SIZE_T>::max)())) {
        return E_OUTOFMEMORY;
    }

    static std::atomic<uint64_t> s_workerSeq{ 0 };
    const uint64_t seq = s_workerSeq.fetch_add(1, std::memory_order_relaxed) + 1;

    wchar_t mapName[128];
    swprintf_s(mapName, L"Local\\QuickView_DW_%lu_%llu",
               GetCurrentProcessId(),
               static_cast<unsigned long long>(seq));

    const DWORD mapSizeHigh = static_cast<DWORD>(layout.totalMapBytes >> 32);
    const DWORD mapSizeLow  = static_cast<DWORD>(layout.totalMapBytes & 0xFFFFFFFFull);

    HANDLE hMap = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE | SEC_RESERVE,
                                     mapSizeHigh, mapSizeLow, mapName);
    if (!hMap) return HRESULT_FROM_WIN32(GetLastError());

    uint8_t* mapView = static_cast<uint8_t*>(MapViewOfFile(
        hMap, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, static_cast<SIZE_T>(layout.totalMapBytes)));
    if (!mapView) {
        HRESULT hr = HRESULT_FROM_WIN32(GetLastError());
        CloseHandle(hMap);
        return hr;
    }

    if (!VirtualAlloc(mapView, static_cast<SIZE_T>(layout.headerBytes), MEM_COMMIT, PAGE_READWRITE)) {
        HRESULT hr = HRESULT_FROM_WIN32(GetLastError());
        UnmapViewOfFile(mapView);
        CloseHandle(hMap);
        return hr;
    }

    auto* header = reinterpret_cast<DecodeResultHeader*>(mapView);
    *header = {};
    header->magic         = QuickView::ToolProcess::kDecodeWorkerMagic;
    header->version       = QuickView::ToolProcess::kDecodeWorkerVersion;
    header->hr            = static_cast<int32_t>(E_PENDING);
    header->pixelOffset   = layout.pixelOffset;
    header->pixelCapacity = layout.pixelCapacity;
    header->iccOffset     = layout.iccOffset;
    header->iccCapacity   = layout.iccCapacity;

    // Build command line
    wchar_t exePath[MAX_PATH] = {};
    DWORD exeLen = GetModuleFileNameW(nullptr, exePath, MAX_PATH);
    if (exeLen == 0 || exeLen >= MAX_PATH) {
        UnmapViewOfFile(mapView);
        CloseHandle(hMap);
        return E_FAIL;
    }

    std::wstring cmdLine = L"\"";
    cmdLine += exePath;
    cmdLine += L"\" --decode-worker --input \"";
    cmdLine += job.path;
    cmdLine += L"\" --out-map \"";
    cmdLine += mapName;
    cmdLine += L"\" --target-w ";
    cmdLine += std::to_wstring(targetW);
    cmdLine += L" --target-h ";
    cmdLine += std::to_wstring(targetH);
    if (fullDecode) {
        cmdLine += L" --full-decode";
    }
    if (noFakeBase) {
        cmdLine += L" --no-fake-base";
    }
    if (!fullDecode) {
        cmdLine += L" --preserve-float";
        if (job.targetHdrHeadroomStops >= 0.0f) {
            wchar_t hdrBuf[64];
            swprintf_s(hdrBuf, L" --hdr-headroom %.4f", job.targetHdrHeadroomStops);
            cmdLine += hdrBuf;
        }
    }

    std::vector<wchar_t> cmdBuffer(cmdLine.begin(), cmdLine.end());
    cmdBuffer.push_back(L'\0');

    // [Phase 4.1] Kill-before-start: terminate any lingering old decode worker for THIS thread
    if (worker.activeWorkerProcess) {
        TerminateProcess(worker.activeWorkerProcess, static_cast<UINT>(E_ABORT));
        WaitForSingleObject(worker.activeWorkerProcess, 500);
        CloseHandle(worker.activeWorkerProcess);
        worker.activeWorkerProcess = nullptr;
        QV_LOG("DecodeWorker_Lifecycle", TraceLoggingString("KilledLingeringOld", "Action"));
    }

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_FORCEOFFFEEDBACK; // Prevent OS Wait Cursor during background worker launch
    PROCESS_INFORMATION pi{};

    // [Phase 4.1] Double check cancel before creating process
    if (checkCancel && checkCancel()) {
        UnmapViewOfFile(mapView);
        CloseHandle(hMap);
        return E_ABORT;
    }

    if (!CreateProcessW(nullptr, cmdBuffer.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
        HRESULT hr = HRESULT_FROM_WIN32(GetLastError());
        UnmapViewOfFile(mapView);
        CloseHandle(hMap);
        return hr;
    }
    CloseHandle(pi.hThread);

    // [Phase 4.1] Double check cancel immediately AFTER creating process
    if (checkCancel && checkCancel()) {
        QV_LOG("DecodeWorker_Lifecycle", TraceLoggingString("InstantKilledNewDueToCancel", "Action"));
        TerminateProcess(pi.hProcess, static_cast<UINT>(E_ABORT));
        // We let the wait loop handle cleanup
    }

    // [Phase 4] Assign to Job Object for zombie prevention
    if (m_workerJobObject) {
        AssignProcessToJobObject(m_workerJobObject, pi.hProcess);
    }

    // [Phase 4.1] Track active worker on the local thread construct
    worker.activeWorkerProcess = pi.hProcess;

    {
        QV_LOG("DecodeWorker_Launch",
            TraceLoggingUInt32(pi.dwProcessId, "PID"),
            TraceLoggingInt32(targetW, "TargetW"),
            TraceLoggingInt32(targetH, "TargetH"));
    }

    // Poll loop: 15ms intervals, check for cancellation
    HRESULT waitHr = S_OK;
    for (;;) {
        DWORD waitMs = checkCancel ? 15 : INFINITE;
        DWORD waitRes = WaitForSingleObject(pi.hProcess, waitMs);
        if (waitRes == WAIT_OBJECT_0) break;

        if (waitRes == WAIT_TIMEOUT) {
            if (checkCancel && checkCancel()) {
                QV_LOG("DecodeWorker_Lifecycle", TraceLoggingString("KilledByCancel", "Action"));
                TerminateProcess(pi.hProcess, static_cast<UINT>(E_ABORT));
                WaitForSingleObject(pi.hProcess, 1000);
                waitHr = E_ABORT;
                break;
            }
            continue;
        }

        waitHr = HRESULT_FROM_WIN32(GetLastError());
        break;
    }
    // [Phase 4.1] Clear active worker tracking (process has exited or been terminated)
    if (worker.activeWorkerProcess == pi.hProcess) {
        worker.activeWorkerProcess = nullptr;
    }
    CloseHandle(pi.hProcess);

    if (waitHr == E_ABORT) {
        UnmapViewOfFile(mapView);
        CloseHandle(hMap);
        return E_ABORT;
    }
    if (FAILED(waitHr)) {
        UnmapViewOfFile(mapView);
        CloseHandle(hMap);
        return waitHr;
    }

    // Validate result header
    if (header->magic != QuickView::ToolProcess::kDecodeWorkerMagic ||
        header->version != QuickView::ToolProcess::kDecodeWorkerVersion) {
        UnmapViewOfFile(mapView);
        CloseHandle(hMap);
        return E_FAIL;
    }

    const HRESULT childHr = static_cast<HRESULT>(header->hr);
    if (FAILED(childHr)) {
        UnmapViewOfFile(mapView);
        CloseHandle(hMap);
        return childHr;
    }

    if (!QuickView::ToolProcess::ValidateDecodeResultHeader(*header, layout)) {
        UnmapViewOfFile(mapView);
        CloseHandle(hMap);
        return E_FAIL;
    }

    auto sanitizePixelFormat = [](uint8_t raw) -> QuickView::PixelFormat {
        switch (static_cast<QuickView::PixelFormat>(raw)) {
            case QuickView::PixelFormat::BGRA8888:
            case QuickView::PixelFormat::BGRX8888:
            case QuickView::PixelFormat::RGBA8888:
            case QuickView::PixelFormat::R32G32B32A32_FLOAT:
            case QuickView::PixelFormat::R16G16B16A16_UNORM:
            case QuickView::PixelFormat::R16G16B16A16_FLOAT:
                return static_cast<QuickView::PixelFormat>(raw);
            default:
                return QuickView::PixelFormat::BGRA8888;
        }
    };

    // [Phase 4] Zero-Copy MMF: Keep MapView alive, use directly as pixel data.
    // Eliminates 400MB+ memcpy for large images.
    outFrame.pixels = mapView + layout.pixelOffset;
    outFrame.width  = static_cast<int>(header->width);
    outFrame.height = static_cast<int>(header->height);
    outFrame.stride = static_cast<int>(header->stride);
    outFrame.format = sanitizePixelFormat(header->pixelFormat);
    // Capture MMF handles; release when RawImageFrame is destroyed
    {
        auto* ctx = new(std::nothrow) MmfDeleterCtx{ mapView, hMap };
        if (!ctx) {
            outFrame.pixels = nullptr;
            outFrame.width  = 0;
            outFrame.height = 0;
            outFrame.stride = 0;
            UnmapViewOfFile(mapView);
            CloseHandle(hMap);
            return E_OUTOFMEMORY;
        }
        outFrame.memoryDeleter.ctx = ctx;
        outFrame.memoryDeleter.pfn = [](uint8_t*, void* c) {
            auto* lctx = static_cast<MmfDeleterCtx*>(c);
            UnmapViewOfFile(lctx->mapView);
            CloseHandle(lctx->hMap);
        };
        outFrame.memoryDeleter.ctxDeleter = [](void* c) { delete static_cast<MmfDeleterCtx*>(c); };
    }

    // Restore color descriptors and ICC profile
    outFrame.colorInfo.dataSpace       = static_cast<QuickView::PixelDataSpace>(header->colorDataSpace);
    outFrame.colorInfo.transfer        = static_cast<QuickView::TransferFunction>(header->colorTransfer);
    outFrame.colorInfo.primaries       = static_cast<QuickView::ColorPrimaries>(header->colorPrimaries);
    outFrame.colorInfo.nominalBitDepth = header->nominalBitDepth;
    outFrame.colorInfo.hasEmbeddedIcc  = (header->hasEmbeddedIcc != 0) || (header->iccBytes > 0);

    QuickView::ToolProcess::UnpackHdrFlags(
        header->hdrFlags,
        outFrame.hdrMetadata.isValid,
        outFrame.hdrMetadata.isHdr,
        outFrame.hdrMetadata.isSceneLinear,
        outFrame.hdrMetadata.hasNitsMetadata,
        outFrame.hdrMetadata.hasGainMap,
        outFrame.hdrMetadata.gainMapApplied);
    outFrame.hdrMetadata.transfer                 = static_cast<QuickView::TransferFunction>(header->hdrTransfer);
    outFrame.hdrMetadata.primaries                = static_cast<QuickView::ColorPrimaries>(header->hdrPrimaries);
    outFrame.hdrMetadata.maxCLLNits               = header->maxCLLNits;
    outFrame.hdrMetadata.maxFALLNits              = header->maxFALLNits;
    outFrame.hdrMetadata.masteringMinNits         = header->masteringMinNits;
    outFrame.hdrMetadata.masteringMaxNits         = header->masteringMaxNits;
    outFrame.hdrMetadata.gainMapBaseHeadroom      = header->gainMapBaseHeadroom;
    outFrame.hdrMetadata.gainMapAlternateHeadroom = header->gainMapAlternateHeadroom;
    outFrame.hdrMetadata.gainMapAppliedHeadroom   = header->gainMapAppliedHeadroom;

    if (header->iccBytes > 0) {
        const uint8_t* iccPtr = mapView + layout.iccOffset;
        outFrame.iccProfile.assign(iccPtr, iccPtr + header->iccBytes);
        outMeta.iccProfileData.assign(outFrame.iccProfile.begin(), outFrame.iccProfile.end());
        outMeta.HasEmbeddedColorProfile = true;
        if (outMeta.ColorSpace.empty()) {
            outMeta.ColorSpace = CImageLoader::ParseICCProfileName(
                outMeta.iccProfileData.data(), outMeta.iccProfileData.size());
        }
    } else {
        outFrame.iccProfile.clear();
    }

    // Propagate EXIF orientation, color descriptors, and true source dimensions from child
    const int validOrientation =
        (header->exifOrientation >= 1 && header->exifOrientation <= 8)
            ? static_cast<int>(header->exifOrientation)
            : 1;
    outFrame.exifOrientation = validOrientation;
    outMeta.ExifOrientation  = validOrientation;
    outMeta.colorInfo        = outFrame.colorInfo;
    outMeta.hdrMetadata      = outFrame.hdrMetadata;
    outMeta.Width  = static_cast<UINT>(header->originalWidth);
    outMeta.Height = static_cast<UINT>(header->originalHeight);
    if (header->originalWidth > 0 && header->originalHeight > 0) {
        outFrame.srcWidth  = static_cast<int>(header->originalWidth);
        outFrame.srcHeight = static_cast<int>(header->originalHeight);
    }
    const uint32_t hdrPages = (header->pageCount > 1) ? header->pageCount : 1u;
    outFrame.pageCount     = hdrPages;
    outFrame.currentPage   = (header->currentPage < hdrPages) ? header->currentPage : 0u;
    outFrame.isIcoOverview = (header->isIcoOverview != 0);
    if (outMeta.PageCount <= 1 && hdrPages > 1) {
        outMeta.PageCount     = hdrPages;
        outMeta.CurrentPage   = outFrame.currentPage;
        outMeta.IsIcoOverview = outFrame.isIcoOverview;
    }

    {
        QV_LOG("DecodeWorker_Result",
            TraceLoggingString("ZeroCopy OK", "Action"),
            TraceLoggingInt32(outFrame.width, "Width"),
            TraceLoggingInt32(outFrame.height, "Height"),
            TraceLoggingInt32(outFrame.stride, "Stride"),
            TraceLoggingInt32((int)header->exifOrientation, "ExifOrientation"));
    }

    return S_OK;
}

HRESULT HeavyLanePool::FullDecodeAndCacheLOD(Worker& worker, const JobInfo& job, RawImageFrame& outTile, std::wstring& loader, CImageLoader::CancelPredicate checkCancel) {
    if (!job.mmf || !job.mmf->IsValid()) return E_FAIL;
    if (m_titanSrcW <= 0 || m_titanSrcH <= 0) return E_FAIL;
    if (checkCancel && checkCancel()) return E_ABORT;
    
    // [CAS Guard] Only ONE worker does the full decode; others fall through to per-tile
    bool expected = false;
    if (!m_lodCacheBuilding.compare_exchange_strong(expected, true)) {
        return E_PENDING; // [Phase 4.1] Another worker is building the cache, trigger defer callback
    }
    // RAII: reset flag and resume deferred jobs atomically when done (success or failure)
    struct BuildGuard {
        HeavyLanePool* pool;
        ImageID imgId;
        bool succeeded = false;
        bool countFailure = true;
        ~BuildGuard() {
            pool->FinishLODCacheBuildAndResume(imgId, succeeded, countFailure);
        }
    } guard{ this, job.imageId };
    
    int lod = job.tileCoord.lod;
    float scale = 1.0f / (float)(1 << lod);
    
    // Full image region (no cropping)
    QuickView::RegionRect fullRegion = { 0, 0, m_titanSrcW, m_titanSrcH };
    
    // [Fix-LODExhausted] Reset fail counter when LOD changes.
    // m_lodCacheFailCount tracks consecutive failures for the SAME LOD.
    // Transient failures during rapid LOD transitions (e.g. LOD 1->2->3)
    // must NOT accumulate and permanently block a different LOD.
    // Without this reset, PNG tiles hit "LOD Exhausted" after 3 cross-LOD
    // failures, causing permanent missing chunks that never recover.
    LODCache cascadeSource; // Preserve previous LOD cache for cascaded downsampling
    {
        std::lock_guard lock(m_lodCacheMutex);
        if (m_lodCache.lod != lod) {
            m_lodCacheFailCount.store(0, std::memory_order_relaxed);
        }
        // [Cascaded Downsampling] If the old cache is exactly LOD N-1 for the
        // same image, keep it as a downsampling source instead of discarding.
        // This avoids re-reading the full master backing (e.g. 230 MB) and
        // reduces CPU work by 75-95% per LOD transition.
        if (lod > 0 && m_lodCache.pixels && m_lodCache.imageId == job.imageId
            && m_lodCache.lod == lod - 1) {
            cascadeSource = m_lodCache; // shared_ptr keeps pixels alive
        }
        m_lodCache = {};
    }
    
    QV_LOG("P14_FullDecode",
        TraceLoggingString("Start", "Action"),
        TraceLoggingInt32(lod, "LOD"),
        TraceLoggingFloat32(scale, "Scale"),
        TraceLoggingInt32(m_titanSrcW, "SrcW"),
        TraceLoggingInt32(m_titanSrcH, "SrcH"));
    
    auto t0 = std::chrono::high_resolution_clock::now();
    
    // [P15] Decode full image — format-aware dispatch
    QuickView::RawImageFrame fullFrame;
    HRESULT hr = E_FAIL; // [Fix] Explicitly initialize to E_FAIL (prevents undefined behavior in Release-LTO)
    
    const bool isJpeg = (m_titanFormat.load(std::memory_order_acquire) == QuickView::TitanFormat::JPEG);
    {
        // Check if master cache exists for this image (shared across all formats including JPEG)
        std::shared_ptr<uint8_t[]> masterPixels;
        const uint8_t* masterPixelsView = nullptr;
        int masterW = 0, masterH = 0, masterStride = 0;
        QuickView::PixelFormat masterFormat = QuickView::PixelFormat::BGRA8888;
        bool masterFromRam = false;
        QuickView::PixelColorMetadata masterColorMeta;
        {
            std::lock_guard lock(m_lodCacheMutex);
            if (m_masterLOD0Cache.pixels && m_masterLOD0Cache.imageId == job.imageId) {
                masterPixels = m_masterLOD0Cache.pixels;
                masterW = m_masterLOD0Cache.width;
                masterH = m_masterLOD0Cache.height;
                masterStride = m_masterLOD0Cache.stride;
                masterFormat = m_masterLOD0Cache.format;
                if (m_masterLOD0Cache.colorMeta) {
                    masterColorMeta = *m_masterLOD0Cache.colorMeta;
                }
                masterPixelsView = masterPixels.get();
                masterFromRam = true;
            }
        }
        std::unique_lock<std::mutex> masterLock;
        if (!masterPixelsView) {
            AcquireMasterBackingView(job.imageId, &masterPixelsView, &masterW, &masterH, &masterStride, masterLock, &masterColorMeta);
        }
        if (!masterColorMeta.HasColorDescriptor() && cascadeSource.colorMeta && cascadeSource.colorMeta->HasColorDescriptor()) {
            masterColorMeta = *cascadeSource.colorMeta;
        }
        
        if (masterPixelsView) {
            // WE HAVE A MASTER CACHE! Instant downscale!
            // [Fix] Use masterW/masterH (from verified imageId match) instead of
            // m_titanSrcW/m_titanSrcH which may already be updated for a different image.
            int targetW = (masterW + (1 << lod) - 1) / (1 << lod);
            int targetH = (masterH + (1 << lod) - 1) / (1 << lod);
            const size_t masterBpp =
                (masterFormat == QuickView::PixelFormat::R32G32B32A32_FLOAT) ? 16u :
                ((masterFormat == QuickView::PixelFormat::R16G16B16A16_UNORM ||
                  masterFormat == QuickView::PixelFormat::R16G16B16A16_FLOAT) ? 8u : 4u);
            size_t dstStride = static_cast<size_t>(targetW) * masterBpp;
            
            if (lod > 0) {
                size_t dstSize = dstStride * targetH;
                uint8_t* dstBuf = (uint8_t*)_aligned_malloc(dstSize, 32);
                if (!dstBuf) {
                    hr = E_OUTOFMEMORY;
                } else {
                    if (masterBpp == 4u) {
                        // [Cascaded Downsampling] Prefer LOD N-1 cache as source
                        // when available — pixel count is 1/4 of master, massive speedup.
                        if (cascadeSource.pixels && cascadeSource.lod == lod - 1
                            && cascadeSource.format == masterFormat
                            && cascadeSource.width > 0 && cascadeSource.height > 0) {
                            ImageLoaderSimd::ResizeBilinear(
                                cascadeSource.pixels.get(), cascadeSource.width, cascadeSource.height,
                                cascadeSource.stride, dstBuf, targetW, targetH, (int)dstStride);
                            QV_LOG("P15_MasterRoute",
                                TraceLoggingString("CascadedDownscale", "Action"),
                                TraceLoggingInt32(cascadeSource.width, "SrcW"),
                                TraceLoggingInt32(cascadeSource.height, "SrcH"),
                                TraceLoggingInt32(targetW, "DstW"),
                                TraceLoggingInt32(targetH, "DstH"),
                                TraceLoggingInt32(lod, "LOD"));
                        } else {
                            ImageLoaderSimd::ResizeBilinear(masterPixelsView, masterW, masterH,
                                                      masterStride, dstBuf, targetW, targetH, (int)dstStride);
                            QV_LOG("P15_MasterRoute",
                                TraceLoggingString("InstantDownscale", "Action"),
                                TraceLoggingInt32(targetW, "Width"),
                                TraceLoggingInt32(targetH, "Height"),
                                TraceLoggingInt32(lod, "LOD"));
                        }
                    } else {
                        // High-bit-depth / HDR master downscale preserving exact PixelFormat
                        const uint8_t* srcBase = masterPixelsView;
                        int srcW = masterW;
                        int srcH = masterH;
                        int srcStride = masterStride;
                        if (cascadeSource.pixels && cascadeSource.lod == lod - 1 &&
                            cascadeSource.format == masterFormat &&
                            cascadeSource.width > 0 && cascadeSource.height > 0) {
                            srcBase = cascadeSource.pixels.get();
                            srcW = cascadeSource.width;
                            srcH = cascadeSource.height;
                            srcStride = cascadeSource.stride;
                        }
                        for (int y = 0; y < targetH; ++y) {
                            const int sy = (std::min)(srcH - 1,
                                                      static_cast<int>((static_cast<int64_t>(y) * srcH) / targetH));
                            const uint8_t* srcRow = srcBase + static_cast<size_t>(sy) * static_cast<size_t>(srcStride);
                            uint8_t* dstRow = dstBuf + static_cast<size_t>(y) * dstStride;
                            for (int x = 0; x < targetW; ++x) {
                                const int sx = (std::min)(srcW - 1,
                                                          static_cast<int>((static_cast<int64_t>(x) * srcW) / targetW));
                                memcpy(dstRow + static_cast<size_t>(x) * masterBpp,
                                       srcRow + static_cast<size_t>(sx) * masterBpp, masterBpp);
                            }
                        }
                    }
                    
                    fullFrame.pixels = dstBuf;
                    fullFrame.width = targetW;
                    fullFrame.height = targetH;
                    fullFrame.stride = (int)dstStride;
                    fullFrame.format = masterFormat;
                    fullFrame.memoryDeleter = QuickView::MemoryDeleter::FromAlignedFree();
                    QuickView::ApplyColorMetadata(fullFrame, masterColorMeta);
                    hr = S_OK;
                }
            } else {
                if (masterFromRam) {
                    // Zero-copy ownership transfer for LOD 0 (RAM cache path).
                    // Preserve masterStride (which may be 64-byte aligned) and masterFormat.
                    fullFrame.pixels = masterPixels.get();
                    fullFrame.width = targetW;
                    fullFrame.height = targetH;
                    fullFrame.stride = masterStride;
                    fullFrame.format = masterFormat;
                    {
                        auto* ctx = new(std::nothrow) SharedPtrCtx{ masterPixels };
                        if (ctx) {
                            fullFrame.memoryDeleter.ctx = ctx;
                            fullFrame.memoryDeleter.pfn = [](uint8_t*, void* c) { static_cast<SharedPtrCtx*>(c)->ptr.reset(); };
                            fullFrame.memoryDeleter.ctxDeleter = [](void* c) { delete static_cast<SharedPtrCtx*>(c); };
                        }
                    }
                    QuickView::ApplyColorMetadata(fullFrame, masterColorMeta);
                    hr = S_OK;
                    QV_LOG("P15_MasterRoute", TraceLoggingString("ZeroCopy LOD0 RAM", "Action"));
                } else {
                    // MMF-backed cache: keep stable ownership by copying out for this one request.
                    size_t dstSize = dstStride * targetH;
                    uint8_t* dstBuf = (uint8_t*)_aligned_malloc(dstSize, 32);
                    if (!dstBuf) {
                        hr = E_OUTOFMEMORY;
                    } else {
                        for (int y = 0; y < targetH; ++y) {
                            memcpy(dstBuf + (size_t)y * dstStride,
                                   masterPixelsView + (size_t)y * (size_t)masterStride,
                                   dstStride);
                        }
                        fullFrame.pixels = dstBuf;
                        fullFrame.width = targetW;
                        fullFrame.height = targetH;
                        fullFrame.stride = (int)dstStride;
                        fullFrame.format = QuickView::PixelFormat::BGRA8888;
                        fullFrame.memoryDeleter = QuickView::MemoryDeleter::FromAlignedFree();
                        QuickView::ApplyColorMetadata(fullFrame, masterColorMeta);
                        hr = S_OK;
                        QV_LOG("P15_MasterRoute", TraceLoggingString("MMF CopyOut LOD0", "Action"));
                    }
                }
            }
        } else {
            // [Direct-to-MMF] No Master Cache yet — check if Warmup is building it.
            // If warmup is in progress, WAIT for it instead of launching a duplicate subprocess.
            // This eliminates double decode (was: warmup + subprocess both decode full-res).
            
            bool expectsMasterCache = ShouldWarmupMasterBacking();
            bool warmupResolved = false;  // Set true when warmup-wait path produces final result
            

            if (expectsMasterCache && m_masterWarmupImageId.load(std::memory_order_acquire) == job.imageId) {
                // Warmup is building the Master Cache — wait for it
                QV_LOG("Worker_Route", TraceLoggingString("Phase4 WaitMasterWarmup DirectToMMF", "Action"));
                
                std::unique_lock<std::mutex> waitLock(m_lodCacheMutex);
                while (!m_masterWarmupReady.load(std::memory_order_acquire)) {
                    if (checkCancel && checkCancel()) {
                        guard.countFailure = false;
                        return E_ABORT;
                    }
                    m_lodCacheCond.wait_for(waitLock, std::chrono::milliseconds(100));
                    
                    // Check if image changed while waiting
                    if (m_masterWarmupImageId.load(std::memory_order_acquire) != job.imageId) {
                        QV_LOG("Worker_Route", TraceLoggingString("Phase4 WarmupImageChanged Aborting", "Action"));
                        guard.countFailure = false;
                        return E_ABORT;
                    }
                }
                waitLock.unlock();
                
                // Warmup done — try to acquire Master Cache
                const uint8_t* masterView = nullptr;
                int mW = 0, mH = 0, mS = 0;
                QuickView::PixelColorMetadata warmupColorMeta;
                std::unique_lock<std::mutex> masterLock;
                if (AcquireMasterBackingView(job.imageId, &masterView, &mW, &mH, &mS, masterLock, &warmupColorMeta)) {
                    const int targetW = (mW + (1 << lod) - 1) / (1 << lod);
                    const int targetH = (mH + (1 << lod) - 1) / (1 << lod);
                    size_t dstStride = (size_t)targetW * 4;
                    size_t dstSize = dstStride * targetH;
                    uint8_t* dstBuf = (uint8_t*)_aligned_malloc(dstSize, 32);
                    
                    if (dstBuf) {
                        if (lod > 0) {
                            ImageLoaderSimd::ResizeBilinear(masterView, mW, mH, mS,
                                                      dstBuf, targetW, targetH, (int)dstStride);
                        } else {
                            for (int y = 0; y < targetH; ++y) {
                                memcpy(dstBuf + (size_t)y * dstStride,
                                       masterView + (size_t)y * (size_t)mS, dstStride);
                            }
                        }
                        fullFrame.pixels = dstBuf;
                        fullFrame.width = targetW;
                        fullFrame.height = targetH;
                        fullFrame.stride = (int)dstStride;
                        fullFrame.format = QuickView::PixelFormat::BGRA8888;
                        fullFrame.memoryDeleter = QuickView::MemoryDeleter::FromAlignedFree();
                        QuickView::ApplyColorMetadata(fullFrame, warmupColorMeta);
                        hr = S_OK;
                        
                        QV_LOG("P15_MasterRoute",
                            TraceLoggingString("SoftwareDownscale", "Action"),
                            TraceLoggingInt32(targetW, "Width"),
                            TraceLoggingInt32(targetH, "Height"),
                            TraceLoggingInt32(lod, "LOD"));
                    } else {
                        hr = E_OUTOFMEMORY;
                    }
                } else {
                    QV_LOG("Worker_Route", TraceLoggingString("Phase4 NoMasterCache FallbackSubprocess", "Action"));
                    hr = E_FAIL; // Will fall through to subprocess below
                }
                if (SUCCEEDED(hr)) warmupResolved = true;
            }
            
            if (!warmupResolved && FAILED(hr) && isJpeg) {
                // JPEG without MasterBackingStore (e.g. >128MB Baseline JPEG or warmup unavailable):
                // use TurboJPEG with IDCT scaling directly and skip DecodeWorker(LOD) post-processing.
                if (job.mmf && job.mmf->IsValid()) {
                    hr = CImageLoader::LoadTileFromMemory(
                        job.mmf->data(), job.mmf->size(),
                        fullRegion, scale,
                        &fullFrame, nullptr, 0, 0);
                }
            } else if (!isJpeg) {
            // Fallback: subprocess decode (only if warmup-wait didn't resolve it)
            if (!warmupResolved && FAILED(hr)) {
                int reqW = m_titanSrcW;
                int reqH = m_titanSrcH;
                const int targetW = (m_titanSrcW + (1 << lod) - 1) / (1 << lod);
                const int targetH = (m_titanSrcH + (1 << lod) - 1) / (1 << lod);
                
                if (!expectsMasterCache) {
                    reqW = targetW;
                    reqH = targetH;
                    QV_LOG("Worker_Route", TraceLoggingString("Phase4 SkipMasterCache DirectLOD DecodeWorker", "Action"));
                }

                CImageLoader::ImageMetadata lodMeta;
                hr = LaunchDecodeWorker(worker, job, reqW, reqH, fullFrame, lodMeta, checkCancel, expectsMasterCache, true);
                if (hr == E_ABORT) {
                    guard.countFailure = false;
                    return E_ABORT;
                }
            }
            
            // [Fallback] If subprocess also fails, try inline WIC file loader
            if (!warmupResolved && FAILED(hr)) {
                const int targetW = (m_titanSrcW + (1 << lod) - 1) / (1 << lod);
                const int targetH = (m_titanSrcH + (1 << lod) - 1) / (1 << lod);
                {
                    auto* ctx = new(std::nothrow) AuxLayerReadyCtx{ this, job.path, job.imageId, job.targetSlot, job.generationId };
                    if (ctx) {
                        fullFrame.onAuxLayerReady.ctx = ctx;
                        fullFrame.onAuxLayerReady.pfn = [](void* c, std::unique_ptr<QuickView::AuxLayer> aux, QuickView::GpuBlendOp op, QuickView::GpuShaderPayload payload) {
                            auto* lctx = static_cast<AuxLayerReadyCtx*>(c);
                            EngineEvent ev;
                            ev.type = EventType::AuxLayerReady;
                            ev.filePath = lctx->path;
                            ev.imageId = lctx->id;
                            ev.targetSlot = lctx->targetSlot;
                            ev.generationId = lctx->generationId;
                            ev.auxLayer = std::move(aux);
                            ev.blendOp = op;
                            ev.shaderPayload = payload;
                            lctx->pool->QueueResult(std::move(ev));
                        };
                        fullFrame.onAuxLayerReady.ctxDeleter = [](void* c) { delete static_cast<AuxLayerReadyCtx*>(c); };
                    }
                }
                hr = m_loader->LoadToFrame(job.path.c_str(), &fullFrame, nullptr, targetW, targetH, &loader, checkCancel, nullptr, true, false, job.targetHdrHeadroomStops, QuickView::ColorPrimaries::SRGB, nullptr, false);
                if (SUCCEEDED(hr)) {
                    loader = L"WIC(LOD-Fallback)";
                    QV_LOG("Worker_Route", TraceLoggingString("Phase4 InlineWIC FallbackSuccess", "Action"));
                }
            }
            
            // Post-process subprocess/WIC result (NOT for warmup-wait path)
            if (!warmupResolved && SUCCEEDED(hr) && fullFrame.IsValid()) {
                loader = L"DecodeWorker(LOD)";
                
                const QuickView::PixelColorMetadata decodedColorMeta = QuickView::ExtractColorMetadata(fullFrame);
                auto deleter = fullFrame.memoryDeleter;
                uint8_t* rawPixels = fullFrame.Detach(); // Take ownership
                
                std::shared_ptr<uint8_t[]> frameSharedPtr;
                if (deleter) {
                    frameSharedPtr = std::shared_ptr<uint8_t[]>(rawPixels, [deleter](uint8_t* p) mutable {
                        deleter(p);
                        deleter.DestroyCtx();
                        deleter.Clear();
                    });
                } else {
                    frameSharedPtr = std::shared_ptr<uint8_t[]>(rawPixels, [](uint8_t* p) { _aligned_free(p); });
                }

                if (expectsMasterCache) {
                    const size_t frameBytes = (size_t)fullFrame.stride * (size_t)fullFrame.height;
                    const auto backingFmt = m_titanFormat.load(std::memory_order_acquire);
                    bool shouldBuildBacking =
                        (backingFmt == QuickView::TitanFormat::PNG ||
                         backingFmt == QuickView::TitanFormat::TIFF ||
                         backingFmt == QuickView::TitanFormat::AVIF ||
                         backingFmt == QuickView::TitanFormat::JXL ||
                         backingFmt == QuickView::TitanFormat::Other) &&
                        ((size_t)fullFrame.width >= 8000 || (size_t)fullFrame.height >= 8000) &&
                        (fullFrame.format == QuickView::PixelFormat::BGRA8888 ||
                         fullFrame.format == QuickView::PixelFormat::BGRX8888) &&
                        !ShouldUseHeapBacking(frameBytes);
                    bool backedByMmf = false;
                    if (shouldBuildBacking) {
                        if (SUCCEEDED(BuildMasterBackingStore(frameSharedPtr.get(), fullFrame.width, fullFrame.height, fullFrame.stride, job.imageId, &decodedColorMeta))) {
                            backedByMmf = true;
                            QV_LOG("Worker_Route", TraceLoggingString("Phase4 MasterCache PersistedToMMF", "Action"));
                        }
                    }
                    
                    if (!backedByMmf) {
                        auto sharedMeta = std::make_shared<const QuickView::PixelColorMetadata>(decodedColorMeta);
                        std::lock_guard lock(m_lodCacheMutex);
                        m_masterLOD0Cache.pixels = frameSharedPtr;
                        m_masterLOD0Cache.width = fullFrame.width;
                        m_masterLOD0Cache.height = fullFrame.height;
                        m_masterLOD0Cache.stride = fullFrame.stride;
                        m_masterLOD0Cache.format = fullFrame.format;
                        m_masterLOD0Cache.lod = 0;
                        m_masterLOD0Cache.imageId = job.imageId;
                        m_masterLOD0Cache.colorMeta = std::move(sharedMeta);
                    } else {
                        std::lock_guard lock(m_lodCacheMutex);
                        m_masterLOD0Cache = {};
                    }
                    
                    // Downscale for THIS LOD request
                    const int targetW = (m_titanSrcW + (1 << lod) - 1) / (1 << lod);
                    const int targetH = (m_titanSrcH + (1 << lod) - 1) / (1 << lod);
                    const size_t bpp =
                        (fullFrame.format == QuickView::PixelFormat::R32G32B32A32_FLOAT) ? 16u :
                        ((fullFrame.format == QuickView::PixelFormat::R16G16B16A16_UNORM ||
                          fullFrame.format == QuickView::PixelFormat::R16G16B16A16_FLOAT) ? 8u : 4u);
                    const size_t dstStride = static_cast<size_t>(targetW) * bpp;

                    if (lod > 0) {
                        const size_t dstSize = dstStride * static_cast<size_t>(targetH);
                        uint8_t* dstBuf = static_cast<uint8_t*>(_aligned_malloc(dstSize, 32));
                        if (!dstBuf) {
                            hr = E_OUTOFMEMORY;
                        } else {
                            if (bpp == 4) {
                                ImageLoaderSimd::ResizeBilinear(frameSharedPtr.get(), fullFrame.width, fullFrame.height,
                                                          fullFrame.stride, dstBuf, targetW, targetH, static_cast<int>(dstStride));
                            } else {
                                const uint8_t* srcBase = frameSharedPtr.get();
                                for (int y = 0; y < targetH; ++y) {
                                    const int sy = (std::min)(fullFrame.height - 1,
                                                              static_cast<int>((static_cast<int64_t>(y) * fullFrame.height) / targetH));
                                    const uint8_t* srcRow = srcBase + static_cast<size_t>(sy) * fullFrame.stride;
                                    uint8_t* dstRow = dstBuf + static_cast<size_t>(y) * dstStride;
                                    for (int x = 0; x < targetW; ++x) {
                                        const int sx = (std::min)(fullFrame.width - 1,
                                                                  static_cast<int>((static_cast<int64_t>(x) * fullFrame.width) / targetW));
                                        memcpy(dstRow + static_cast<size_t>(x) * bpp,
                                               srcRow + static_cast<size_t>(sx) * bpp, bpp);
                                    }
                                }
                            }

                            fullFrame.pixels = dstBuf;
                            fullFrame.width = targetW;
                            fullFrame.height = targetH;
                            fullFrame.stride = static_cast<int>(dstStride);
                            fullFrame.memoryDeleter = QuickView::MemoryDeleter::FromAlignedFree();

                            QV_LOG("P15_MasterRoute",
                                TraceLoggingString("SoftwareDownscale", "Action"),
                                TraceLoggingInt32(targetW, "Width"),
                                TraceLoggingInt32(targetH, "Height"),
                                TraceLoggingInt32(lod, "LOD"));
                        }
                    } else {
                        fullFrame.pixels = frameSharedPtr.get();
                        fullFrame.width = targetW;
                        fullFrame.height = targetH;
                        {
                            auto* ctx = new(std::nothrow) SharedPtrCtx{ frameSharedPtr };
                            if (ctx) {
                                fullFrame.memoryDeleter.ctx = ctx;
                                fullFrame.memoryDeleter.pfn = [](uint8_t*, void* c) { static_cast<SharedPtrCtx*>(c)->ptr.reset(); };
                                fullFrame.memoryDeleter.ctxDeleter = [](void* c) { delete static_cast<SharedPtrCtx*>(c); };
                            }
                        }
                        
                        QV_LOG("P15_MasterRoute", TraceLoggingString("ZeroCopy LOD0", "Action"));
                    }
                    QuickView::ApplyColorMetadata(fullFrame, decodedColorMeta);
                } else {
                    // [Direct LOD] Bypassed Master Cache. Subprocess already returned exact LOD target size.
                    fullFrame.pixels = frameSharedPtr.get();
                    fullFrame.width = fullFrame.width;
                    fullFrame.height = fullFrame.height;
                    fullFrame.stride = fullFrame.stride;
                    {
                        auto* ctx = new(std::nothrow) SharedPtrCtx{ frameSharedPtr };
                        if (ctx) {
                            fullFrame.memoryDeleter.ctx = ctx;
                            fullFrame.memoryDeleter.pfn = [](uint8_t*, void* c) { static_cast<SharedPtrCtx*>(c)->ptr.reset(); };
                            fullFrame.memoryDeleter.ctxDeleter = [](void* c) { delete static_cast<SharedPtrCtx*>(c); };
                        }
                    }
                    QuickView::ApplyColorMetadata(fullFrame, decodedColorMeta);
                    
                    QV_LOG("DecodeWorker_Result",
                        TraceLoggingString("DirectLOD Applied", "Action"),
                        TraceLoggingInt32(fullFrame.width, "Width"),
                        TraceLoggingInt32(fullFrame.height, "Height"));
                }
            }
            } // end !isJpeg non-warmup fallback
        }
    }

    if (checkCancel && checkCancel()) {
        guard.countFailure = false;
        return E_ABORT;
    }
    
    if (FAILED(hr) || !fullFrame.IsValid()) {
        QV_LOG("P14_FullDecode",
            TraceLoggingString("FAILED", "Action"),
            TraceLoggingUInt32((uint32_t)hr, "HR"));
        return FAILED(hr) ? hr : E_FAIL; // [Fix] Never leak spurious S_OK when fullFrame is invalid!
    }

    // Guard against undersized fallback buffers (e.g. 1x1 fake base).
    // They cannot represent the requested LOD canvas and will cause endless
    // LODCache Slice failures on most tiles.
    const int expectedW = (m_titanSrcW + (1 << lod) - 1) / (1 << lod);
    const int expectedH = (m_titanSrcH + (1 << lod) - 1) / (1 << lod);
    if (fullFrame.width + 1 < expectedW || fullFrame.height + 1 < expectedH) {
        QV_LOG("P14_FullDecode",
            TraceLoggingString("INVALID Size", "Action"),
            TraceLoggingInt32(fullFrame.width, "ActualW"),
            TraceLoggingInt32(fullFrame.height, "ActualH"),
            TraceLoggingInt32(expectedW, "ExpectedW"),
            TraceLoggingInt32(expectedH, "ExpectedH"));
        return E_FAIL;
    }
    
    auto t1 = std::chrono::high_resolution_clock::now();
    int decodeMs = (int)std::chrono::duration_cast<std::chrono::milliseconds>(t1 - t0).count();
    
    QV_LOG("P14_FullDecode",
        TraceLoggingString("DONE", "Action"),
        TraceLoggingInt32(decodeMs, "DurationMs"),
        TraceLoggingInt32(fullFrame.width, "Width"),
        TraceLoggingInt32(fullFrame.height, "Height"),
        TraceLoggingUInt64(fullFrame.GetBufferSize() / (1024*1024), "CachedMB"));
    
    // Cache the full decoded buffer
    auto sharedColorMeta = std::make_shared<const QuickView::PixelColorMetadata>(
        QuickView::ExtractColorMetadata(fullFrame));
    LODCache cacheSnap;
    {
        std::lock_guard lock(m_lodCacheMutex);
        
        // Transfer pixel ownership to shared_ptr
        // IMPORTANT: Capture deleter BEFORE Detach() which clears it
        auto deleter = fullFrame.memoryDeleter;
        uint8_t* rawPixels = fullFrame.Detach();
        
        if (deleter) {
            m_lodCache.pixels = std::shared_ptr<uint8_t[]>(rawPixels, [deleter](uint8_t* p) mutable {
                deleter(p);
                deleter.DestroyCtx();
                deleter.Clear();
            });
        } else {
            m_lodCache.pixels = std::shared_ptr<uint8_t[]>(rawPixels, [](uint8_t* p) { _aligned_free(p); });
        }
        
        m_lodCache.width = fullFrame.width;
        m_lodCache.height = fullFrame.height;
        m_lodCache.stride = fullFrame.stride;
        m_lodCache.format = fullFrame.format;
        m_lodCache.lod = lod;
        m_lodCache.imageId = job.imageId;
        m_lodCache.colorMeta = std::move(sharedColorMeta);
        cacheSnap = m_lodCache;
    }

    // Slice outside m_lodCacheMutex so other workers can slice concurrently
    hr = SliceTileFromLODCache(cacheSnap, job, outTile, loader);
    
    guard.succeeded = true;
    m_lodCacheFailCount.store(0); // [B4] Reset fail count on success
    return hr;
}

HRESULT HeavyLanePool::SliceTileFromLODCache(const LODCache& cache, const JobInfo& job, RawImageFrame& out, std::wstring& loader) {
    // Lock-free against m_lodCacheMutex: caller supplies an owning LODCache snapshot.
    if (!cache.pixels) return E_FAIL;
    
    const int TILE_SIZE = 512;
    int tileX = job.tileCoord.col * TILE_SIZE;
    int tileY = job.tileCoord.row * TILE_SIZE;
    
    int copyW = std::min(TILE_SIZE, cache.width - tileX);
    int copyH = std::min(TILE_SIZE, cache.height - tileY);
    
    if (copyW <= 0 || copyH <= 0) return E_FAIL;

    const size_t bpp =
        (cache.format == QuickView::PixelFormat::R32G32B32A32_FLOAT) ? 16u :
        ((cache.format == QuickView::PixelFormat::R16G16B16A16_UNORM ||
          cache.format == QuickView::PixelFormat::R16G16B16A16_FLOAT) ? 8u : 4u);
    const int dstStride = TILE_SIZE * static_cast<int>(bpp);
    const size_t tileBytes = static_cast<size_t>(dstStride) * static_cast<size_t>(TILE_SIZE);

    uint8_t* tileBuf = nullptr;
    bool usesSlab = (tileBytes <= QuickView::TILE_SLAB_SIZE);
    if (usesSlab) {
        tileBuf = static_cast<uint8_t*>(m_tileMemory.Allocate());
    } else {
        tileBuf = static_cast<uint8_t*>(_aligned_malloc(tileBytes, 32));
    }
    if (!tileBuf) return E_OUTOFMEMORY;
    
    // Zero-fill entire tile (handles padding for edge tiles)
    memset(tileBuf, 0, tileBytes);
    
    // Row-by-row copy from cached LOD buffer
    int srcStride = cache.stride;
    const uint8_t* srcBase = cache.pixels.get();
    const size_t copyBytes = static_cast<size_t>(copyW) * bpp;
    
    for (int y = 0; y < copyH; y++) {
        memcpy(
            tileBuf + static_cast<size_t>(y) * static_cast<size_t>(dstStride),
            srcBase + static_cast<size_t>(tileY + y) * static_cast<size_t>(srcStride) + static_cast<size_t>(tileX) * bpp,
            copyBytes
        );
    }
    
    // Set up RawImageFrame with slab or aligned heap memory
    out.pixels = tileBuf;
    out.width = TILE_SIZE;
    out.height = TILE_SIZE;
    out.stride = dstStride;
    out.format = cache.format;
    if (usesSlab) {
        auto* mgr = &m_tileMemory;
        out.memoryDeleter.ctx = mgr;
        out.memoryDeleter.pfn = [](uint8_t* p, void* c) { static_cast<QuickView::TileMemoryManager*>(c)->Free(p); };
    } else {
        out.memoryDeleter = QuickView::MemoryDeleter::FromAlignedFree();
    }
    if (cache.colorMeta) {
        QuickView::ApplyColorMetadata(out, *cache.colorMeta);
    }
    
    loader = L"LODCache Slice";
    return S_OK;
}

