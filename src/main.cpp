// Native front-end for the Banjo-Tooie recompilation.
//
// Ported from BanjoRecomp's main.cpp to N64ModernRuntime's single-struct
// `recomp::start(const recomp::Configuration&)` entry point. The overlay
// syscall subsystem lives in recomp_api.cpp; the recompiled functions and
// their overlay table come from RecompiledFuncs/.

#include <array>
#include <cinttypes>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <stdexcept>
#include <vector>

#include "nfd.h"

#include "ultramodern/ultra64.h"
#include "ultramodern/ultramodern.hpp"
#include "ultramodern/config.hpp"
#include "ultramodern/renderer_context.hpp"

#define SDL_MAIN_HANDLED
#ifdef _WIN32
#include "SDL.h"
#include "SDL_syswm.h"
#else
#include "SDL2/SDL.h"
#include "SDL2/SDL_syswm.h"
#undef None
#undef Status
#undef LockMask
#undef ControlMask
#undef Success
#undef Always
#endif

#include "recompui/recompui.h"
#include "recompui/program_config.h"
#include "recompui/renderer.h"
#include "recompui/config.h"
#include "util/file.h"
#include "recompinput/input_events.h"
#include "recompinput/recompinput.h"
#include "recompinput/profiles.h"
#include "recompinput/players.h"

#include "librecomp/game.hpp"
#include "librecomp/mods.hpp"
#ifdef __ANDROID__
#include <android/log.h>
extern "C" void bt_android_note_n64_buttons(uint16_t buttons);   // android/jni/touch_controller.cpp
extern "C" int bt_analog_camera_stick(float* x, float* y, int* sensitivity);   // src/android_config.cpp
#endif
#include "librecomp/rsp.hpp"

#include "funcs.h"
#include "register_overlays.hpp"
#include "rom_decompression.hpp"
#include "tooie_visibility.hpp"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <Windows.h>
#include <timeapi.h>
#endif

#if defined(__ANDROID__)
#include <algorithm>
#include <atomic>
#include <chrono>
#include <mutex>
#include <thread>
#include "../android/jni/gpu_driver.h"
#include "android_config.hpp"
// android/jni/gpu_driver.cpp and perf_monitor.cpp.
extern "C" void bt_android_watch_quit();
extern "C" void bt_android_start_perf_monitor();
extern "C" int bt_android_app_in_foreground();
#endif

// The release workflow stamps the version it is publishing into the binary
// (CMakeLists.txt turns the BT_VERSION environment variable into this define),
// so the launcher's version label -- and any bug report that quotes it --
// identifies the build. A local build keeps the default.
//
// The string must stay MAJOR.MINOR.PATCH, optionally followed by `+suffix` or
// `-suffix`: it is parsed by recomp::Version::from_string, which rejects
// anything else and takes the process down with "Invalid version string".
#ifdef BT_VERSION
const std::string version_string = BT_VERSION;
#else
const std::string version_string = "1.0.0";
#endif

SDL_Window* window = nullptr;

void exit_error(const char* str, const char* arg) {
    std::fprintf(stderr, str, arg);
    std::fflush(stderr);
    std::exit(EXIT_FAILURE);
}

// --- Graphics / window -----------------------------------------------------

ultramodern::gfx_callbacks_t::gfx_data_t create_gfx() {
    std::fprintf(stderr, "[tooie] create_gfx enter\n"); std::fflush(stderr);
    SDL_SetHint(SDL_HINT_WINDOWS_DPI_AWARENESS, "permonitorv2");
    SDL_SetHint(SDL_HINT_GAMECONTROLLER_USE_BUTTON_LABELS, "0");
    SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI_PS4_RUMBLE, "1");
    SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI_PS5_RUMBLE, "1");
    SDL_SetHint(SDL_HINT_MOUSE_FOCUS_CLICKTHROUGH, "1");
    SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");

    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMECONTROLLER | SDL_INIT_JOYSTICK |
                 SDL_INIT_HAPTIC) > 0) {
        exit_error("Failed to initialize SDL2: %s\n", SDL_GetError());
    }

#if defined(__ANDROID__)
    // A crash while the game closes shouldn't be offered as a crash report (gpu_driver.cpp).
    bt_android_watch_quit();
    // Where frame time goes, every 5 seconds in the log (android/jni/perf_monitor.cpp).
    bt_android_start_perf_monitor();
#endif

    std::fprintf(stderr, "[tooie] create_gfx done\n"); std::fflush(stderr);
    return {};
}

ultramodern::renderer::WindowHandle create_window(
    ultramodern::gfx_callbacks_t::gfx_data_t) {
    std::fprintf(stderr, "[tooie] create_window enter\n"); std::fflush(stderr);
    uint32_t flags = SDL_WINDOW_RESIZABLE;

#if defined(__APPLE__)
    flags |= SDL_WINDOW_METAL;
#elif defined(RT64_SDL_WINDOW_VULKAN)
    flags |= SDL_WINDOW_VULKAN;
#endif

    window = SDL_CreateWindow("Banjo-Tooie: Recompiled",
                              SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
                              1600, 900, flags);
    if (window == nullptr) {
        exit_error("Failed to create window: %s\n", SDL_GetError());
    }
    std::fprintf(stderr, "[tooie] create_window created\n"); std::fflush(stderr);

    tooie::visibility::update_display_size(1600, 900);

    SDL_SysWMinfo wm_info;
    SDL_VERSION(&wm_info.version);
    SDL_GetWindowWMInfo(window, &wm_info);

#if defined(_WIN32)
    return ultramodern::renderer::WindowHandle{
        wm_info.info.win.window, GetCurrentThreadId()};
#elif defined(__linux__) || defined(__ANDROID__)
    return ultramodern::renderer::WindowHandle{window};
#elif defined(__APPLE__)
    return ultramodern::renderer::WindowHandle{wm_info.info.cocoa.window};
#else
    return ultramodern::renderer::WindowHandle{window};
#endif
}

