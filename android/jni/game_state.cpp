// Read-only access to Banjo-Tooie's game state for the Android second screen. Values are
// copied out of the emulated N64 RDRAM; nothing is ever written.
//
// Only addresses that have been verified are read. So far that's the port's own findings
// (src/recomp_api.cpp): the game's frame counter and game mode. Everything else the bottom
// screen will show (the character, collectibles, pause, cutscenes) is still being found, with
// the TEMPORARY probe below: it watches all of RDRAM and, each time the player taps Mark on
// the bottom screen, logs the bytes that changed only a few times, by a small step, since the
// previous Mark. Collecting one thing between two Marks narrows that thing's counter down to
// a few candidates. It also looks for positions (for the bottom screen's map): 32-bit floats
// that moved a fair way, many times, since the previous Mark (walk between two Marks), in the
// globals and in the structures the player-state slots point to; and 16-bit values that
// changed once or twice (going through a door: the area number). Logcat tag BTProbe, and
// "[BTProbe]" lines in the session log (so Share Log includes them).

#include <android/log.h>
#include <cstdarg>
#include <dirent.h>
#include <sched.h>
#include <sys/resource.h>
#include <unistd.h>
#include <fstream>
#include <sys/stat.h>
#include <zlib.h>
#include <jni.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "ultramodern/ultramodern.hpp"

namespace {
    std::atomic<uint8_t*> g_rdram{nullptr};

    // N64 addresses (US), verified by the port (src/recomp_api.cpp).
    constexpr uint32_t kGameMode = 0x80043380u;        // u32
    constexpr uint32_t kGameFrameCount = 0x800459C8u;  // u32, counts game frames
    constexpr uint32_t kPlayerStateSlotTable = 0x80135490u;  // 8 pointers
    constexpr uint32_t kPlayerStateSlotCount = 8u;

    // Found with the probe's snapshots (0.4.2, Spiral Mountain, 11 Nov): see the project doc
    // bt-android-ram-probe.md.
    constexpr uint32_t kPlayerPosition = 0x80136F50u;  // f32 x, y, z: steady through pause and first person
    // Banjo's facing, f32 degrees (0 = +z, 90 = +x; direction = sin, cos): player-state slot 0's
    // structure + 0x3F4. Found 12 Nov: matched the walking direction both ways (220.8 / 20.3).
    constexpr uint32_t kPlayerYawOffset = 0x3F4u;
    constexpr uint32_t kMapId = 0x80132DC2u;
    // Where Banjo appeared when entering the current area: f32 x, y, z. Constant while in an
    // area, new on each entry (Spiral Mountain from the game start (4200, -259, 6258) and from
    // Banjo's house (3958, -410, 6879) by its door; the house (0, 97, 523); Jinjo Village).
    constexpr uint32_t kEntryPoint = 0x80137320u;           // u16: Spiral Mountain 0xAF, Banjo's house 0x173, Jinjo Village 0x142
    // Pause: 0x80135A11 goes 0 -> 1 and 0x80132DCB 1 -> 0 on the very frame the game pauses
    // (the game frame counter stops there) and back on the frame it resumes (live session,
    // 13 Nov: 9 Marks over 4 pauses, plus the probe's timing lines). The flags used before
    // (0x8007A217 with these) waited ~1.7 s for the pause screen to load. Both must agree; they
    // sit in different structures. Not yet checked against cutscenes and dialogue.
    bool is_paused(const uint8_t* rdram);

    // The current area's map model: the game keeps pointers to its collision list and vertex
    // list side by side (found 11 Nov; same in Spiral Mountain, Banjo's house, Jinjo Village).
    // The model's header (magic 0x0B) is at 0x801285BC; collision = model + header[0x1C],
    // vertices = model + header[0x10]. Formats as in Banjo-Kazooie's model files:
    //   collision list: s16 min[3], max[3], y_stride, z_stride, geo_count, cell_size, tri_count,
    //     pad (0x18 bytes); geo_count * 4 bytes of grid cells; then tri_count triangles of
    //     12 bytes: s16 vertex index[3], s16 ?, u32 flags.
    //   vertex list: s16 min[3], max[3], centre[3], ?, count, ? (0x18 bytes); then N64 Vtx
    //     (16 bytes: s16 x, y, z, ...).
    constexpr uint32_t kMapCollisionPtr = 0x801285B0u;
    constexpr uint32_t kMapVerticesPtr = 0x801285C0u;
    constexpr uint32_t kCollisionInvisible = 0x01000000u;  // flag on the boundary / out-of-bounds shell

