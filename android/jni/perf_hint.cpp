// Performance hints (Android 13+, "ADPF"): tells Android how long each rendered frame is
// allowed to take and how long it really took, so the phone raises its clocks *before* frames
// run late instead of after (the "clocks drop, frames slow, clocks drop further" loop seen in
// Angry Aztec in DK64). Covers RT64's workload and present threads and the game's own thread.
//
// RT64 (rt64-android.patch) calls bt_android_perf_hint_frame() from the workload thread
// once per rendered frame; threads register with bt_android_perf_hint_add_thread().
// On Android 15+ the report also splits CPU and GPU time.
//
// The API is looked up at run time (the app supports Android 9), so older phones just skip it.

#include <android/log.h>
#include <dlfcn.h>
#include <sys/system_properties.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <cmath>
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <mutex>
#include <vector>

namespace {
    constexpr const char* log_tag = "BTRecomp";

    struct APerformanceHintManager;
    struct APerformanceHintSession;
    struct AWorkDuration;

    using GetManagerFn = APerformanceHintManager* (*)();
    using CreateSessionFn = APerformanceHintSession* (*)(APerformanceHintManager*, const int32_t*, size_t, int64_t);
    using UpdateTargetFn = int (*)(APerformanceHintSession*, int64_t);
    using ReportActualFn = int (*)(APerformanceHintSession*, int64_t);
    using CloseSessionFn = void (*)(APerformanceHintSession*);
    using SetThreadsFn = int (*)(APerformanceHintSession*, const int32_t*, size_t);           // API 34
    using WorkDurationCreateFn = AWorkDuration* (*)();                                          // API 35
    using WorkDurationReleaseFn = void (*)(AWorkDuration*);
    using WorkDurationSetFn = void (*)(AWorkDuration*, int64_t);
    using ReportActual2Fn = int (*)(APerformanceHintSession*, AWorkDuration*);

    struct Api {
        bool loaded = false;
        GetManagerFn getManager = nullptr;
        CreateSessionFn createSession = nullptr;
        UpdateTargetFn updateTarget = nullptr;
        ReportActualFn reportActual = nullptr;
        CloseSessionFn closeSession = nullptr;
        SetThreadsFn setThreads = nullptr;
        WorkDurationCreateFn wdCreate = nullptr;
        WorkDurationReleaseFn wdRelease = nullptr;
        WorkDurationSetFn wdSetStart = nullptr, wdSetTotal = nullptr, wdSetCpu = nullptr, wdSetGpu = nullptr;
        ReportActual2Fn reportActual2 = nullptr;
    };

    std::mutex mutex;
    Api api;
    bool tried = false;
    APerformanceHintSession* session = nullptr;
    std::vector<int32_t> threads;
    bool threads_changed = false;
    int64_t current_target = 0;
    AWorkDuration* work_duration = nullptr;
    int64_t last_cpu_ns = 0;
    uint32_t reports = 0;

    template <typename T>
    void load(void* lib, T& fn, const char* name) {
        fn = reinterpret_cast<T>(dlsym(lib, name));
    }

    bool load_api() {
        if (tried) {
            return api.loaded;
        }
        tried = true;
        char sdk[PROP_VALUE_MAX] = {};
        if (__system_property_get("ro.build.version.sdk", sdk) <= 0 || atoi(sdk) < 33) {
            return false;
        }
        void* lib = dlopen("libandroid.so", RTLD_NOW | RTLD_LOCAL);
        if (lib == nullptr) {
            return false;
        }
        load(lib, api.getManager, "APerformanceHint_getManager");
        load(lib, api.createSession, "APerformanceHint_createSession");
        load(lib, api.updateTarget, "APerformanceHint_updateTargetWorkDuration");
        load(lib, api.reportActual, "APerformanceHint_reportActualWorkDuration");
        load(lib, api.closeSession, "APerformanceHint_closeSession");
        load(lib, api.setThreads, "APerformanceHint_setThreads");
        load(lib, api.wdCreate, "AWorkDuration_create");
        load(lib, api.wdRelease, "AWorkDuration_release");
        load(lib, api.wdSetStart, "AWorkDuration_setWorkPeriodStartTimestampNanos");
        load(lib, api.wdSetTotal, "AWorkDuration_setActualTotalDurationNanos");
        load(lib, api.wdSetCpu, "AWorkDuration_setActualCpuDurationNanos");
        load(lib, api.wdSetGpu, "AWorkDuration_setActualGpuDurationNanos");
        load(lib, api.reportActual2, "APerformanceHint_reportActualWorkDuration2");
        api.loaded = api.getManager && api.createSession && api.updateTarget && api.reportActual && api.closeSession;
        if (!(api.wdCreate && api.wdRelease && api.wdSetStart && api.wdSetTotal && api.wdSetCpu && api.wdSetGpu && api.reportActual2)) {
            api.reportActual2 = nullptr;
        }
        __android_log_print(ANDROID_LOG_INFO, log_tag, "Performance hints: %s%s",
            api.loaded ? "available" : "not available",
            api.loaded && api.reportActual2 != nullptr ? " (with GPU time)" : "");
        return api.loaded;
    }