void update_gfx(void*) {
    static int count = 0;
    if (count < 5) {
        std::fprintf(stderr, "[tooie] update_gfx call %d enter\n", count);
        std::fflush(stderr);
    }
    recompinput::handle_events();
    int width = 0, height = 0;
    SDL_GetWindowSize(window, &width, &height);
    tooie::visibility::update_display_size(width, height);
    if (count < 5) {
        std::fprintf(stderr, "[tooie] update_gfx call %d done\n", count);
        std::fflush(stderr);
        count++;
    }
}

// --- Audio -----------------------------------------------------------------

static SDL_AudioCVT audio_convert;
static SDL_AudioDeviceID audio_device = 0;

#if defined(__ANDROID__)
// Audio watchdog (Android). Android's audio output can stop for good after a headphone or
// Bluetooth change, a call or another interruption: the game keeps queueing sound but none
// plays. A thread checks twice a second and reopens the output device when it isn't playing
// or its queue never drains. It also logs when the game itself stops sending sound.
// The mutex guards audio_device against the reopen.
static std::recursive_mutex audio_device_mutex;
static std::atomic<uint64_t> audio_last_queued_ms{ 0 };   // when the game last queued sound
static SDL_AudioSpec audio_spec_desired{};
static void start_audio_watchdog();
#define BT_AUDIO_LOCK std::lock_guard<std::recursive_mutex> audio_lock_{ audio_device_mutex }
#else
#define BT_AUDIO_LOCK do { } while (0)
#endif

static uint32_t sample_rate = 48000;
static uint32_t output_sample_rate = 48000;

constexpr uint32_t input_channels = 2;
static uint32_t output_channels = 2;

constexpr uint32_t duplicated_input_frames = 4;
static uint32_t discarded_output_frames = 0;

constexpr uint32_t bytes_per_frame = input_channels * sizeof(float);

void queue_samples(int16_t* audio_data, size_t sample_count) {
    static std::vector<float> swap_buffer;
    static std::array<float, duplicated_input_frames * input_channels>
        duplicated_sample_buffer;

    size_t resampled_sample_count =
        sample_count + duplicated_input_frames * input_channels;
    size_t max_sample_count =
        std::max(resampled_sample_count,
                 resampled_sample_count * audio_convert.len_mult);
    if (max_sample_count > swap_buffer.size()) {
        swap_buffer.resize(max_sample_count);
    }

    for (size_t i = 0; i < duplicated_input_frames * input_channels; i++) {
        swap_buffer[i] = duplicated_sample_buffer[i];
    }

    for (size_t i = 0; i < sample_count; i += input_channels) {
        swap_buffer[i + 0 + duplicated_input_frames * input_channels] =
            audio_data[i + 1] * (0.5f / 32768.0f);
        swap_buffer[i + 1 + duplicated_input_frames * input_channels] =
            audio_data[i + 0] * (0.5f / 32768.0f);
    }

    if (sample_count <= duplicated_input_frames * input_channels) {
        return;
    }

    for (size_t i = 0; i < duplicated_input_frames * input_channels; i++) {
        duplicated_sample_buffer[i] = swap_buffer[i + sample_count];
    }

    audio_convert.buf = reinterpret_cast<Uint8*>(swap_buffer.data());
    audio_convert.len =
        (sample_count + duplicated_input_frames * input_channels) *
        sizeof(swap_buffer[0]);

    if (SDL_ConvertAudio(&audio_convert) < 0) {
        std::fprintf(stderr, "Error using SDL audio converter: %s\n",
                     SDL_GetError());
        return;
    }

    BT_AUDIO_LOCK;
#if defined(__ANDROID__)
    audio_last_queued_ms.store(SDL_GetTicks64(), std::memory_order_relaxed);
#endif
    const uint64_t cur_queued_microseconds =
        static_cast<uint64_t>(SDL_GetQueuedAudioSize(audio_device)) /
        bytes_per_frame * 1000000 / sample_rate;
    uint32_t num_bytes_to_queue =
        audio_convert.len_cvt -
        output_channels * discarded_output_frames * sizeof(swap_buffer[0]);
    float* samples_to_queue =
        swap_buffer.data() + output_channels * discarded_output_frames / 2;

#if defined(__ANDROID__)
    // Android output drains in bursts, so the queue naturally swings by over 100 ms; trimming
    // at 100 ms (the desktop value) dropped ~20% of chunks on an AYN Thor and garbled audio.
    const uint32_t skip_factor = cur_queued_microseconds / 300000;
#else
    const uint32_t skip_factor = cur_queued_microseconds / 100000;
#endif
    if (skip_factor != 0) {
        const uint32_t skip_ratio = 1 << skip_factor;
        num_bytes_to_queue /= skip_ratio;
        for (size_t i = 0;
             i < num_bytes_to_queue / (output_channels * sizeof(swap_buffer[0]));
             i++) {
            samples_to_queue[2 * i + 0] = samples_to_queue[2 * skip_ratio * i + 0];
            samples_to_queue[2 * i + 1] = samples_to_queue[2 * skip_ratio * i + 1];
        }
    }

    SDL_QueueAudio(audio_device, samples_to_queue, num_bytes_to_queue);

#if defined(__ANDROID__)
    // Diagnostics: every 5 s, log how much audio the game generated compared to real time
    // and how full the output queue ran. Below ~100% means the game is running slower than
    // the N64 would, so the speaker runs dry and audio breaks up.
    {
        static uint64_t window_start_ms = 0;
        static uint64_t produced_frames = 0;
        static uint32_t chunks = 0, skipped_chunks = 0;
        static uint64_t min_queued_us = UINT64_MAX, max_queued_us = 0;

        const uint64_t now_ms = SDL_GetTicks64();
        if (window_start_ms == 0) {
            window_start_ms = now_ms;
        }
        produced_frames += sample_count / input_channels;
        chunks++;
        if (skip_factor != 0) {
            skipped_chunks++;
        }
        min_queued_us = std::min(min_queued_us, cur_queued_microseconds);
        max_queued_us = std::max(max_queued_us, cur_queued_microseconds);

        const uint64_t elapsed_ms = now_ms - window_start_ms;
        if (elapsed_ms >= 5000) {
            const double expected_frames = double(sample_rate) * double(elapsed_ms) / 1000.0;
            std::printf("Audio stats: game produced %.0f%% of real time (%u Hz), %u chunks, %u trimmed, queue %llu-%llu ms\n",
                100.0 * double(produced_frames) / expected_frames, sample_rate, chunks, skipped_chunks,
                (unsigned long long)(min_queued_us / 1000), (unsigned long long)(max_queued_us / 1000));
            window_start_ms = now_ms;
            produced_frames = 0;
            chunks = skipped_chunks = 0;
            min_queued_us = UINT64_MAX;
            max_queued_us = 0;
        }
    }
#endif
}