    constexpr size_t kRdramSize = 8 * 1024 * 1024;

    // The recompiler stores RDRAM as host-endian 32-bit words (see MEM_BU / MEM_HU in
    // N64Recomp's recomp.h): a guest byte address is XORed with 3.
    uint32_t read_u32(const uint8_t* rdram, uint32_t address) {
        return *reinterpret_cast<const uint32_t*>(rdram + (address - 0x80000000u));
    }

    uint16_t read_u16(const uint8_t* rdram, uint32_t address) {
        return *reinterpret_cast<const uint16_t*>(rdram + ((address - 0x80000000u) ^ 2));
    }

    uint8_t read_u8(const uint8_t* rdram, uint32_t address) {
        return rdram[(address - 0x80000000u) ^ 3];
    }

    float read_f32(const uint8_t* rdram, uint32_t address) {
        float v;
        std::memcpy(&v, rdram + (address - 0x80000000u), 4);
        return v;
    }

    // RDRAM while the game is running, else null.
    uint8_t* running_rdram() {
        uint8_t* rdram = g_rdram.load();
        return rdram != nullptr && ultramodern::is_game_started() ? rdram : nullptr;
    }

    bool is_paused(const uint8_t* rdram) {
        return read_u8(rdram, 0x80135A11u) == 1 && read_u8(rdram, 0x80132DCBu) == 0;
    }

    // Cutscene: the byte at 0x801275F0 is 2 during cutscenes and 1 otherwise (live sessions,
    // 13 Nov: 2 in four cutscenes: Jiggywiggy's temple twice, a warp pad starting up, a Mumbo
    // spell; 1 in 16 play marks across three worlds, dialogue, the temple puzzle, a Jiggy's
    // collect animation, the title screen and file select). Probably the camera's mode.
    // 0.9.4-0.9.9 used the u32 at 0x80135A80 = 0, which is also 0 in ordinary play after
    // loading a save from the title screen: the bottom screen stayed dimmed.
    constexpr uint32_t kCameraMode = 0x801275F0u;
    bool is_cutscene(const uint8_t* rdram) {
        return read_u8(rdram, kCameraMode) == 2;
    }

    // ---- TEMPORARY probe ----------------------------------------------------------------

    constexpr const char* kProbeTag = "BTProbe";

    // To logcat and to the session log (stderr), so Share Log carries it.
    __attribute__((format(printf, 1, 2))) void probe_log(const char* format, ...) {
        char line[256];
        va_list args;
        va_start(args, format);
        std::vsnprintf(line, sizeof(line), format, args);
        va_end(args);
        __android_log_write(ANDROID_LOG_INFO, kProbeTag, line);
        std::fprintf(stderr, "[BTProbe] %s\n", line);
    }
    std::mutex g_probe_mutex;
    std::vector<uint8_t> g_first, g_prev, g_count;   // per host byte, since the last Mark
    int g_marks = 0;
    // The change counter runs only once Mark has been tapped (it compares all of RDRAM 10 times
    // a second, which costs a little in busy scenes).
    std::atomic<bool> g_probe_enabled{false};
    std::atomic<bool> g_probe_running{false};

    void probe_reset_locked(const uint8_t* rdram) {
        g_first.assign(rdram, rdram + kRdramSize);
        g_prev = g_first;
        g_count.assign(kRdramSize, 0);
    }

    // Counts changes per byte. Compares 64 bytes at a time and only walks the blocks that differ.
    void probe_sample_locked(const uint8_t* rdram) {
        if (g_prev.size() != kRdramSize) {
            probe_reset_locked(rdram);
            return;
        }
        constexpr size_t kBlock = 64;
        for (size_t block = 0; block < kRdramSize; block += kBlock) {
            if (std::memcmp(rdram + block, g_prev.data() + block, kBlock) == 0) {
                continue;
            }
            for (size_t i = block; i < block + kBlock; i++) {
                const uint8_t v = rdram[i];
                if (v != g_prev[i]) {
                    g_prev[i] = v;
                    if (g_count[i] < 255) {
                        g_count[i]++;
                    }
                }
            }
        }
    }