    int64_t thread_cpu_ns() {
        timespec ts{};
        clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
        return int64_t(ts.tv_sec) * 1000000000LL + ts.tv_nsec;
    }

    int64_t now_ns() {
        timespec ts{};
        clock_gettime(CLOCK_MONOTONIC, &ts);
        return int64_t(ts.tv_sec) * 1000000000LL + ts.tv_nsec;
    }

    // With the mutex held: (re)creates the session for the current threads.
    void ensure_session_locked(int64_t target_ns) {
        if (session != nullptr && threads_changed) {
            if (api.setThreads != nullptr && api.setThreads(session, threads.data(), threads.size()) == 0) {
                threads_changed = false;
            } else {
                api.closeSession(session);
                session = nullptr;
            }
        }
        if (session == nullptr) {
            APerformanceHintManager* manager = api.getManager();
            if (manager == nullptr) {
                return;
            }
            session = api.createSession(manager, threads.data(), threads.size(), target_ns);
            threads_changed = false;
            current_target = target_ns;
            __android_log_print(ANDROID_LOG_INFO, log_tag, "Performance hints: session for %zu threads, %.1f ms per frame%s",
                threads.size(), target_ns / 1e6, session == nullptr ? " (refused)" : "");
            if (session != nullptr && api.reportActual2 != nullptr && work_duration == nullptr) {
                work_duration = api.wdCreate();
            }
        }
    }
}

// A thread whose speed matters for frame times (the calling thread).
extern "C" void bt_android_perf_hint_add_thread() {
    const int32_t tid = gettid();
    std::lock_guard lock{mutex};
    if (std::find(threads.begin(), threads.end(), tid) == threads.end()) {
        threads.push_back(tid);
        threads_changed = true;
    }
}

// From RT64's workload thread, after each rendered frame: how long it took (wall clock, from
// starting to record it until the GPU finished) and how long it was allowed.
// Video > Performance Hints and Frame Pacing (android_config.cpp). Both off by default from
// 0.9.23: with them (0.9.21-0.9.22) the GPU ran at 401-475 MHz in Jinjo Village at Standard
// performance and dropped frames; on 13 Nov, without them, it ran at 550-680 MHz.
static std::atomic<bool> g_hints_on{false};
static std::atomic<bool> g_pacing_on{true};   // on by default from 0.9.45

extern "C" void bt_android_set_perf_hints(bool on) {
    g_hints_on.store(on);
    if (!on) {
        std::lock_guard lock{mutex};
        if (session != nullptr && api.closeSession != nullptr) {
            api.closeSession(session);
            session = nullptr;
            threads_changed = true;
        }
    }
}

extern "C" void bt_android_set_frame_pacing(bool on) {
    g_pacing_on.store(on);
}

extern "C" bool bt_android_frame_pacing() {
    return g_pacing_on.load();
}

// Video > GPU Queues: true = Shared (RT64 creates its workers on the renderer's queue).
static std::atomic<bool> g_shared_queue{true};

extern "C" void bt_android_set_shared_gpu_queue(bool on) {
    g_shared_queue.store(on);
}

extern "C" bool rt64_android_shared_gpu_queue() {
    return g_shared_queue.load();
}

// Video > Overlap Frames: RT64 submits each frame without waiting for the GPU to finish it
// (rt64_workload_queue.cpp, androidOverlap). Read once when RT64 starts.
static std::atomic<bool> g_overlap{true};

extern "C" void bt_android_set_overlap_frames(bool on) {
    g_overlap.store(on);
}

extern "C" bool rt64_android_overlap_frames() {
    return g_overlap.load();
}