size_t get_frames_remaining() {
    constexpr float buffer_offset_frames = 1.0f;
    uint64_t buffered_byte_count;
    {
        BT_AUDIO_LOCK;
        buffered_byte_count = SDL_GetQueuedAudioSize(audio_device);
    }

    buffered_byte_count =
        buffered_byte_count * 2 * sample_rate / output_sample_rate /
        output_channels;

    const uint32_t frames_per_vi = (sample_rate / 60);
    if (buffered_byte_count >
        (buffer_offset_frames * bytes_per_frame * frames_per_vi)) {
        buffered_byte_count -=
            (buffer_offset_frames * bytes_per_frame * frames_per_vi);
    } else {
        buffered_byte_count = 0;
    }
    return static_cast<size_t>(buffered_byte_count / bytes_per_frame);
}

void update_audio_converter() {
    if (SDL_BuildAudioCVT(&audio_convert, AUDIO_F32, input_channels,
                          sample_rate, AUDIO_F32, output_channels,
                          output_sample_rate) < 0) {
        std::fprintf(stderr, "Error creating SDL audio converter: %s\n",
                     SDL_GetError());
        throw std::runtime_error("Error creating SDL audio converter");
    }
    discarded_output_frames =
        duplicated_input_frames * output_sample_rate / sample_rate;
}

void set_frequency(uint32_t freq) {
    sample_rate = freq;
    update_audio_converter();
}

bool reset_audio(uint32_t output_freq) {
    SDL_AudioSpec spec_desired{};
    spec_desired.freq = static_cast<int>(output_freq);
    spec_desired.format = AUDIO_F32;
    spec_desired.channels = static_cast<Uint8>(output_channels);
#if defined(__ANDROID__)
    spec_desired.samples = 0x400; // ~21 ms: Android audio needs more headroom than desktop to avoid underruns
#else
    spec_desired.samples = 0x100;
#endif
    spec_desired.callback = nullptr;
    spec_desired.userdata = nullptr;

    BT_AUDIO_LOCK;
#if defined(__ANDROID__)
    audio_spec_desired = spec_desired;
#endif
    audio_device =
        SDL_OpenAudioDevice(nullptr, false, &spec_desired, nullptr, 0);
    if (audio_device == 0) {
        std::fprintf(stderr, "Error opening audio device: %s\n",
                     SDL_GetError());
        return false;
    }

    SDL_PauseAudioDevice(audio_device, 0);
    output_sample_rate = output_freq;
    update_audio_converter();
#if defined(__ANDROID__)
    start_audio_watchdog();
#endif
    return true;
}