    void probe_report_halfwords_locked(const uint8_t* rdram, int mark);
    void probe_report_floats_locked(const uint8_t* rdram, int mark);

    struct Candidate {
        uint32_t address;
        uint8_t first, now, changes;
    };

    void probe_report_locked(const uint8_t* rdram, int mark) {
        std::vector<Candidate> found;
        for (size_t i = 0; i < kRdramSize; i++) {
            const uint8_t n = g_count[i];
            if (n == 0 || n > 4) {
                continue;
            }
            const uint8_t first = g_first[i], now = rdram[i];
            if (first == now) {
                continue;
            }
            const int delta = static_cast<int>(now) - static_cast<int>(first);
            // Counters and small state values: a small step, or a small value either side.
            if (std::abs(delta) > 10 && first > 20 && now > 20) {
                continue;
            }
            found.push_back({ 0x80000000u + static_cast<uint32_t>(i ^ 3), first, now, n });
        }
        std::sort(found.begin(), found.end(), [](const Candidate& a, const Candidate& b) { return a.address < b.address; });
        const uint32_t mode = read_u32(rdram, kGameMode);
        const uint32_t frame = read_u32(rdram, kGameFrameCount);
        probe_log("MARK %d: %zu candidates (game mode %u, frame %u)",
            mark, found.size(), mode, frame);
        // Globals (below the heap) first: the likeliest home of counters and state. Since 0.4.2
        // the snapshots carry everything, so only a few lines go to the log.
        int lines = 0;
        constexpr int kMaxByteLines = 40;
        for (int pass = 0; pass < 2; pass++) {
            for (const Candidate& c : found) {
                const bool global = c.address < 0x80200000u;
                if ((pass == 0) != global || lines >= kMaxByteLines) {
                    continue;
                }
                probe_log("M%d %08X %u->%u (%+d, %u changes)%s",
                    mark, c.address, c.first, c.now, static_cast<int>(c.now) - static_cast<int>(c.first), c.changes,
                    global ? "" : " heap");
                lines++;
            }
        }
        if (static_cast<int>(found.size()) > lines) {
            probe_log("M%d (%zu more not shown)", mark, found.size() - lines);
        }
        probe_report_halfwords_locked(rdram, mark);
        probe_report_floats_locked(rdram, mark);
        std::fflush(stderr);
    }

    // How often the 4 bytes at a (word-aligned) host offset changed: the most of any of them.
    unsigned word_changes(size_t offset) {
        return std::max(std::max(g_count[offset], g_count[offset + 1]), std::max(g_count[offset + 2], g_count[offset + 3]));
    }

    // Area numbers and other 16-bit state in the globals: changed 1-2 times, any step.
    void probe_report_halfwords_locked(const uint8_t* rdram, int mark) {
        int lines = 0;
        for (uint32_t guest = 0x80000000u; guest < 0x80200000u && lines < 40; guest += 2) {
            // A guest halfword at `guest` is host bytes (guest ^ 2) .. +1.
            const size_t host = (guest - 0x80000000u) ^ 2;
            const unsigned n = std::max(g_count[host], g_count[host + 1]);
            if (n == 0 || n > 2) {
                continue;
            }
            uint16_t first, now;
            std::memcpy(&first, g_first.data() + host, 2);
            std::memcpy(&now, rdram + host, 2);
            if (first == now || now > 0x1000 || first > 0x1000) {
                continue;
            }
            probe_log("M%d H %08X 0x%X->0x%X (%u changes)", mark, guest, first, now, n);
            lines++;
        }
    }

    bool plausible_coordinate(float v) {
        return std::isfinite(v) && std::fabs(v) < 30000.0f;
    }

    // Positions: floats that moved by 20-6000 units with many changes since the last Mark.
    void probe_report_float_range_locked(const uint8_t* rdram, int mark, uint32_t begin, uint32_t end,
                                         const char* where, int& lines) {
        for (uint32_t guest = begin; guest + 4 <= end && lines < 160; guest += 4) {
            const size_t host = guest - 0x80000000u;
            if (host + 4 > kRdramSize || word_changes(host) < 8) {
                continue;
            }
            float first, now;
            std::memcpy(&first, g_first.data() + host, 4);
            std::memcpy(&now, rdram + host, 4);
            if (!plausible_coordinate(first) || !plausible_coordinate(now)) {
                continue;
            }
            const float moved = std::fabs(now - first);
            if (moved < 20.0f || moved > 6000.0f) {
                continue;
            }
            probe_log("M%d F %08X %.1f->%.1f (%u changes) %s",
                mark, guest, first, now, word_changes(host), where);
            lines++;
        }
    }