// Video > Draw Batching (Off / Same Textures / All): RT64 draws runs of similar draws with one
// call (RasterPS.hlsl, FramebufferRenderer::androidPlanBatches). Whether it's on is read once
// when RT64 starts; Same Textures vs All (rt64_android_set_batch_any_texture) changes live.
static std::atomic<bool> g_batching{true};

extern "C" void bt_android_set_draw_batching(bool on) {
    g_batching.store(on);
}

extern "C" bool rt64_android_draw_batching() {
    return g_batching.load();
}

// Video > Fast Clears: plume begins a render pass with loadOp CLEAR when it starts with a
// full-target clear (lib/rt64 plume patch). Read on every clear, so it changes live.
namespace plume { extern bool vulkanClearOnBegin; }

extern "C" void bt_android_set_fast_clears(bool on) {
    plume::vulkanClearOnBegin = on;
}

extern "C" void bt_android_perf_hint_frame(int64_t start_ns, int64_t wall_ns, int64_t target_ns) {
    if (!g_hints_on.load(std::memory_order_relaxed)) {
        return;
    }
    if (target_ns <= 0 || wall_ns <= 0) {
        return;
    }
    const int64_t cpu_now = thread_cpu_ns();
    std::lock_guard lock{mutex};
    if (!load_api()) {
        return;
    }
    const int32_t tid = gettid();
    if (std::find(threads.begin(), threads.end(), tid) == threads.end()) {
        threads.push_back(tid);
        threads_changed = true;
    }
    ensure_session_locked(target_ns);
    if (session == nullptr) {
        return;
    }
    // The target changes when the frame rate setting does (30, 60...).
    if (std::abs(target_ns - current_target) > 100000) {
        api.updateTarget(session, target_ns);
        current_target = target_ns;
    }
    const int64_t cpu = last_cpu_ns == 0 ? wall_ns : std::clamp<int64_t>(cpu_now - last_cpu_ns, 0, wall_ns);
    last_cpu_ns = cpu_now;
    int result;
    // 0.9.56: CPU only. Reporting the GPU's share too (AWorkDuration) let the system lower the
    // GPU clock in November (401-475 MHz in Jinjo Village); the goal here is only to get the CPU
    // cores off their slow clocks (1.65-1.84 GHz of 2.8-3.2 in the 25 Nov logs).
    constexpr bool kReportGpu = false;
    if (kReportGpu && api.reportActual2 != nullptr && work_duration != nullptr) {
        api.wdSetStart(work_duration, start_ns > 0 ? start_ns : now_ns() - wall_ns);
        api.wdSetTotal(work_duration, wall_ns);
        api.wdSetCpu(work_duration, std::max<int64_t>(cpu, 1));
        api.wdSetGpu(work_duration, std::max<int64_t>(wall_ns - cpu, 0));
        result = api.reportActual2(session, work_duration);
    } else {
        result = api.reportActual(session, wall_ns);
    }
    if (result != 0 && (reports++ % 600) == 0) {
        __android_log_print(ANDROID_LOG_WARN, log_tag, "Performance hints: report failed (%d)", result);
    }
}

// Keep GPU Awake (Graphics): whether RT64 keeps sending its idle GPU work between frames.
static std::atomic<bool> g_gpu_keep_awake{false};

extern "C" void bt_android_set_gpu_keep_awake(bool on) {
    g_gpu_keep_awake.store(on);
}

extern "C" bool bt_android_gpu_keep_awake() {
    return g_gpu_keep_awake.load();
}

extern "C" int64_t bt_android_perf_hint_now_ns() {
    return now_ns();
}

// ---------------------------------------------------------------------------------------------
// The game's VI tied to the screen (0.9.127). The runtime's VI thread ticks on its own 60 Hz
// clock, which drifts against the screen's refresh, so at Game Frame Rate 60 frames landed at
// random points between refreshes: the 17:12 log had 15-28% of presents arriving ~25 ms apart
// (a repeated frame each) and the user's 17:22 video judders in steady turns. With this on, the
// VI thread waits for the screen's refresh instead (every refresh on 60 Hz, every 2nd on 120 Hz),
// from AChoreographer on a thread of its own. Off at 30 and on screens that aren't a multiple of
// 60 Hz; any trouble (no refresh within 50 ms) falls back to the clock for that VI.
#include <android/choreographer.h>
#include <android/looper.h>
#include <chrono>
#include <condition_variable>
#include <thread>
#include <pthread.h>

extern bool (*ultramodern_android_vi_wait)();