#if defined(__ANDROID__)
static void audio_watchdog_thread() {
    constexpr uint64_t check_ms = 500;
    constexpr uint64_t stuck_queue_ms = 350;      // the queue never drained below this...
    constexpr uint64_t stuck_window_ms = 2000;    // ...for this long: the output isn't playing
    constexpr uint64_t not_playing_ms = 1000;     // device reports not playing for this long
    constexpr uint64_t resume_grace_ms = 2000;    // after coming back from the background
    constexpr uint64_t reopen_gap_ms = 5000;      // at most one reopen per this long
    constexpr uint64_t game_silent_ms = 3000;     // the game sent no sound for this long

    uint64_t window_start = 0, min_queued_ms = UINT64_MAX, not_playing_since = 0, last_reopen = 0;
    uint64_t foreground_since = SDL_GetTicks64();
    bool was_foreground = true, logged_game_silent = false;
    int reopens = 0;

    while (true) {
        std::this_thread::sleep_for(std::chrono::milliseconds(check_ms));
        const uint64_t now = SDL_GetTicks64();
        const bool foreground = bt_android_app_in_foreground() != 0;
        if (foreground && !was_foreground) {
            foreground_since = now;
        }
        was_foreground = foreground;
        if (!foreground || now - foreground_since < resume_grace_ms) {
            // Android pauses audio in the background on purpose; start over once back.
            window_start = 0;
            min_queued_ms = UINT64_MAX;
            not_playing_since = 0;
            continue;
        }

        const uint64_t last_queued = audio_last_queued_ms.load(std::memory_order_relaxed);
        const bool game_sending = last_queued != 0 && now - last_queued < 1000;

        // The game stopped sending sound: nothing to reopen, but say so in the log.
        if (last_queued != 0 && now - last_queued >= game_silent_ms && ultramodern::is_game_started()) {
            if (!logged_game_silent) {
                logged_game_silent = true;
                std::printf("Audio watchdog: the game hasn't sent any sound for %llu ms (the output device is fine; "
                    "the game's own audio stopped)\n", (unsigned long long)(now - last_queued));
                std::fflush(stdout);
            }
        } else if (game_sending && logged_game_silent) {
            logged_game_silent = false;
            std::printf("Audio watchdog: the game is sending sound again\n");
            std::fflush(stdout);
        }

        SDL_AudioStatus status;
        uint64_t queued_ms;
        {
            BT_AUDIO_LOCK;
            if (audio_device == 0) {
                status = SDL_AUDIO_STOPPED;   // a reopen failed: keep trying
                queued_ms = 0;
            } else {
                status = SDL_GetAudioDeviceStatus(audio_device);
                queued_ms = uint64_t(SDL_GetQueuedAudioSize(audio_device)) / (output_channels * sizeof(float)) * 1000 / std::max(output_sample_rate, 1u);
            }
        }

        // Not playing (stopped or paused) while the app is in front.
        if (status != SDL_AUDIO_PLAYING) {
            if (not_playing_since == 0) {
                not_playing_since = now;
            }
        } else {
            not_playing_since = 0;
        }
        // The queue should keep draining; if it never gets low while the game fills it, the
        // output has stalled.
        if (window_start == 0) {
            window_start = now;
            min_queued_ms = queued_ms;
        } else {
            min_queued_ms = std::min(min_queued_ms, queued_ms);
        }
        bool stuck = false;
        if (now - window_start >= stuck_window_ms) {
            stuck = game_sending && min_queued_ms >= stuck_queue_ms;
            window_start = now;
            min_queued_ms = queued_ms;
        }
        const bool dead = not_playing_since != 0 && now - not_playing_since >= not_playing_ms;
        if (!(stuck || dead) || now - last_reopen < reopen_gap_ms) {
            continue;
        }

        // Reopen the output device.
        last_reopen = now;
        BT_AUDIO_LOCK;
        SDL_CloseAudioDevice(audio_device);
        SDL_AudioSpec spec = audio_spec_desired;
        SDL_AudioDeviceID device = SDL_OpenAudioDevice(nullptr, false, &spec, nullptr, 0);
        reopens++;
        if (device == 0) {
            audio_device = 0;
            std::printf("Audio watchdog: output %s (queue %llu ms); reopening failed: %s (will retry)\n",
                dead ? "stopped" : "stuck", (unsigned long long)queued_ms, SDL_GetError());
            // audio_device stays 0 until a reopen works; try again shortly.
            not_playing_since = now - not_playing_ms;
        } else {
            audio_device = device;
            SDL_PauseAudioDevice(audio_device, 0);
            update_audio_converter();
            std::printf("Audio watchdog: output %s (status %d, queue %llu ms); reopened the audio device (%d so far)\n",
                dead ? "stopped" : "stuck", int(status), (unsigned long long)queued_ms, reopens);
            not_playing_since = 0;
        }
        std::fflush(stdout);
        window_start = 0;
        min_queued_ms = UINT64_MAX;
    }
}

static void start_audio_watchdog() {
    static std::once_flag started;
    std::call_once(started, []() {
        std::thread(audio_watchdog_thread).detach();
    });
}
#endif

// --- Input -----------------------------------------------------------------

ultramodern::input::connected_device_info_t get_connected_device_info(
    int controller_num) {
    if (recompinput::players::is_single_player_mode() ||
        recompinput::players::get_player_is_assigned(controller_num)) {
        return ultramodern::input::connected_device_info_t{
            .connected_device = ultramodern::input::Device::Controller,
            .connected_pak = ultramodern::input::Pak::RumblePak,
        };
    }

    return ultramodern::input::connected_device_info_t{
        .connected_device = ultramodern::input::Device::None,
        .connected_pak = ultramodern::input::Pak::None,
    };
}

// --- RSP microcode ---------------------------------------------------------

extern RspUcodeFunc n_aspMain;

RspUcodeFunc* get_rsp_microcode(const OSTask* task) {
    switch (task->t.type) {
        case M_AUDTASK:
            return n_aspMain;
        default:
            std::fprintf(stderr, "Unknown task type: %" PRIu32 "\n",
                         static_cast<uint32_t>(task->t.type));
            return nullptr;
    }
}

// --- Game entry ------------------------------------------------------------

gpr get_entrypoint_address();