    void probe_report_floats_locked(const uint8_t* rdram, int mark) {
        int lines = 0;
        // The player-state slots' structures first.
        for (uint32_t i = 0; i < kPlayerStateSlotCount; i++) {
            const uint32_t ptr = read_u32(rdram, kPlayerStateSlotTable + i * 4);
            probe_log("M%d slot %u -> %08X", mark, i, ptr);
            if (ptr >= 0x80000000u && ptr < 0x80800000u - 0x800) {
                char where[32];
                std::snprintf(where, sizeof(where), "slot%u+%X", i, 0);
                probe_report_float_range_locked(rdram, mark, ptr, ptr + 0x800, where, lines);
            }
        }
        probe_report_float_range_locked(rdram, mark, 0x80000000u, 0x80200000u, "global", lines);
    }

    // Each Mark also saves all of RDRAM (host order, gzip) to <dir>/mark-NN.bin.gz, with a line
    // in <dir>/marks.txt, so the marks can be compared offline (Share Log zips them with the report). The first Mark
    // of a run clears the previous run's files.
    std::string g_snapshot_dir;
    bool g_snapshot_cleared = false;

    void snapshot_clear_locked(const std::string& dir) {
        mkdir(dir.c_str(), 0775);
        if (DIR* d = opendir(dir.c_str())) {
            while (dirent* e = readdir(d)) {
                const std::string name = e->d_name;
                if (name.rfind("mark-", 0) == 0 || name == "marks.txt") {
                    std::remove((dir + "/" + name).c_str());
                }
            }
            closedir(d);
        }
    }

    void snapshot_save(const std::string& dir, int mark, std::vector<uint8_t> copy, uint32_t mode, uint32_t frame) {
        std::thread([dir, mark, copy = std::move(copy), mode, frame] {
            char name[64];
            std::snprintf(name, sizeof(name), "/mark-%02d.bin.gz", mark);
            const std::string path = dir + name;
            gzFile f = gzopen(path.c_str(), "wb6");
            bool ok = f != nullptr && gzwrite(f, copy.data(), static_cast<unsigned>(copy.size())) == static_cast<int>(copy.size());
            if (f != nullptr) {
                ok = gzclose(f) == Z_OK && ok;
            }
            if (FILE* m = std::fopen((dir + "/marks.txt").c_str(), "a")) {
                std::fprintf(m, "%d frame=%u mode=%u file=%s %s\n", mark, frame, mode, name + 1, ok ? "ok" : "FAILED");
                std::fclose(m);
            }
            probe_log("MARK %d saved to %s%s", mark, path.c_str(), ok ? "" : " (FAILED)");
        }).detach();
    }

    // TEMPORARY: pause-flag timing. Bytes that were 0/1 and flipped only in the paused snapshot
    // (0.4.2 run). The 0.5.0 flags flip late (once the pause screen has loaded); this logs the
    // game frame and time each candidate flips, so the earliest reliable one can be picked.
    constexpr uint32_t kPauseWatch[] = {
        0x800624A5u, 0x80068EC1u, 0x80068ECDu, 0x8006AE5Cu, 0x8006AE94u, 0x8006B39Cu, 0x8006B4DCu,
        0x8006F084u, 0x8006F0CAu, 0x8006F0D4u, 0x8006F0FCu, 0x8006F174u, 0x8006F37Cu, 0x8006FE3Cu,
        0x8007A217u, 0x8007A423u, 0x8007ADF3u, 0x8011A7D3u, 0x801238ACu, 0x801238C8u, 0x801238E4u,
        0x8012398Cu, 0x801239A0u, 0x801239A8u, 0x8012D695u, 0x80132DCBu, 0x80132DCDu, 0x80135853u,
        0x80135A11u,
    };
    constexpr size_t kPauseWatchCount = sizeof(kPauseWatch) / sizeof(kPauseWatch[0]);