namespace {
    std::mutex vsync_mutex;
    std::condition_variable vsync_cv;
    uint64_t vsync_count = 0;
    std::atomic<int64_t> vsync_period_ns{ 0 };
    std::atomic<bool> vsync_wanted{ false };
    std::atomic<bool> vsync_thread_started{ false };
    uint64_t vi_last_count = 0;
    std::atomic<uint64_t> vi_count{ 0 };
    uint32_t vi_tied = 0, vi_clock = 0;
    auto vi_log_at = std::chrono::steady_clock::now();

    void vsync_frame(long frame_time_ns, void* data) {
        static int64_t last = 0;
        static double avg = 0.0;
        const int64_t t = static_cast<int64_t>(frame_time_ns);
        if (last != 0) {
            const int64_t d = t - last;
            if (d > 3000000 && d < 50000000) {
                avg = (avg <= 0.0) ? double(d) : avg * 0.95 + double(d) * 0.05;
                vsync_period_ns.store(static_cast<int64_t>(avg), std::memory_order_relaxed);
            }
        }
        last = t;
        {
            std::lock_guard<std::mutex> lock(vsync_mutex);
            vsync_count++;
        }
        vsync_cv.notify_all();
        if (vsync_wanted.load(std::memory_order_relaxed)) {
            AChoreographer_postFrameCallback(AChoreographer_getInstance(), vsync_frame, data);
        } else {
            vsync_thread_started.store(false);   // the looper thread ends below
            last = 0;
        }
    }

    void vsync_thread() {
        pthread_setname_np(pthread_self(), "BT VSync");
        ALooper* looper = ALooper_prepare(0);
        (void)looper;
        AChoreographer* ch = AChoreographer_getInstance();
        if (ch == nullptr) { vsync_thread_started.store(false); return; }
        AChoreographer_postFrameCallback(ch, vsync_frame, nullptr);
        while (vsync_thread_started.load()) {
            ALooper_pollOnce(100, nullptr, nullptr, nullptr);
        }
    }

    bool vsync_vi_wait_inner();
    bool vsync_vi_wait() {
        if (!vsync_wanted.load(std::memory_order_relaxed)) return false;
        const bool tied = vsync_vi_wait_inner();
        vi_count.fetch_add(1, std::memory_order_relaxed);
        (tied ? vi_tied : vi_clock)++;
        const auto now = std::chrono::steady_clock::now();
        if (now - vi_log_at > std::chrono::seconds(10)) {
            vi_log_at = now;
            __android_log_print(ANDROID_LOG_INFO, log_tag, "[vsync] last 10 s: %u VIs on the screen's refresh, %u on the clock (refresh %.2f ms)",
                                vi_tied, vi_clock, double(vsync_period_ns.load()) / 1e6);
            vi_tied = vi_clock = 0;
        }
        return tied;
    }
    bool vsync_vi_wait_inner() {
        const int64_t period = vsync_period_ns.load(std::memory_order_relaxed);
        if (period <= 0) return false;
        // Refreshes per VI: 1 at 60 Hz, 2 at 120 Hz; anything else isn't a fit.
        const double per = 16666667.0 / double(period);
        const long n = std::lround(per);
        if (n < 1 || n > 4 || std::fabs(per - double(n)) > 0.03 * double(n)) return false;
        std::unique_lock<std::mutex> lock(vsync_mutex);
        if (vi_last_count == 0 || vsync_count > vi_last_count + 4 * uint64_t(n)) vi_last_count = vsync_count;
        const uint64_t target = vi_last_count + uint64_t(n);
        if (!vsync_cv.wait_for(lock, std::chrono::milliseconds(50), [&] { return vsync_count >= target; })) {
            vi_last_count = 0;
            return false;
        }
        vi_last_count = target;
        return true;
    }
}

extern "C" uint64_t bt_android_vi_count() {
    return (vsync_wanted.load(std::memory_order_relaxed) && vsync_period_ns.load(std::memory_order_relaxed) > 0) ? vi_count.load(std::memory_order_relaxed) : 0;
}

extern "C" void bt_android_set_vsync_vi(bool on) {
    vsync_wanted.store(on);
    ultramodern_android_vi_wait = vsync_vi_wait;
    if (on && !vsync_thread_started.exchange(true)) {
        std::thread(vsync_thread).detach();
    }
    __android_log_print(ANDROID_LOG_INFO, log_tag, "VI tied to the screen's refresh: %s", on ? "on" : "off");
}