std::vector<recomp::GameEntry> supported_games = {
    {
        .rom_hash = 0x00F70DE5F2D70EA2ULL,
        .internal_name = "BANJO TOOIE",
        .display_name = "Banjo-Tooie (USA)",
        .game_id = u8"bt.n64.us.1.0",
        .mod_game_id = "bt",
        .save_type = recomp::SaveType::Eep16k,
        .thumbnail_bytes = std::span<const char>{},
        .is_enabled = false,
        .decompression_routine = tooie::decompress_tooie,
        .has_compressed_code = true,
        .entrypoint_address = get_entrypoint_address(),
        .entrypoint = recomp_entrypoint,
    },
};

void initialize_config() {
    const std::filesystem::path recomp_dir =
        recompui::file::get_app_folder_path();
    if (!recomp_dir.empty()) {
        std::filesystem::create_directories(recomp_dir);
    }

    recompui::config::GeneralTabOptions general_options{};
#if defined(__ANDROID__)
    bt::android::initialize_config(general_options);
#else
    recompui::config::create_general_tab(general_options);
    recompui::config::create_graphics_tab();
    recompui::config::create_controls_tab();
    recompui::config::create_sound_tab();
    recompui::config::create_mods_tab();
#endif
    recompui::config::finalize();
#if defined(__ANDROID__)
    bt::android::after_config_loaded();
#endif
}

// The launcher wallpaper.
//
// ⚠ recompui's render interface does NOT read image files. Its
// `RenderInterface::LoadTexture` (recompui/src/renderer/ui_renderer.cpp) looks
// the source up in `image_from_bytes_map`, which is only ever populated by
// `queue_image_from_bytes_file` / `queue_image_from_bytes_rgba32`, and for an
// unknown source it returns a **1x1 transparent texture and reports success**.
// So any `<img src="assets/menu.png">` or `decorator: image( assets/menu.png )`
// renders nothing at all, silently, with no log line. This is the same
// mechanism the launcher thumbnail uses -- BanjoRecomp registers its icon bytes
// under a synthetic name and passes that name as the src.
//
// Two consequences shape the code below:
//   * the bytes must be read and registered by us before the texture is used;
//   * the registered name starts with '?', which makes
//     `RenderManager::LoadTexture` skip `JoinPath` and use the string verbatim.
//     Without that the document path ("assets/") is prepended and the lookup
//     fails.
//
// RmlUi's `<img>` has no `object-fit`, so it would stretch the image to the
// element box. A decorated div with `cover` scales and crops instead, which
// stays correct at any window aspect ratio.
class Wallpaper : public recompui::Element {
protected:
    std::string_view get_type_name() override { return "Wallpaper"; }
public:
    Wallpaper(recompui::ResourceId rid, recompui::Element* parent,
              std::string_view asset, std::string_view registered_name)
        : Element(rid, parent, 0, "div", false) {
        // Read the PNG and hand the bytes to the renderer. This must happen
        // before the decorator is instanced; `LoadTexture` flushes the queue
        // itself, so queueing here is enough.
        const std::string asset_path =
            recompui::file::get_asset_path(std::string(asset).c_str()).string();
        std::ifstream file{asset_path, std::ios::binary};
        if (file) {
            std::vector<char> bytes{std::istreambuf_iterator<char>(file),
                                    std::istreambuf_iterator<char>()};
            if (!bytes.empty()) {
                recompui::queue_image_from_bytes_file(
                    std::string(registered_name), bytes);
            }
        }
        else {
            std::fprintf(stderr, "[tooie] wallpaper: cannot open %s\n",
                         asset_path.c_str());
            std::fflush(stderr);
        }

        // A div has no content, so its auto height is 0 and the decorator would
        // have nothing to paint into. Fill the parent explicitly.
        set_position(recompui::Position::Absolute);
        set_top(0.0f);
        set_left(0.0f);
        set_width(100.0f, recompui::Unit::Percent);
        set_height(100.0f, recompui::Unit::Percent);

        // `set_attribute` is protected in recompui::Element and documented as
        // "use ... in inherited classes ... unless it's necessary" -- this is
        // that case: RmlUi has no typed setter for a decorator, and the inline
        // `style` attribute is the only way to reach one from the port.
        set_attribute("style", "decorator: image( " +
                                   std::string(registered_name) + " cover );");
    }
};

// Registered image name for the wallpaper; the '?' keeps `JoinPath` out of it.
static constexpr const char* kWallpaperImage = "?/tooie/wallpaper";

// Option plates.
//
// The wallpaper is bright and busy, and the theme's stock option look (dim grey
// label on a transparent background, a light grey hover) all but disappears
// against it. Each option instead carries its own dark, mostly-opaque plate, so
// the labels stay legible over any part of the image.
//
// The active plate is a near-opaque dark blue (the theme's PrimaryD) rather
// than the theme's brighter Primary: on a bright wallpaper a bright blue plate
// measures only ~1.9:1 against the image behind it, i.e. *worse* than the idle
// plate, which is backwards for a highlight. Dark blue keeps the luminance
// separation (~4.9:1) while the hue shift still reads as "selected".
static constexpr recompui::Color kOptionPlate{10, 12, 18, 205};
static constexpr recompui::Color kOptionPlateActive{0, 38, 117, 240};
static constexpr recompui::Color kOptionText{245, 245, 245, 255};