    [[maybe_unused]] void pause_watch_thread() {
        uint8_t last[kPauseWatchCount];
        unsigned logged[kPauseWatchCount] = {};
        bool have = false;
        const auto start = std::chrono::steady_clock::now();
        while (true) {
            std::this_thread::sleep_for(std::chrono::milliseconds(16));
            uint8_t* rdram = g_rdram.load();
            if (rdram == nullptr || !ultramodern::is_game_started()) {
                continue;
            }
            const uint32_t frame = read_u32(rdram, kGameFrameCount);
            const long long ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
            bool any = false;
            for (size_t i = 0; i < kPauseWatchCount; i++) {
                const uint8_t v = read_u8(rdram, kPauseWatch[i]);
                if (have && v != last[i] && logged[i] < 200) {   // a busy byte isn't a pause flag
                    probe_log("watch %08X %u->%u frame %u t=%lldms", kPauseWatch[i], last[i], v, frame, ms);
                    logged[i]++;
                    any = true;
                }
                last[i] = v;
            }
            if (any) {
                std::fflush(stderr);
            }
            have = true;
        }
    }

    void probe_thread() {
        uint32_t last_mode = 0xFFFFFFFFu;
        while (true) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            uint8_t* rdram = g_rdram.load();
            // 0.9.60: only while the game runs. On 25 Nov this thread crashed (SIGSEGV) reading
            // RAM while Android's screen recorder had the game stopped.
            if (rdram == nullptr || !ultramodern::is_game_started()) {
                continue;
            }
            const uint32_t mode = read_u32(rdram, kGameMode);
            if (mode != last_mode) {
                probe_log("game mode %u -> %u (frame %u)",
                    last_mode, mode, read_u32(rdram, kGameFrameCount));
                std::fflush(stderr);
                last_mode = mode;
            }
            if (!g_probe_enabled.load() || !ultramodern::is_game_started()) {
                continue;
            }
            std::lock_guard lock{ g_probe_mutex };
            probe_sample_locked(rdram);
        }
    }

    void start_probe() {
        if (!g_probe_running.exchange(true)) {
            std::thread([] {
                pthread_setname_np(pthread_self(), "BT probe");
                probe_thread();
            }).detach();
            // The pause watch (pause_watch_thread) found its flags on 13 Nov (0.9.3) and isn't
            // started any more: it woke every 16 ms and logged thousands of lines.
        }
    }
}

// RDRAM while the game is running, else null (for android/jni/map_render.cpp).
extern "C" uint8_t* bt_android_running_rdram() {
    return running_rdram();
}

// Called by RecompFrontend's renderer setup (Android patch) with the game's RDRAM.
extern "C" void bt_android_set_rdram(uint8_t* rdram) {
    g_rdram.store(rdram);
    start_probe();
}

extern "C" {

// The game's frame counter, or -1 before the game runs.
JNIEXPORT jint JNICALL
Java_io_github_bownz_btrecomp_GameState_nativeFrameCount(JNIEnv*, jclass) {
    uint8_t* rdram = g_rdram.load();
    if (rdram == nullptr || !ultramodern::is_game_started()) {
        return -1;
    }
    return static_cast<jint>(read_u32(rdram, kGameFrameCount) & 0x7FFFFFFF);
}

// Frames RT64 has shown on screen (rt64-android.patch), for Show FPS; -1 before the game runs.
extern "C" uint32_t rt64_android_presented_frames();

JNIEXPORT jint JNICALL
Java_io_github_bownz_btrecomp_GameState_nativePresentedFrames(JNIEnv*, jclass) {
    if (running_rdram() == nullptr) {
        return -1;
    }
    return static_cast<jint>(rt64_android_presented_frames() & 0x7FFFFFFF);
}

// Banjo's position and facing into out[0..3] (x, y, z, degrees; facing NaN when unknown);
// returns the map id, or -1 when the game isn't running.
JNIEXPORT jint JNICALL
Java_io_github_bownz_btrecomp_GameState_nativePlayer(JNIEnv* env, jclass, jfloatArray out) {
    uint8_t* rdram = running_rdram();
    if (rdram == nullptr || out == nullptr || env->GetArrayLength(out) < 4) {
        return -1;
    }
    jfloat p[4];
    for (int i = 0; i < 3; i++) {
        p[i] = read_f32(rdram, kPlayerPosition + 4 * i);
        if (!std::isfinite(p[i]) || std::fabs(p[i]) > 100000.0f) {
            return -1;
        }
    }
    p[3] = NAN;
    const uint32_t slot = read_u32(rdram, kPlayerStateSlotTable);
    if (slot >= 0x80000000u && slot < 0x80800000u - kPlayerYawOffset - 4) {
        const float yaw = read_f32(rdram, slot + kPlayerYawOffset);
        if (std::isfinite(yaw) && yaw >= -720.0f && yaw <= 720.0f) {
            p[3] = yaw;
        }
    }
    env->SetFloatArrayRegion(out, 0, 4, p);
    return read_u16(rdram, kMapId);
}

// An id for the current area's collision data (its address), or 0 when there's none; the
// bottom screen rebuilds its map when this changes.
JNIEXPORT jint JNICALL
Java_io_github_bownz_btrecomp_GameState_nativeMapGeometryId(JNIEnv*, jclass) {
    uint8_t* rdram = running_rdram();
    if (rdram == nullptr) {
        return 0;
    }
    const uint32_t collision = read_u32(rdram, kMapCollisionPtr);
    const uint32_t vertices = read_u32(rdram, kMapVerticesPtr);
    if (collision < 0x80000000u || collision >= 0x80800000u || vertices < 0x80000000u || vertices >= 0x80800000u) {
        return 0;
    }
    return static_cast<jint>(collision ^ (vertices << 1));
}

// Where Banjo entered the current area into out[0..2]; false when the game isn't running.
JNIEXPORT jboolean JNICALL
Java_io_github_bownz_btrecomp_GameState_nativeEntryPoint(JNIEnv* env, jclass, jfloatArray out) {
    uint8_t* rdram = running_rdram();
    if (rdram == nullptr || out == nullptr || env->GetArrayLength(out) < 3) {
        return JNI_FALSE;
    }
    jfloat p[3];
    for (int i = 0; i < 3; i++) {
        p[i] = read_f32(rdram, kEntryPoint + 4 * i);
        if (!std::isfinite(p[i]) || std::fabs(p[i]) > 100000.0f) {
            return JNI_FALSE;
        }
    }
    env->SetFloatArrayRegion(out, 0, 3, p);
    return JNI_TRUE;
}

// Whether the game has started (the launcher is done).
JNIEXPORT jboolean JNICALL
Java_io_github_bownz_btrecomp_GameState_nativeGameRunning(JNIEnv*, jclass) {
    return running_rdram() != nullptr ? JNI_TRUE : JNI_FALSE;
}

// The calling thread runs at normal priority on the faster cores (all but the slowest
// cluster): drawing the maps before the game starts, when nothing else needs them.
JNIEXPORT void JNICALL
Java_io_github_bownz_btrecomp_GameState_nativeFastThread(JNIEnv*, jclass) {
    setpriority(PRIO_PROCESS, 0, 0);
    const long count = sysconf(_SC_NPROCESSORS_CONF);
    if (count <= 1 || count > CPU_SETSIZE) return;
    std::vector<long> maxFreq(static_cast<size_t>(count), 0);
    long slowest = 0;
    for (long i = 0; i < count; i++) {
        std::ifstream f("/sys/devices/system/cpu/cpu" + std::to_string(i) + "/cpufreq/cpuinfo_max_freq");
        long khz = 0;
        if (f >> khz) {
            maxFreq[static_cast<size_t>(i)] = khz;
            slowest = slowest == 0 ? khz : std::min(slowest, khz);
        }
    }
    cpu_set_t set;
    CPU_ZERO(&set);
    int chosen = 0;
    for (long i = 0; i < count; i++) {
        if (slowest == 0 || maxFreq[static_cast<size_t>(i)] > slowest) {
            CPU_SET(i, &set);
            chosen++;
        }
    }
    if (chosen == 0) {   // all alike: any core
        for (long i = 0; i < count; i++) CPU_SET(i, &set);
    }
    sched_setaffinity(0, sizeof(set), &set);
}

// Called first on the app's own background threads (the bottom screen's map builders): run
// them on the slowest cores at the lowest priority, so building a map never takes a fast core
// from the game or the renderer (13 Nov: frame drops at 60 FPS lined up with map builds).
JNIEXPORT void JNICALL
Java_io_github_bownz_btrecomp_GameState_nativeBackgroundThread(JNIEnv*, jclass) {
    setpriority(PRIO_PROCESS, 0, 19);
    const long count = sysconf(_SC_NPROCESSORS_CONF);
    if (count <= 1 || count > CPU_SETSIZE) return;
    std::vector<long> maxFreq(static_cast<size_t>(count), 0);
    long slowest = 0;
    for (long i = 0; i < count; i++) {
        std::ifstream f("/sys/devices/system/cpu/cpu" + std::to_string(i) + "/cpufreq/cpuinfo_max_freq");
        long khz = 0;
        if (f >> khz) {
            maxFreq[static_cast<size_t>(i)] = khz;
            slowest = slowest == 0 ? khz : std::min(slowest, khz);
        }
    }
    if (slowest == 0) return;
    cpu_set_t set;
    CPU_ZERO(&set);
    int chosen = 0;
    for (long i = 0; i < count; i++) {
        if (maxFreq[static_cast<size_t>(i)] == slowest) {
            CPU_SET(i, &set);
            chosen++;
        }
    }
    if (chosen > 0 && chosen < count) sched_setaffinity(0, sizeof(set), &set);
}

// Whether the game is on its title screen or file select (live session, 13 Nov: map ids 0x18B
// and 0x158 there, Banjo at exactly (0, 0, 0)). The bottom screen shows
// no map then (it used to draw the area of the demo running behind the title).
JNIEXPORT jboolean JNICALL
Java_io_github_bownz_btrecomp_GameState_nativeOnMenu(JNIEnv*, jclass) {
    uint8_t* rdram = running_rdram();
    if (rdram == nullptr) return JNI_FALSE;
    const uint16_t map = read_u16(rdram, kMapId);
    if (map == 0x18B || map == 0x158) return JNI_TRUE;
    const bool origin = read_f32(rdram, kPlayerPosition) == 0.0f && read_f32(rdram, kPlayerPosition + 4) == 0.0f &&
        read_f32(rdram, kPlayerPosition + 8) == 0.0f;
    return origin ? JNI_TRUE : JNI_FALSE;
}

// Whether a cutscene is playing (see is_cutscene).
JNIEXPORT jboolean JNICALL
Java_io_github_bownz_btrecomp_GameState_nativeCutscene(JNIEnv*, jclass) {
    uint8_t* rdram = running_rdram();
    return rdram != nullptr && is_cutscene(rdram) ? JNI_TRUE : JNI_FALSE;
}

// Whether the game is paused (see is_paused).
JNIEXPORT jboolean JNICALL
Java_io_github_bownz_btrecomp_GameState_nativePaused(JNIEnv*, jclass) {
    uint8_t* rdram = running_rdram();
    if (rdram == nullptr) {
        return JNI_FALSE;
    }
    return is_paused(rdram) ? JNI_TRUE : JNI_FALSE;
}

// The probe's change counter on or off (0.9.114: glitch reports turn it off again; it only matters
// for the Mark button's "what changed since the last Mark").
JNIEXPORT void JNICALL
Java_io_github_bownz_btrecomp_GameState_nativeProbeSampling(JNIEnv*, jclass, jboolean on) {
    g_probe_enabled.store(on == JNI_TRUE);
}

// Mark on the bottom screen: logs what changed since the previous Mark, then starts over.
JNIEXPORT jint JNICALL
Java_io_github_bownz_btrecomp_GameState_nativeProbeMark(JNIEnv* env, jclass, jstring dir) {
    uint8_t* rdram = g_rdram.load();
    if (rdram == nullptr) {
        return -1;
    }
    std::lock_guard lock{ g_probe_mutex };
    const int mark = ++g_marks;
    g_probe_enabled.store(true);
    if (dir != nullptr) {
        const char* chars = env->GetStringUTFChars(dir, nullptr);
        g_snapshot_dir = chars != nullptr ? chars : "";
        if (chars != nullptr) {
            env->ReleaseStringUTFChars(dir, chars);
        }
    }
    if (!g_snapshot_dir.empty()) {
        if (!g_snapshot_cleared) {
            snapshot_clear_locked(g_snapshot_dir);
            g_snapshot_cleared = true;
        }
        snapshot_save(g_snapshot_dir, mark, std::vector<uint8_t>(rdram, rdram + kRdramSize),
            read_u32(rdram, kGameMode), read_u32(rdram, kGameFrameCount));
    }
    if (g_prev.size() == kRdramSize) {
        probe_sample_locked(rdram);
        probe_report_locked(rdram, mark);
    } else {
        probe_log("MARK %d: start", mark);
        std::fflush(stderr);
    }
    probe_reset_locked(rdram);
    return mark;
}

// A glitch report's snapshot only (0.9.117): the copy is taken here, compressed on a background
// thread, and none of the probe's 8 MB comparisons and reports run (they're for the Mark button).
JNIEXPORT jint JNICALL
Java_io_github_bownz_btrecomp_GameState_nativeSnapshot(JNIEnv* env, jclass, jstring dir) {
    uint8_t* rdram = g_rdram.load();
    if (rdram == nullptr || dir == nullptr) {
        return -1;
    }
    std::lock_guard lock{ g_probe_mutex };
    const int mark = ++g_marks;
    const char* chars = env->GetStringUTFChars(dir, nullptr);
    g_snapshot_dir = chars != nullptr ? chars : "";
    if (chars != nullptr) {
        env->ReleaseStringUTFChars(dir, chars);
    }
    if (g_snapshot_dir.empty()) {
        return -1;
    }
    if (!g_snapshot_cleared) {
        snapshot_clear_locked(g_snapshot_dir);
        g_snapshot_cleared = true;
    }
    snapshot_save(g_snapshot_dir, mark, std::vector<uint8_t>(rdram, rdram + kRdramSize),
        read_u32(rdram, kGameMode), read_u32(rdram, kGameFrameCount));
    return mark;
}

} // extern "C"