void initialize_launcher_menu(recompui::LauncherMenu* menu) {
    constexpr recompui::Color menu_background{0x24, 0x17, 0x0D, 0xFF};
    menu->set_background_color(menu_background);
    menu->set_font_family("LatoLatin");

    // The program name is drawn across the middle of the wallpaper, where it
    // competes with the art for attention and adds nothing the window title does
    // not already say. The option column is the whole menu.
    menu->remove_default_title();

    // Behind the menu: `background_wrapper` is the launcher's first child, so
    // everything created later paints over it. It is also the element
    // `set_launcher_background_svg` fills, so this is the intended slot.
    if (recompui::Element* background = menu->get_background_container()) {
        recompui::get_current_context().create_element<Wallpaper>(
            background, "menu.png", kWallpaperImage);
    }

    const auto& game = supported_games.front();
    auto* game_options = menu->init_game_options_menu(
        game.game_id, game.mod_game_id, game.display_name,
        game.thumbnail_bytes,
        recompui::GameOptionsMenuLayout::Right);
    game_options->add_start_game_or_load_rom_option("Select ROM",
                                                    "Start Game");
    game_options->add_setup_controls_option();
    game_options->add_settings_option();
    game_options->add_mods_option();
    game_options->add_exit_option();

    // `Right` anchors the column to the bottom-right corner of the menu
    // container (right/bottom 24dp, which the container has already inset 24dp
    // from the frame). Narrow it so the buttons read as a column rather than a
    // band.
    game_options->set_width(30.0f, recompui::Unit::Percent);

    for (recompui::GameOption* option : game_options->get_options()) {
        // BanjoRecomp's menu text: family, size and tracking all come from its
        // launcher_animation.cpp (set_font_family("Suplexmentary Comic NC"),
        // label set_font_size(56), set_letter_spacing(4)). The plates have an
        // auto height, so they grow to fit rather than clipping the label.
        option->set_font_family("Suplexmentary Comic NC");
        if (recompui::Label* label = option->get_label()) {
            // Size *and* line box. recompui's typography presets set
            // `line_height = font_size` as a fixed dp value
            // (ui_theme.cpp: create_typography_preset), so raising the font size
            // alone leaves the line box at the preset's 36dp -- the glyphs grow
            // but the element does not, and the plate stays exactly the height
            // it was. BanjoRecomp sets only the size because its options carry
            // 24dp of padding and a taller row to absorb it.
            label->set_font_size(56.0f);
            label->set_line_height(56.0f);
            label->set_letter_spacing(4.0f);
        }

        option->set_background_color(kOptionPlate);
        option->set_color(kOptionText);
        // The column is right-aligned, so centre the label inside its plate --
        // right-aligning it would leave the left padding visibly larger.
        option->set_justify_content(recompui::JustifyContent::Center);

        option->hover_style.set_background_color(kOptionPlateActive);
        option->hover_style.set_color(kOptionText);
        // The focus colour is deliberately not set here: `GameOption`'s own
        // Update handler reassigns `focus_style`'s colour every frame from
        // `get_pulse_color` (an orange pulse between Secondary and SecondaryL),
        // so anything set here is overwritten before it is ever seen. That pulse
        // is legible on this plate (~7.7:1), so it is left alone.
        option->focus_style.set_background_color(kOptionPlateActive);

        // `GameOption`'s own disabled states reset the background to
        // transparent, which would drop the plate entirely. Keep it -- the
        // element's 0.5 opacity is what marks the option unavailable.
        option->disabled_style.set_background_color(kOptionPlate);
        option->hover_disabled_style.set_background_color(kOptionPlate);
    }

}

#ifdef __ANDROID__
static std::atomic<bool> g_bt_stick_is_buttons{ false };

// Analog Camera on and Z held: the right stick gives the C buttons for Z + C moves, but only
// for a quick push (0.9.90, user 4 Dec: in Talon Trot or Wonderwing, where Z stays held, the
// camera should be the stick's again):
//  - pushed within 0.35 s of pressing Z, it's the C button until it's let go;
//  - pushed again within 0.35 s of letting go, the C button again (rapid egg firing);
//  - otherwise, with Z still held, it's the camera.
// Pushed already when Z goes down, it stays the camera.
static void bt_android_z_stick_buttons(uint16_t* buttons) {
    constexpr uint16_t kZ = 0x2000, kCUp = 0x0008, kCDown = 0x0004, kCLeft = 0x0002, kCRight = 0x0001;
    constexpr uint32_t kWindowMs = 350;
    static bool zWas = false, cActive = false;
    static uint32_t windowUntil = 0;
    const uint32_t now = SDL_GetTicks();
    if ((*buttons & kZ) == 0 || !bt_analog_camera_stick(nullptr, nullptr, nullptr)) {
        zWas = cActive = false;
        windowUntil = 0;
        g_bt_stick_is_buttons.store(false);
        return;
    }
    float x = 0.0f, y = 0.0f;
    recompinput::get_right_analog(0, &x, &y);
    const bool pushed = std::fabs(x) >= 0.5f || std::fabs(y) >= 0.5f;
    const bool centred = std::hypot(x, y) < 0.3f;
    if (!zWas) {
        zWas = true;
        windowUntil = centred ? now + kWindowMs : 0;
    }
    if (cActive) {
        if (centred) {
            cActive = false;
            windowUntil = now + kWindowMs;
        }
    } else if (pushed && int32_t(windowUntil - now) > 0) {
        cActive = true;
    }
    if (cActive) {
        if (std::fabs(x) > std::fabs(y)) *buttons |= x > 0.0f ? kCRight : kCLeft;
        else *buttons |= y > 0.0f ? kCDown : kCUp;
    }
    // The camera leaves the stick alone while it's (or may become) the C buttons.
    g_bt_stick_is_buttons.store(cActive || int32_t(windowUntil - now) > 0);
}

// First person (0.9.112): with the Analog Camera on, the right stick isn't the C buttons, and the
// camera isn't ours in first person, so the right stick is free: it's added to the left stick,
// so it looks and aims (the Breegull Blaster too). The game's state says when it's first person
// (src/bt_camera.cpp, movement group 5).
extern "C" int bt_player_first_person(void);   // src/bt_camera.cpp
extern "C" int bt_fp_right_stick(void);        // src/android_config.cpp
static void bt_android_first_person_aim(float* x, float* y) {
    if (x == nullptr || y == nullptr || !bt_fp_right_stick() || !bt_analog_camera_stick(nullptr, nullptr, nullptr) ||
        !bt_player_first_person()) return;
    float rx = 0.0f, ry = 0.0f;
    recompinput::get_right_analog(0, &rx, &ry);
    if (std::hypot(rx, ry) < 0.12f) return;
    static auto last_log = std::chrono::steady_clock::time_point{};
    const auto now = std::chrono::steady_clock::now();
    if (now - last_log > std::chrono::seconds(1)) {
        last_log = now;
        __android_log_print(ANDROID_LOG_INFO, "BTAim", "first person: right stick %.2f %.2f, left %.2f %.2f -> %.2f %.2f",
                            rx, ry, *x, *y, std::clamp(*x + rx, -1.0f, 1.0f), std::clamp(*y - ry, -1.0f, 1.0f));
    }
    *x = std::clamp(*x + rx, -1.0f, 1.0f);
    *y = std::clamp(*y - ry, -1.0f, 1.0f);
}

extern "C" int bt_right_stick_is_buttons(void) {
    return g_bt_stick_is_buttons.load() ? 1 : 0;
}
#endif