// One line of the game's state for the live debug log (perf_monitor.cpp): game frame counter,
// game mode, map id, Banjo's position, pause. False before the game runs.
extern "C" bool bt_android_live_state(char* buf, size_t size, uint32_t* frames) {
    uint8_t* rdram = running_rdram();
    if (rdram == nullptr || size == 0) {
        return false;
    }
    *frames = read_u32(rdram, kGameFrameCount);
    const bool paused = is_paused(rdram);
    snprintf(buf, size, "mode 0x%X map 0x%X pos %.0f,%.0f,%.0f cam %.0f%s%s",
        read_u32(rdram, kGameMode), read_u16(rdram, kMapId),
        read_f32(rdram, kPlayerPosition), read_f32(rdram, kPlayerPosition + 4), read_f32(rdram, kPlayerPosition + 8),
        read_f32(rdram, 0x8012CEACu), paused ? " paused" : "", is_cutscene(rdram) ? " cutscene" : "");
    return true;
}

// For the slowdown recorder (perf_monitor.cpp, every second): the game frame counter, the map,
// and whether the second shouldn't count (paused, a cutscene, the title screen or file select).
// False before the game runs.
extern "C" bool bt_android_game_brief(uint32_t* frames, int* map, bool* idle) {
    uint8_t* rdram = running_rdram();
    if (rdram == nullptr) {
        return false;
    }
    *frames = read_u32(rdram, kGameFrameCount);
    const uint16_t id = read_u16(rdram, kMapId);
    *map = id;
    const bool on_menu = id == 0x18B || id == 0x158;
    *idle = is_paused(rdram) || is_cutscene(rdram) || on_menu;
    return true;
}

// RT64 (Video > Frame Copy: Smart): whether the game may read its own picture back from memory
// this frame, so every frame is copied: paused (the pause screen's background), menus,
// cutscenes, and while Start is held (the frame before the pause screen opens).
extern "C" uint16_t bt_android_last_n64_buttons();
extern "C" bool bt_android_frame_copy_needed() {
    uint8_t* rdram = running_rdram();
    if (rdram == nullptr) {
        return true;
    }
    const uint16_t id = read_u16(rdram, kMapId);
    if (id == 0x18B || id == 0x158) {
        return true;
    }
    if (is_paused(rdram) || is_cutscene(rdram)) {
        return true;
    }
    return (bt_android_last_n64_buttons() & 0x1000) != 0;   // Start
}