int main(int argc, char** argv) {
    std::fprintf(stderr, "[tooie] main entered\n");
    std::fflush(stderr);

    std::set_terminate([]() {
        std::fprintf(stderr, "[tooie] std::terminate called\n");
        std::fflush(stderr);
        try {
            std::rethrow_exception(std::current_exception());
        } catch (const std::exception& e) {
            std::fprintf(stderr, "[tooie] exception: %s\n", e.what());
        } catch (...) {
            std::fprintf(stderr, "[tooie] non-std exception\n");
        }
        std::fflush(stderr);
        std::abort();
    });

    (void)argc;
    (void)argv;

    SDL_SetMainReady();
    std::fprintf(stderr, "[tooie] step sdl_setmainready\n"); std::fflush(stderr);

#ifdef _WIN32
    for (int i = 1; i < argc; i++) {
        if (std::strcmp(argv[i], "--show-console") == 0) {
            if (GetConsoleWindow() == nullptr) {
                AllocConsole();
                freopen("CONIN$", "r", stdin);
                freopen("CONOUT$", "w", stderr);
                freopen("CONOUT$", "w", stdout);
            }
            break;
        }
    }
    SetConsoleOutputCP(CP_UTF8);
#endif
    std::fprintf(stderr, "[tooie] step console\n"); std::fflush(stderr);

    recomp::Version project_version{};
    if (!recomp::Version::from_string(version_string, project_version)) {
        std::fprintf(stderr, "Invalid version string: %s\n",
                     version_string.c_str());
        return EXIT_FAILURE;
    }
    std::fprintf(stderr, "[tooie] step version\n"); std::fflush(stderr);
#if defined(__ANDROID__)
    std::printf("Banjo-Tooie: Recompiled for Android %s (game version %s)\n",
        bt::android::app_version().c_str(), version_string.c_str());
    std::fflush(stdout);
#endif

#ifdef _WIN32
    timeBeginPeriod(1);
#endif
    std::fprintf(stderr, "[tooie] step timebeginperiod\n"); std::fflush(stderr);

    if (NFD_Init() != NFD_OKAY) {
        std::fprintf(stderr, "NFD_Init failed: %s\n", NFD_GetError());
        return EXIT_FAILURE;
    }
    std::fprintf(stderr, "[tooie] step nfd\n"); std::fflush(stderr);

    recompui::programconfig::set_program_name("Banjo-Tooie: Recompiled");
    recompui::programconfig::set_program_id(u8"BanjoTooieRecompiled");

    // recompui requires a primary font and the project stylesheet under
    // `assets/` (relative to the working directory on Windows).
    //
    // Only the Lato family is registered as primary. `promptfont/promptfont.ttf`
    // and `NotoEmoji-Regular.ttf` are loaded by recompui itself (see its
    // `UIState` font_faces list) -- registering them again is both redundant
    // and, for promptfont, a trap: the file lives in the `promptfont/`
    // subdirectory, so `register_extra_font("promptfont.ttf")` resolved to a
    // path that does not exist and logged
    // `Failed to load font face from assets\promptfont.ttf, could not open
    // file` on every launch while the correctly-pathed load right next to it
    // succeeded.
    recompui::register_primary_font("LatoLatin-Regular.ttf", "LatoLatin");
    recompui::register_extra_font("LatoLatin-Bold.ttf");
    recompui::register_extra_font("LatoLatin-Italic.ttf");
    recompui::register_extra_font("LatoLatin-BoldItalic.ttf");
    // The launcher option font, matching BanjoRecomp's menu text (its
    // launcher_animation.cpp sets the same family on every option). An extra
    // font takes no family argument -- RmlUi registers it under the name inside
    // the TTF, lowercased for matching, which here is "suplexmentary comic nc".
    recompui::register_extra_font("Suplexmentary Comic NC.ttf");

    std::fprintf(stderr, "[tooie] step programconfig\n"); std::fflush(stderr);

    if (SDL_InitSubSystem(SDL_INIT_AUDIO) != 0 || !reset_audio(48000)) {
        std::fprintf(stderr, "Unable to initialize SDL audio\n");
        SDL_Quit();
        NFD_Quit();
        return EXIT_FAILURE;
    }
    std::fprintf(stderr, "[tooie] step audio\n"); std::fflush(stderr);

    const std::filesystem::path config_path =
        recompui::file::get_app_folder_path();
    std::error_code directory_error;
    std::filesystem::create_directories(config_path, directory_error);
    recomp::register_config_path(config_path);
    std::fprintf(stderr, "[tooie] step config_path\n"); std::fflush(stderr);

    for (const auto& game : supported_games) {
        recomp::register_game(game);
    }
    std::fprintf(stderr, "[tooie] step register_game\n"); std::fflush(stderr);

    recompui::register_ui_exports();
    recompui::register_launcher_init_callback(initialize_launcher_menu);
#if defined(__ANDROID__)
    // First launch: Classic or Modern (src/android_config.cpp).
    recompui::register_launcher_update_callback([](recompui::LauncherMenu*) {
        static bool asked = false;
        if (!asked) {
            asked = true;
            bt::android::on_launcher_first_update();
        }
    });
#endif
    std::fprintf(stderr, "[tooie] step ui_exports\n"); std::fflush(stderr);

    tooie::register_overlays();
    std::fprintf(stderr, "[tooie] step overlays\n"); std::fflush(stderr);

    recompinput::players::set_single_player_mode(true);
    std::fprintf(stderr, "[tooie] step single_player\n"); std::fflush(stderr);

    initialize_config();
    std::fprintf(stderr, "[tooie] step init_config\n"); std::fflush(stderr);

    recomp::rsp::callbacks_t rsp_callbacks{
        .get_rsp_microcode = get_rsp_microcode,
    };

    ultramodern::renderer::callbacks_t renderer_callbacks{
        .create_render_context = [](uint8_t* rdram,
                                    ultramodern::renderer::WindowHandle handle,
                                    bool developer_mode) {
            std::fprintf(stderr, "[tooie] create_render_context enter\n");
            std::fflush(stderr);
            auto ctx = recompui::renderer::create_render_context(
                rdram, handle,
                ultramodern::renderer::PresentationMode::PresentEarly,
                developer_mode);
            std::fprintf(stderr, "[tooie] create_render_context done\n");
            std::fflush(stderr);
            return ctx;
        },
    };

    ultramodern::gfx_callbacks_t gfx_callbacks{
        .create_gfx = create_gfx,
        .create_window = create_window,
        .update_gfx = update_gfx,
    };

    ultramodern::input::callbacks_t input_callbacks{
        .poll_input = recompinput::poll_inputs,
#ifdef __ANDROID__
        // Android: also note player 1's buttons, so the bottom screen can show its move
        // buttons while Z is held (android/jni/touch_controller.cpp).
        .get_input = [](int player, uint16_t* buttons, float* x, float* y) {
            const bool ok = recompinput::profiles::get_n64_input(player, buttons, x, y);
            // Analog Camera: the right stick makes no C buttons while it's on (0.9.87; up was
            // C-Up and dropped into first person, user 4 Dec), except with Z held: then it's
            // the C buttons again, for Z + C moves (0.9.89, user 4 Dec), and the camera ignores
            // it until it's let go (src/bt_camera.cpp).
            if (ok && player == 0 && buttons != nullptr) {
                bt_android_z_stick_buttons(buttons);
                bt_android_note_n64_buttons(*buttons);
                bt_android_first_person_aim(x, y);
            }
            return ok;
        },
#else
        .get_input = recompinput::profiles::get_n64_input,
#endif
        .set_rumble = recompinput::set_rumble,
        .get_connected_device_info = get_connected_device_info,
    };

    ultramodern::audio_callbacks_t audio_callbacks{
        .queue_samples = queue_samples,
        .get_frames_remaining = get_frames_remaining,
        .set_frequency = set_frequency,
    };

    ultramodern::events::callbacks_t events_callbacks{
        .vi_callback = recompinput::update_rumble,
        .gfx_init_callback = nullptr,
    };

    ultramodern::error_handling::callbacks_t error_handling_callbacks{
        .message_box = recompui::message_box,
    };

    ultramodern::threads::callbacks_t threads_callbacks{};

    recomp::Configuration configuration{};
    configuration.argc = argc;
    configuration.argv = argv;
    configuration.project_version = project_version;
    configuration.rsp_callbacks = rsp_callbacks;
    configuration.renderer_callbacks = renderer_callbacks;
    configuration.audio_callbacks = audio_callbacks;
    configuration.input_callbacks = input_callbacks;
    configuration.gfx_callbacks = gfx_callbacks;
    configuration.events_callbacks = events_callbacks;
    configuration.error_handling_callbacks = error_handling_callbacks;
    configuration.threads_callbacks = threads_callbacks;

    std::fprintf(stderr, "[tooie] step before start\n"); std::fflush(stderr);
    recomp::start(configuration);
    std::fprintf(stderr, "[tooie] step after start\n"); std::fflush(stderr);

    if (window != nullptr) {
        SDL_DestroyWindow(window);
    }
    if (audio_device != 0) {
        SDL_CloseAudioDevice(audio_device);
    }
    SDL_Quit();
    NFD_Quit();

#ifdef _WIN32
    timeEndPeriod(1);
#endif

    return EXIT_SUCCESS;
}
