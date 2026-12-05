// Android-only settings and control presets (built only on Android: android/cmake/android.cmake).
//
// - The settings tabs: Video, Input, Audio and Gameplay, plus Configure Inputs and Mods. The
//   General config still exists (and keeps its file) but its options are shown on the Input
//   tab, and the touch settings live in a hidden "touch" config shown there too.
// - Controller defaults that put each N64 button on the controller button with the same
//   letter, and the Classic / Modern presets (Configure Inputs' footer, Gameplay >
//   Experience, and the first-launch question).
// - The state the on-screen controls poll (TouchInput.nativeUiState) and their settings.

#include <atomic>
#include <cstdio>
#include <variant>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include <jni.h>

#include "SDL2/SDL.h"

#include "librecomp/config.hpp"
#include "librecomp/game.hpp"
#include "recompinput/input_mapping.h"
#include "recompinput/profiles.h"
#include "recompinput/recompinput.h"
#include "recompinput/input_state.h"
#include "recompui/config.h"
#include "recompui/recompui.h"
#include "ultramodern/config.hpp"
#include "ultramodern/ultramodern.hpp"

#include "../android/jni/gpu_driver.h"
#include "android_config.hpp"

extern "C" void bt_android_set_touch_controls_mode(int mode);   // android/jni/touch_controller.cpp
extern "C" void bt_android_edit_touch_layout();                  // android/jni/touch_controller.cpp
extern "C" void bt_android_set_bottom_screen(int enabled);        // android/jni/touch_controller.cpp
extern "C" void bt_android_set_gpu_keep_awake(bool on);           // android/jni/perf_hint.cpp
extern "C" void bt_android_set_perf_hints(bool on);               // android/jni/perf_hint.cpp
extern "C" void bt_android_set_frame_pacing(bool on);             // android/jni/perf_hint.cpp
extern "C" void bt_rt64_set_blend_untagged(bool on);              // lib/rt64 (android patch), 0.9.47
extern "C" void bt_rt64_set_blend_vertices(bool on);              // lib/rt64 (android patch), 0.9.53
extern "C" void bt_set_interp_mode(int mode);                     // src/recomp_api.cpp, 0.9.48
static void apply_interp_test(uint32_t mode) {
    bt_set_interp_mode(int(mode));
    bt_rt64_set_blend_untagged(mode != 3u);
    bt_rt64_set_blend_vertices(mode == 4u);
    std::printf("Interpolation Test: mode %u\n", mode);
}
extern "C" void bt_android_set_shared_gpu_queue(bool on);         // android/jni/perf_hint.cpp
extern "C" void bt_android_set_fast_clears(bool on);              // android/jni/perf_hint.cpp
extern "C" void bt_android_set_overlap_frames(bool on);           // android/jni/perf_hint.cpp
extern "C" void bt_android_set_draw_batching(bool on);            // android/jni/perf_hint.cpp
extern "C" void rt64_android_set_ram_copy_mode(int mode);  // rt64-android.patch
extern "C" void rt64_android_set_auto_framerate(int enabled);  // rt64-android.patch
extern "C" void rt64_android_set_dynamic_resolution(int enabled);   // rt64-android.patch
extern "C" void rt64_android_set_hardware_depth_clip(int enabled);  // rt64-android.patch
extern "C" void rt64_android_set_single_shader(int enabled);        // rt64-android.patch
extern "C" void rt64_android_set_batch_any_texture(int enabled);    // rt64-android.patch
extern "C" void bt_android_set_live_log(int on);              // android/jni/perf_monitor.cpp
extern "C" void bt_set_always_detailed(int on);               // src/recomp_api.cpp, 0.9.75
extern "C" void bt_set_draw_distance(int level);              // src/recomp_api.cpp, 0.9.109
extern "C" void bt_set_model_detail(int level);               // src/recomp_api.cpp, 0.9.109
extern "C" void bt_set_full_30(int on);                       // src/recomp_api.cpp, 0.9.115
extern "C" void bt_set_shadow_hidden(int hidden);             // src/recomp_api.cpp, 0.9.119


namespace {
    using EnumOptionVector = const std::vector<recomp::config::ConfigOptionEnumOption>;

    const std::string touch_config_id = "touch";
    const std::string experience_option = "android_experience";

    std::atomic<bool> drag_camera{ true };
    std::atomic<int> drag_camera_speed{ 3 };
    std::atomic<int> touch_feedback{ 2 };   // 0 off, 1 light, 2 medium, 3 strong
    std::atomic<int> bottom_buttons{ 1 };   // 0 off, 1 always, 2 slide in while Z is held
    std::atomic<bool> show_fps{ false };

    // Video > Frame Copy (test): passed to RT64 (rt64-android.patch).
    void apply_frame_copy(uint32_t mode) {
        rt64_android_set_ram_copy_mode(static_cast<int>(mode <= 3u ? mode : 3u));
        std::printf("Frame Copy: %s\n", mode == 1u ? "Wait" : mode == 2u ? "Off" : mode == 3u ? "Smart" : "Late");
        std::fflush(stdout);
    }
    // Video > Live Debug Log: a once-a-second status line for adb logcat (perf_monitor.cpp).
    void apply_live_log(uint32_t mode) {
        bt_android_set_live_log(mode == 1u ? 1 : 0);
    }

    // Video > 60 FPS Mode: Auto drops to a steady 30 while the device can't keep 60.
    void apply_auto_framerate(uint32_t mode) {
        rt64_android_set_auto_framerate(mode == 0u ? 1 : 0);
        std::printf("60 FPS Mode: %s\n", mode == 0u ? "Auto" : "Always");
        std::fflush(stdout);
    }
    std::atomic<bool> cutscene_dim{ true };
    std::atomic<bool> bottom_map{ true };
    std::atomic<int> map_style{ 2 };   // Bottom Screen Map Style: 0 Atlas, 1 Classic, 2 Illustrated
    std::atomic<int> map_background{ 0 };   // Map Background: 0 Parchment, 1 Plain
    std::atomic<bool> map_layers{ true };   // Map Layers: Auto (lower floors cut in) or Off
    std::atomic<bool> analog_camera{ true };     // Analog Camera (0.9.85): the right stick turns the camera
    std::atomic<int> camera_sensitivity{ 3 };    // 1..5
    std::atomic<bool> camera_invert_x{ false };
    std::atomic<bool> camera_assist{ true };     // Camera Assist (0.9.97): slopes, tunnels, obstructions
    std::atomic<int> camera_distance{ 1 };       // Camera Distance (0.9.101): 0 Steady, 1 Game's
    std::atomic<bool> fp_right_stick{ true };    // First-Person Aim (0.9.112): the right stick looks/aims in first person
    std::atomic<bool> glitch_capture{ false };   // Video > Glitch Capture (GlitchReporter.java)

    std::filesystem::path config_file(const char* name) {
        return recomp::get_config_path() / name;
    }

    void save_touch_config(recomp::config::OptionChangeContext context) {
        if (context == recomp::config::OptionChangeContext::Permanent) {
            recompui::config::get_config(touch_config_id).save_config();
        }
    }

    // Input > Touch.
    void add_touch_options(recomp::config::Config& config) {
        static EnumOptionVector touch_controls_options = {
            {0u, "Auto", "Auto"},
            {1u, "On", "On"},
            {2u, "Off", "Off"},
        };
        config.add_enum_option(
            "android_touch_controls",
            "Touch Controls",
            "On-screen buttons over the game. <b>Auto</b> shows them only when no controller is connected.",
            touch_controls_options,
            0u
        );
        config.add_option_change_callback("android_touch_controls",
            [](recomp::config::ConfigValueVariant cur, recomp::config::ConfigValueVariant, recomp::config::OptionChangeContext context) {
                if (context != recomp::config::OptionChangeContext::Temporary) {
                    bt_android_set_touch_controls_mode(static_cast<int>(std::get<uint32_t>(cur)));
                }
                save_touch_config(context);
            });

        static EnumOptionVector on_off = {
            {0u, "Off", "Off"},
            {1u, "On", "On"},
        };
        config.add_enum_option(
            "android_drag_camera",
            "Drag to Move Camera",
            "With the touch controls on screen, drag a finger anywhere away from the buttons to turn the "
            "camera left and right (it turns the way C-Left and C-Right do).",
            on_off,
            1u
        );
        config.add_option_change_callback("android_drag_camera",
            [](recomp::config::ConfigValueVariant cur, recomp::config::ConfigValueVariant, recomp::config::OptionChangeContext context) {
                drag_camera.store(std::get<uint32_t>(cur) == 1u);
                save_touch_config(context);
            });

        static EnumOptionVector speed_options = {
            {1u, "Slowest", "Slowest"},
            {2u, "Slow", "Slow"},
            {3u, "Normal", "Normal"},
            {4u, "Fast", "Fast"},
            {5u, "Fastest", "Fastest"},
        };
        config.add_enum_option(
            "android_drag_camera_speed",
            "Camera Drag Speed",
            "How far a finger has to move to turn the camera one step.",
            speed_options,
            3u
        );
        config.add_option_change_callback("android_drag_camera_speed",
            [](recomp::config::ConfigValueVariant cur, recomp::config::ConfigValueVariant, recomp::config::OptionChangeContext context) {
                drag_camera_speed.store(static_cast<int>(std::get<uint32_t>(cur)));
                save_touch_config(context);
            });

        static EnumOptionVector feedback_options = {
            {0u, "Off", "Off"},
            {1u, "Light", "Light"},
            {2u, "Medium", "Medium"},
            {3u, "Strong", "Strong"},
        };
        config.add_enum_option(
            "android_touch_feedback",
            "Touch Feedback",
            "A short vibration when you press a touch button, and how strong it is.",
            feedback_options,
            2u
        );
        config.add_option_change_callback("android_touch_feedback",
            [](recomp::config::ConfigValueVariant cur, recomp::config::ConfigValueVariant, recomp::config::OptionChangeContext context) {
                touch_feedback.store(static_cast<int>(std::get<uint32_t>(cur)));
                save_touch_config(context);
            });

        // Dual Screen (a second display, such as the AYN Thor's lower screen).
        config.add_enum_option(
            "android_bottom_screen",
            "Bottom Screen",
            "On a device with a second screen (like the AYN Thor), show the progress in the world you're in "
            "(Jiggies, notes and the rest) and the Z + C move buttons there.",
            on_off,
            1u
        );
        config.add_option_change_callback("android_bottom_screen",
            [](recomp::config::ConfigValueVariant cur, recomp::config::ConfigValueVariant, recomp::config::OptionChangeContext context) {
                if (context != recomp::config::OptionChangeContext::Temporary) {
                    bt_android_set_bottom_screen(std::get<uint32_t>(cur) == 1u ? 1 : 0);
                }
                save_touch_config(context);
            });
        static EnumOptionVector button_modes = {
            {0u, "Off", "Off"},
            {1u, "Always", "Always"},
            {2u, "HoldZ", "Hold Z"},
        };
        config.add_enum_option(
            "android_bottom_buttons",
            "Bottom Screen Buttons",
            "Buttons on the bottom screen for the moves done with Z held and a C button: firing and laying "
            "eggs, Talon Trot and Wonderwing. Always: shown all the time. Hold Z: hidden until you hold Z, "
            "then they slide in from the right, and slide out when you let go.",
            button_modes,
            1u
        );
        config.add_option_change_callback("android_bottom_buttons",
            [](recomp::config::ConfigValueVariant cur, recomp::config::ConfigValueVariant, recomp::config::OptionChangeContext context) {
                bottom_buttons.store(static_cast<int>(std::get<uint32_t>(cur)));
                save_touch_config(context);
            });
        config.add_enum_option(
            "android_bottom_map",
            "Bottom Screen Map",
            "The map of the area you're in, on the bottom screen. Off: no map is drawn or built, which "
            "leaves more of the phone's time to the game.",
            on_off,
            1u
        );
        config.add_option_change_callback("android_bottom_map",
            [](recomp::config::ConfigValueVariant cur, recomp::config::ConfigValueVariant, recomp::config::OptionChangeContext context) {
                bottom_map.store(std::get<uint32_t>(cur) == 1u);
                save_touch_config(context);
            });
        static EnumOptionVector map_styles = {
            {2u, "Illustrated", "Illustrated"},
            {0u, "Atlas", "Atlas"},
            {1u, "Classic", "Classic"},
        };
        config.add_enum_option(
            "android_map_style",
            "Map Style",
            "Illustrated: a clean drawing of each level: smooth edges, the level's trees around it, "
            "paths, steps, water and buildings as the game has them. "
            "Atlas: the app's own painted look (meadows, paths, stone, water). "
            "Classic: the game's own textures. "
            "Every level's map is drawn from your ROM when the app starts, storeys included.",
            map_styles,
            2u
        );
        config.add_option_change_callback("android_map_style",
            [](recomp::config::ConfigValueVariant cur, recomp::config::ConfigValueVariant, recomp::config::OptionChangeContext context) {
                map_style.store(int(std::get<uint32_t>(cur)));
                save_touch_config(context);
            });
        static EnumOptionVector map_backgrounds = {
            {0u, "Parchment", "Parchment"},
            {1u, "Plain", "Plain"},
        };
        config.add_enum_option(
            "android_map_background",
            "Map Background",
            "Parchment: the level sits on an old paper sheet with an ink outline, a faint grid and a "
            "compass. Plain: the level on dark, with the scenery around it.",
            map_backgrounds,
            0u
        );
        config.add_option_change_callback("android_map_background",
            [](recomp::config::ConfigValueVariant cur, recomp::config::ConfigValueVariant, recomp::config::OptionChangeContext context) {
                map_background.store(int(std::get<uint32_t>(cur)));
                save_touch_config(context);
            });
        static EnumOptionVector layer_options = {
            {0u, "Off", "Off"},
            {1u, "Auto", "Auto"},
        };
        config.add_enum_option(
            "android_map_layers",
            "Map Layers",
            "Auto: when something is over Banjo (a cave roof, a path above, a building's upper floor), "
            "the map cuts away the part over him to show the floor he's on. Off: always the whole "
            "area seen from straight above.",
            layer_options,
            1u
        );
        config.add_option_change_callback("android_map_layers",
            [](recomp::config::ConfigValueVariant cur, recomp::config::ConfigValueVariant, recomp::config::OptionChangeContext context) {
                map_layers.store(std::get<uint32_t>(cur) == 1u);
                save_touch_config(context);
            });
        config.add_enum_option(
            "android_analog_camera",
            "Analog Camera",
            "On: the right stick turns the camera smoothly, as far and as fast as you push it, where "
            "the game lets the camera turn (like DK64's Modern Camera, after Mario Odyssey); up raises "
            "it over Banjo, down lowers it to the ground and brings it in close; it keeps out of "
            "walls and drifts back behind Banjo as he runs. Hold Z and the right stick is the C "
            "buttons, for Z moves. Off: the right stick is the C buttons, and the camera turns in "
            "the game's own steps.",
            on_off,
            1u
        );
        config.add_option_change_callback("android_analog_camera",
            [](recomp::config::ConfigValueVariant cur, recomp::config::ConfigValueVariant, recomp::config::OptionChangeContext context) {
                analog_camera.store(std::get<uint32_t>(cur) == 1u);
                recompinput::set_right_analog_suppressed(std::get<uint32_t>(cur) == 1u);
                save_touch_config(context);
            });
        static EnumOptionVector sensitivity_options = {
            {1u, "1", "1"}, {2u, "2", "2"}, {3u, "3", "3"}, {4u, "4", "4"}, {5u, "5", "5"},
        };
        config.add_enum_option(
            "android_camera_sensitivity",
            "Camera Speed",
            "How fast the Analog Camera turns with the stick pushed all the way.",
            sensitivity_options,
            3u
        );
        config.add_option_change_callback("android_camera_sensitivity",
            [](recomp::config::ConfigValueVariant cur, recomp::config::ConfigValueVariant, recomp::config::OptionChangeContext context) {
                camera_sensitivity.store(int(std::get<uint32_t>(cur)));
                save_touch_config(context);
            });
        config.add_enum_option(
            "android_camera_invert",
            "Invert Camera",
            "Turns the Analog Camera the other way round.",
            on_off,
            0u
        );
        config.add_option_change_callback("android_camera_invert",
            [](recomp::config::ConfigValueVariant cur, recomp::config::ConfigValueVariant, recomp::config::OptionChangeContext context) {
                camera_invert_x.store(std::get<uint32_t>(cur) == 1u);
                save_touch_config(context);
            });
        config.add_enum_option(
            "android_camera_assist",
            "Camera Assist",
            "On: the Analog Camera helps on its own, like modern games: it looks up a hill as Banjo "
            "climbs and down a slope as he goes down, drops low and stays behind him in tunnels and "
            "under low ceilings, and slides round a wall or pillar that's in the way. It waits while "
            "you're using the right stick. Off: it only moves when you move it.",
            on_off,
            1u
        );
        static EnumOptionVector camera_distance_options = {
            {0u, "Steady", "Steady"},
            {1u, "Game's", "Game's"},
        };
        config.add_enum_option(
            "android_camera_distance",
            "Camera Distance",
            "Game's: the Analog Camera keeps the distance and height the game's own camera uses in "
            "each place (further out in the open, closer and lower in tunnels and corridors), easing "
            "between them; you turn it, and your tilt adds to it. Steady: the same distance "
            "everywhere.",
            camera_distance_options,
            1u
        );
        config.add_option_change_callback("android_camera_distance",
            [](recomp::config::ConfigValueVariant cur, recomp::config::ConfigValueVariant, recomp::config::OptionChangeContext context) {
                camera_distance.store(int(std::get<uint32_t>(cur)));
                save_touch_config(context);
            });
        config.add_option_change_callback("android_camera_assist",
            [](recomp::config::ConfigValueVariant cur, recomp::config::ConfigValueVariant, recomp::config::OptionChangeContext context) {
                camera_assist.store(std::get<uint32_t>(cur) == 1u);
                save_touch_config(context);
            });
        config.add_enum_option(
            "android_fp_right_stick",
            "Right Stick Aims In First Person",
            "With the Analog Camera on: in first person (looking around, aiming eggs, the Breegull "
            "Blaster) the right stick looks and aims too, like a modern shooter. The left stick "
            "still works as before.",
            on_off,
            1u
        );
        config.add_option_change_callback("android_fp_right_stick",
            [](recomp::config::ConfigValueVariant cur, recomp::config::ConfigValueVariant, recomp::config::OptionChangeContext context) {
                fp_right_stick.store(std::get<uint32_t>(cur) == 1u);
                save_touch_config(context);
            });
        config.add_enum_option(
            "android_cutscene_dim",
            "Dim During Cutscenes",
            "The bottom screen dims while a cutscene plays, and comes back when it ends.",
            on_off,
            1u
        );
        config.add_option_change_callback("android_cutscene_dim",
            [](recomp::config::ConfigValueVariant cur, recomp::config::ConfigValueVariant, recomp::config::OptionChangeContext context) {
                cutscene_dim.store(std::get<uint32_t>(cur) == 1u);
                save_touch_config(context);
            });
    }

    // Each N64 button goes on the controller button with the same letter, so the game's own
    // button prompts read naturally:
    //   A -> A (jump), B -> B (attack), Z -> left trigger (crouch; Z + C for Kazooie's moves),
    //   L -> left shoulder (unused, for mods), R -> right shoulder and right trigger,
    //   Start -> Start, D-pad -> D-pad,
    //   C buttons -> the right stick (C-Left/Right turn the camera, C-Up looks around / aims eggs,
    //   C-Down zooms), plus X = C-Up and Y = C-Left (Classic).
    // Menus: A accepts, B backs out.
    void set_control_defaults() {
        using namespace recompinput;
        set_default_mapping_for_controller(GameInput::A, { InputField::controller_digital(SDL_CONTROLLER_BUTTON_A) });
        set_default_mapping_for_controller(GameInput::B, { InputField::controller_digital(SDL_CONTROLLER_BUTTON_B) });
        set_default_mapping_for_controller(GameInput::Z, { InputField::controller_analog(SDL_CONTROLLER_AXIS_TRIGGERLEFT, true) });
        set_default_mapping_for_controller(GameInput::R, {
            InputField::controller_digital(SDL_CONTROLLER_BUTTON_RIGHTSHOULDER),
            InputField::controller_analog(SDL_CONTROLLER_AXIS_TRIGGERRIGHT, true) });
        set_default_mapping_for_controller(GameInput::L, { InputField::controller_digital(SDL_CONTROLLER_BUTTON_LEFTSHOULDER) });
        set_default_mapping_for_controller(GameInput::START, { InputField::controller_digital(SDL_CONTROLLER_BUTTON_START) });
        set_default_mapping_for_controller(GameInput::C_UP, {
            InputField::controller_analog(SDL_CONTROLLER_AXIS_RIGHTY, false),
            InputField::controller_digital(SDL_CONTROLLER_BUTTON_X) });
        set_default_mapping_for_controller(GameInput::C_LEFT, {
            InputField::controller_analog(SDL_CONTROLLER_AXIS_RIGHTX, false),
            InputField::controller_digital(SDL_CONTROLLER_BUTTON_Y) });
        set_default_mapping_for_controller(GameInput::C_DOWN, { InputField::controller_analog(SDL_CONTROLLER_AXIS_RIGHTY, true) });
        set_default_mapping_for_controller(GameInput::C_RIGHT, { InputField::controller_analog(SDL_CONTROLLER_AXIS_RIGHTX, true) });
        set_default_mapping_for_controller(GameInput::DPAD_UP, { InputField::controller_digital(SDL_CONTROLLER_BUTTON_DPAD_UP) });
        set_default_mapping_for_controller(GameInput::DPAD_DOWN, { InputField::controller_digital(SDL_CONTROLLER_BUTTON_DPAD_DOWN) });
        set_default_mapping_for_controller(GameInput::DPAD_LEFT, { InputField::controller_digital(SDL_CONTROLLER_BUTTON_DPAD_LEFT) });
        set_default_mapping_for_controller(GameInput::DPAD_RIGHT, { InputField::controller_digital(SDL_CONTROLLER_BUTTON_DPAD_RIGHT) });
        set_default_mapping_for_controller(GameInput::ACCEPT_MENU, { InputField::controller_digital(SDL_CONTROLLER_BUTTON_A) });
        set_default_mapping_for_controller(GameInput::BACK_MENU, { InputField::controller_digital(SDL_CONTROLLER_BUTTON_B) });
    }

    void set_control_descriptions() {
        using recompinput::GameInput;
        recompinput::set_game_input_description(GameInput::A, "Jump, and select options in menus.");
        recompinput::set_game_input_description(GameInput::B, "Attack. Changes with movement: rolls, the Rat-a-tat Rap in the air, Beak Barge while crouching.");
        recompinput::set_game_input_description(GameInput::Z, "Crouch. With Z held, A, B and the C buttons do Kazooie's moves (Flap Flip, Beak Barge, eggs, Talon Trot...).");
        recompinput::set_game_input_description(GameInput::L, "Unused by the game. Mods may use it.");
        recompinput::set_game_input_description(GameInput::R, "Centre the camera behind the player; Shock Spring Jump and other pad moves.");
        recompinput::set_game_input_description(GameInput::START, "Pause, and skip some cutscenes.");
        recompinput::set_game_input_description(GameInput::C_UP, "Look around in first person, and aim eggs.");
        recompinput::set_game_input_description(GameInput::C_DOWN, "Change the camera's distance; with Z, lay eggs behind.");
        recompinput::set_game_input_description(GameInput::C_LEFT, "Turn the camera; with Z, Talon Trot and other moves.");
        recompinput::set_game_input_description(GameInput::C_RIGHT, "Turn the camera; with Z, Wonderwing and other moves.");
    }

    // First launch: Classic or Modern? (Gameplay > Experience later.)
    void ask_for_experience() {
        if (bt_android_experience_chosen()) {
            return;
        }
        recompui::open_choice_prompt(
            "How do you want to play?",
            "Modern: the right stick turns the camera (press it in to look around in first person), with "
            "sharp full-resolution widescreen graphics and anti-aliasing. "
            "Classic: the N64 as it was, with the original controls and picture. "
            "You can change this, or any single option, in Settings.",
            "Modern",
            "Classic",
            []() { bt_android_apply_experience(1); },
            []() { bt_android_apply_experience(0); },
            recompui::ButtonStyle::Primary,
            recompui::ButtonStyle::Secondary,
            false
        );
    }

    bool applying_experience = false;
}

// ---- Control presets ------------------------------------------------------------------------
//
// Classic: the N64 way. The right stick works the C buttons (all four directions); X is C-Up
//          and Y is C-Left.
// Modern:  the right stick still turns and zooms the camera (C-Left/Right/Down), but C-Up
//          (first person) moves to pressing the stick in, so pushing the camera up doesn't
//          drop into first person. X and Y are left free.
// Chosen on first launch and from the Configure Inputs footer (RecompFrontend patch).

extern "C" int bt_android_control_preset() {
    std::ifstream in{ config_file("controls_preset.txt") };
    std::string value;
    if (!(in >> value)) {
        return -1;   // not chosen yet
    }
    return value == "modern" ? 1 : 0;
}

extern "C" void bt_android_apply_control_preset(int modern) {
    using namespace recompinput;
    const int profile = profiles::get_sp_controller_profile_index();
    if (profile >= 0) {
        profiles::reset_profile_bindings(profile, InputDevice::Controller);
        if (modern) {
            for (size_t b = 0; b < num_bindings_per_input; b++) {
                if (profiles::get_input_binding(profile, GameInput::C_UP, b).input_type == InputType::ControllerAnalog) {
                    profiles::set_input_binding(profile, GameInput::C_UP, b, InputField::controller_digital(SDL_CONTROLLER_BUTTON_RIGHTSTICK));
                }
            }
            const InputField x = InputField::controller_digital(SDL_CONTROLLER_BUTTON_X);
            const InputField y = InputField::controller_digital(SDL_CONTROLLER_BUTTON_Y);
            for (int i = 0; i < static_cast<int>(GameInput::COUNT); i++) {
                const GameInput input = static_cast<GameInput>(i);
                if (get_game_input_is_menu(input)) {
                    continue;
                }
                for (size_t b = 0; b < num_bindings_per_input; b++) {
                    const InputField field = profiles::get_input_binding(profile, input, b);
                    if (field == x || field == y) {
                        profiles::set_input_binding(profile, input, b, InputField{});
                    }
                }
            }
        }
        profiles::save_controls_config(recomp::get_config_path() / (recompui::config::controls::id + ".json"));
    }
    std::ofstream out{ config_file("controls_preset.txt") };
    out << (modern ? "modern" : "classic") << "\n";
}

// ---- Experience -----------------------------------------------------------------------------
//
// One choice that sets several things at once (Gameplay > Experience; also asked on first launch):
//   Classic: Classic controls, the original resolution and 4:3 picture, no anti-aliasing.
//   Modern:  Modern controls, the screen's resolution, widescreen, 2x MSAA.
//   Custom:  whatever has been set by hand (nothing is changed).

extern "C" int bt_android_experience_chosen() {
    return std::filesystem::exists(config_file("experience.txt")) ? 1 : 0;
}

extern "C" void bt_android_apply_experience(int modern) {
    if (applying_experience) {
        return;
    }
    applying_experience = true;

    bt_android_apply_control_preset(modern);

    recomp::config::Config& graphics = recompui::config::get_graphics_config();
    graphics.update_option_value(recompui::config::graphics::options::res_option,
        static_cast<uint32_t>(modern ? ultramodern::renderer::Resolution::Auto : ultramodern::renderer::Resolution::Original));
    graphics.update_option_value(recompui::config::graphics::options::msaa_option,
        static_cast<uint32_t>(modern ? ultramodern::renderer::Antialiasing::MSAA2X : ultramodern::renderer::Antialiasing::None));
    graphics.update_option_value(recompui::config::graphics::options::ar_option,
        static_cast<uint32_t>(modern ? ultramodern::renderer::AspectRatio::Expand : ultramodern::renderer::AspectRatio::Original));
    graphics.update_option_value(recompui::config::graphics::options::hr_option,
        static_cast<uint32_t>(modern ? ultramodern::renderer::HUDRatioMode::Clamp16x9 : ultramodern::renderer::HUDRatioMode::Original));
    graphics.save_config();

    recomp::config::Config& general = recompui::config::get_general_config();
    general.update_option_value(experience_option, static_cast<uint32_t>(modern ? 1u : 0u));
    general.save_config();

    std::ofstream out{ config_file("experience.txt") };
    out << (modern ? "modern" : "classic") << "\n";
    applying_experience = false;
}

namespace recompui::config {
    // Called by create_general_tab (RecompFrontend Android patch): the Experience option.
    void bt_android_add_experience_option(recomp::config::Config& config) {
        static EnumOptionVector experience_options = {
            {0u, "Classic", "Classic"},
            {1u, "Modern", "Modern"},
            {2u, "Custom", "Custom"},
        };
        config.add_enum_option(
            experience_option,
            "Experience",
            "Sets several options at once.<br />"
            "<recomp-color primary>Classic</recomp-color>: the N64 as it was. Classic controls (the right stick works the "
            "C buttons), the original resolution and 4:3 picture, no anti-aliasing.<br />"
            "<recomp-color primary>Modern</recomp-color>: the right stick turns the camera and pressing it in looks around, "
            "the device's resolution, widescreen and anti-aliasing.<br />"
            "<recomp-color primary>Custom</recomp-color>: keeps whatever you've set yourself.<br />"
            "Each option can still be changed afterwards.",
            experience_options,
            2u
        );
        config.add_option_change_callback(experience_option,
            [](recomp::config::ConfigValueVariant cur, recomp::config::ConfigValueVariant, recomp::config::OptionChangeContext context) {
                const uint32_t value = std::get<uint32_t>(cur);
                if (context == recomp::config::OptionChangeContext::Permanent && !applying_experience && value < 2u) {
                    bt_android_apply_experience(static_cast<int>(value));
                }
            });
    }
}

// ---- Settings tabs --------------------------------------------------------------------------

void bt::android::initialize_config(const recompui::config::GeneralTabOptions& general_options) {
    using Entry = recompui::config::LayoutEntry;
    using Kind = Entry::Kind;

    recompui::config::create_general_tab(general_options);
    recompui::config::set_tab_visible(recompui::config::general::id, false);

    // Video > Graphics Driver: a button that opens the driver menu (pick, install, remove).
    // The driver loads when the app starts, so changing it restarts the app, which is only
    // offered on the main menu.
    auto& graphics_config = recompui::config::create_graphics_tab("Video");
    {
        Entry driver;
        driver.kind = Kind::Button;
        driver.text = "Graphics Driver";
        driver.description = "Choose the Vulkan driver used for rendering: the device's own, or a custom one such as Turnip. "
            "Install and remove drivers here too. Changing the driver restarts the app, so it can only be done from the main menu. "
            "In use now: " + active_gpu_driver() + ". App version: " + app_version() + ".";
        driver.on_press = []() {
            if (ultramodern::is_game_started()) {
                recompui::open_info_prompt("Graphics Driver",
                    "The graphics driver can only be changed from the main menu, because the app restarts to use it. "
                    "Use QUIT > Main Menu, then open Settings > Video > Graphics Driver.",
                    "OK", []() {});
                return;
            }
            open_gpu_driver_manager();
        };
        recompui::config::add_page_button(graphics_config, std::move(driver));
    }
    {
        static EnumOptionVector fps_options = {
            {0u, "Off", "Off"},
            {1u, "On", "On"},
        };
        graphics_config.add_enum_option(
            "android_show_fps",
            "Show FPS",
            "Shows how many frames per second the game is running at, in the top-left corner. "
            "Banjo-Tooie itself runs at up to 30 (often lower in busy places); 60 FPS mode adds frames in between.",
            fps_options,
            0u
        );
        graphics_config.add_option_change_callback("android_show_fps",
            [](recomp::config::ConfigValueVariant cur, recomp::config::ConfigValueVariant, recomp::config::OptionChangeContext) {
                show_fps.store(std::get<uint32_t>(cur) == 1u);
            });
    }

    {
        // TEMPORARY test switch: how the renderer's copy of each finished frame reaches the
        // game's memory (rt64-android.patch, rt64_android_set_ram_copy_mode). Late is the
        // DK64 speed-up; Wait is upstream; Off skips the copy (fastest, may break effects).
        static EnumOptionVector copy_options = {
            {3u, "Smart", "Smart (fastest)"},
            {0u, "Late", "Every frame"},
            {1u, "Wait", "Every frame, game waits"},
            {2u, "Off", "Off (test)"},
        };
        graphics_config.add_enum_option(
            "android_frame_copy",
            "Frame Copy",
            "Each copy redraws the scene at the N64's resolution and puts it in the game's memory, which "
            "the game reads for a few things (like the pause screen). Smart: every 4th frame, and every "
            "frame while paused, in menus and cutscenes; saves up to a quarter of the GPU's time in busy "
            "places. Every frame: as before. Game waits: as on PC. Off: never (some effects may look wrong).",
            copy_options,
            3u
        );
        graphics_config.add_option_change_callback("android_frame_copy",
            [](recomp::config::ConfigValueVariant cur, recomp::config::ConfigValueVariant, recomp::config::OptionChangeContext) {
                apply_frame_copy(std::get<uint32_t>(cur));
            });
    }

    {
        static EnumOptionVector auto_options = {
            {0u, "Auto", "Auto"},
            {1u, "Always", "Always"},
        };
        graphics_config.add_enum_option(
            "android_auto_framerate",
            "60 FPS Mode",
            "With Framerate at 60. Auto: in busy scenes the device can't draw every in-between frame, "
            "so it drops to a steady 30 and goes back to 60 once things are lighter; a steady 30 looks "
            "smoother than an uneven 40-55. Always: 60 whenever it can, skipping frames when it can't.",
            auto_options,
            0u
        );
        graphics_config.add_option_change_callback("android_auto_framerate",
            [](recomp::config::ConfigValueVariant cur, recomp::config::ConfigValueVariant, recomp::config::OptionChangeContext) {
                apply_auto_framerate(std::get<uint32_t>(cur));
            });
        // RT64's "idle work": a tiny GPU job every millisecond between frames that stops the GPU
        // clocking right down. The performance hints do that job now, so it's off by default
        // (less heat, so less throttling later on); kept as an option to compare (from DK64).
        static EnumOptionVector keep_awake_options = {
            {0u, "Off", "Off"},
            {1u, "On", "On"},
        };
        // Off by default (again from 0.9.23's follow-up, 0.9.24). 0.9.22 turned it on, and the
        // slowdown reports since show the GPU at 401-475 MHz in Jinjo Village at Standard
        // performance, against 550-680 MHz with it off (0.9.21): its thread takes the workload
        // worker's lock and waits for its tiny job, which queues behind the frame being drawn,
        // so the next frame is submitted late, the GPU idles between frames and Android clocks
        // it down (18 Nov).
        graphics_config.add_enum_option(
            "android_keep_gpu_awake",
            "Keep GPU Awake",
            "Sends the GPU a tiny job every millisecond between frames. Off is faster on most "
            "phones (it can hold up the next frame); try On only if the frame rate dips in quiet scenes.",
            keep_awake_options,
            0u
        );
        graphics_config.add_option_change_callback("android_keep_gpu_awake",
            [](recomp::config::ConfigValueVariant cur, recomp::config::ConfigValueVariant, recomp::config::OptionChangeContext context) {
                if (context != recomp::config::OptionChangeContext::Temporary) {
                    bt_android_set_gpu_keep_awake(std::get<uint32_t>(cur) == 1u);
                }
            });
        // Test switches (0.9.23): ported from DK64 in 0.9.21; since then the GPU has run slower
        // at Standard performance. Off by default, as before 0.9.21.
        static EnumOptionVector onoff_options = {
            {0u, "Off", "Off"},
            {1u, "On", "On"},
        };
        graphics_config.add_enum_option(
            "android_perf_hints",
            "Performance Hints (test)",
            "Tells Android how long each frame took, so it can raise the CPU's speed early. "
            "Off by default; for testing whether it helps or hurts.",
            onoff_options,
            0u
        );
        graphics_config.add_option_change_callback("android_perf_hints",
            [](recomp::config::ConfigValueVariant cur, recomp::config::ConfigValueVariant, recomp::config::OptionChangeContext) {
                bt_android_set_perf_hints(std::get<uint32_t>(cur) == 1u);
            });
        static EnumOptionVector queue_options = {
            {1u, "Shared", "Shared"},
            {0u, "Separate", "Separate"},
        };
        graphics_config.add_enum_option(
            "android_gpu_queues",
            "GPU Queues (test)",
            "Takes effect the next time the game starts. Shared: the game's own GPU work (uploads, "
            "its copy of each frame) waits in line behind the frames being drawn. Separate: it gets "
            "its own high-priority queue and interrupts them. For testing which holds 60 better.",
            queue_options,
            1u
        );
        graphics_config.add_enum_option(
            "android_dynamic_resolution",
            "Dynamic Resolution",
            "With Resolution on Auto and 60 FPS on: when the GPU can't draw a frame in time, the "
            "picture steps down to as low as 810 lines (from 1080) and back up once there's room. "
            "Off by default: each step briefly stutters, and in Banjo-Tooie the GPU's time hardly "
            "depends on the resolution.",
            onoff_options,
            0u
        );
        graphics_config.add_option_change_callback("android_dynamic_resolution",
            [](recomp::config::ConfigValueVariant cur, recomp::config::ConfigValueVariant, recomp::config::OptionChangeContext) {
                rt64_android_set_dynamic_resolution(std::get<uint32_t>(cur) == 1u ? 1 : 0);
            });
        static EnumOptionVector shader_mode_options = {
            {0u, "Specialized", "Specialized"},
            {1u, "Single", "Single"},
        };
        graphics_config.add_enum_option(
            "android_shader_mode",
            "Shader Mode (test)",
            "Specialized: a shader made for each kind of surface (quick per pixel, but the GPU "
            "switches shaders hundreds of times a frame). Single: one general shader for "
            "everything (more work per pixel, almost no switching). For testing which is faster "
            "here; changes right away.",
            shader_mode_options,
            0u
        );
        graphics_config.add_option_change_callback("android_shader_mode",
            [](recomp::config::ConfigValueVariant cur, recomp::config::ConfigValueVariant, recomp::config::OptionChangeContext) {
                rt64_android_set_single_shader(std::get<uint32_t>(cur) == 1u ? 1 : 0);
            });
        static EnumOptionVector batching_options = {
            {0u, "Off", "Off"},
            {1u, "SameTextures", "Same Textures"},
            {2u, "All", "All"},
        };
        graphics_config.add_enum_option(
            "android_draw_batching",
            "Draw Batching",
            "Runs of things drawn the same way go to the GPU as one draw instead of dozens, which "
            "is what the GPU spends most of its time on here. Same Textures (recommended): only "
            "things using the same textures. All: also things with different textures; faster, "
            "but can show brief wrong textures or white squares on some GPUs. Turning it on or "
            "off takes effect the next time the game starts.",
            batching_options,
            1u
        );
        graphics_config.add_option_change_callback("android_draw_batching",
            [](recomp::config::ConfigValueVariant cur, recomp::config::ConfigValueVariant, recomp::config::OptionChangeContext) {
                rt64_android_set_batch_any_texture(std::get<uint32_t>(cur) == 2u ? 1 : 0);
            });
        graphics_config.add_enum_option(
            "android_overlap_frames",
            "Overlap Frames",
            "Takes effect the next time the game starts. On: the CPU gets the next frame ready "
            "while the GPU is still drawing the last one, instead of waiting for it each time. "
            "Off is the old way, for comparison.",
            onoff_options,
            1u
        );
        graphics_config.add_enum_option(
            "android_early_depth",
            "Early Depth Test",
            "Takes effect the next time the game starts. On: hidden surfaces are skipped before "
            "they're shaded, instead of shading everything and throwing hidden pixels away "
            "afterwards. Same picture. Off is the old way, for comparison.",
            onoff_options,
            1u
        );
        graphics_config.add_enum_option(
            "android_fast_clears",
            "Fast Clears",
            "On: when a frame starts by clearing the whole screen, the GPU starts it cleared "
            "instead of first loading the old picture into its tile memory and then painting over "
            "it. Same picture, less memory traffic. Off is the old way, for comparison.",
            onoff_options,
            1u
        );
        graphics_config.add_option_change_callback("android_fast_clears",
            [](recomp::config::ConfigValueVariant cur, recomp::config::ConfigValueVariant, recomp::config::OptionChangeContext) {
                bt_android_set_fast_clears(std::get<uint32_t>(cur) == 1u);
            });
        graphics_config.add_enum_option(
            "android_frame_pacing_v2",
            "Frame Pacing",
            "Asks the screen to show each frame a whole number of refreshes after the last one, so "
            "motion is evenly spaced (as in the DK64 port). On by default from 0.9.45.",
            onoff_options,
            1u
        );
        graphics_config.add_option_change_callback("android_frame_pacing_v2",
            [](recomp::config::ConfigValueVariant cur, recomp::config::ConfigValueVariant, recomp::config::OptionChangeContext) {
                bt_android_set_frame_pacing(std::get<uint32_t>(cur) == 1u);
            });
        static EnumOptionVector interp_options = {
            {0u, "Normal", "Normal"},
            {1u, "CameraNotBlended", "Camera not blended"},
            {2u, "CameraRotationAware", "Camera rotation-aware"},
            {3u, "OnlyTagged", "Only tagged objects"},
            {4u, "BlendShapes", "Blend shapes"},
            {6u, "GuessObjects", "Guess objects"},
        };
        graphics_config.add_enum_option(
            "android_interp_test",
            "Interpolation Test",
            "For finding the 60 FPS jitter (the Rare and Nintendo logos). Normal: everything blended. "
            "Camera not blended: the camera moves at the game's own rate. Camera rotation-aware: the "
            "camera is blended with its rotation and position separately. Only tagged objects: just "
            "Banjo, the camera and the sky are blended. Blend shapes: as Normal, and objects whose shape "
            "the game changes itself (like the spinning logos) are blended too. Guess objects: as before 0.9.104, "
            "objects other than Banjo and the sky are matched between frames by guesswork instead of by "
            "their own ids (for comparing).",
            interp_options,
            0u
        );
        graphics_config.add_option_change_callback("android_interp_test",
            [](recomp::config::ConfigValueVariant cur, recomp::config::ConfigValueVariant, recomp::config::OptionChangeContext) {
                apply_interp_test(std::get<uint32_t>(cur));
            });
        static EnumOptionVector live_options = {
            {0u, "Off", "Off"},
            {1u, "On", "On"},
        };
        graphics_config.add_enum_option(
            "android_live_log",
            "Live Debug Log",
            "For testing: once a second, writes the frame rate, CPU and GPU load, clocks, memory, "
            "temperature and where you are in the game to the Android log (tag BTLive), so a computer "
            "connected with adb can follow it live (bt-live.bat). Costs almost nothing; leave it off "
            "when you're not testing.",
            live_options,
            0u
        );
        graphics_config.add_option_change_callback("android_live_log",
            [](recomp::config::ConfigValueVariant cur, recomp::config::ConfigValueVariant, recomp::config::OptionChangeContext) {
                apply_live_log(std::get<uint32_t>(cur));
            });
        static EnumOptionVector detail_options = {
            {0u, "Auto", "Auto"},
            {1u, "Always Detailed", "Always Detailed"},
        };
        graphics_config.add_enum_option(
            "android_player_detail",
            "Banjo & Kazooie Detail",
            "Auto: as on the N64, Banjo and Kazooie switch to a simpler model when the camera is far "
            "away. Always Detailed: they keep their detailed model at any distance.",
            detail_options,
            1u
        );
        graphics_config.add_option_change_callback("android_player_detail",
            [](recomp::config::ConfigValueVariant cur, recomp::config::ConfigValueVariant, recomp::config::OptionChangeContext) {
                bt_set_always_detailed(std::get<uint32_t>(cur) == 1u ? 1 : 0);
            });
        static EnumOptionVector draw_distance_options = {
            {0u, "Original", "Original"},
            {1u, "Far", "Far"},
            {2u, "Very Far", "Very Far"},
        };
        graphics_config.add_enum_option(
            "android_draw_distance",
            "Draw Distance",
            "How far away smaller things are still drawn: notes, honeycombs, enemies, props. "
            "Original: as on the N64, they vanish beyond about 50 times their size. "
            "Far: twice as far. Very Far: four times as far. Big things and the level itself are "
            "always drawn. More things on screen costs a little performance.",
            draw_distance_options,
            1u
        );
        graphics_config.add_option_change_callback("android_draw_distance",
            [](recomp::config::ConfigValueVariant cur, recomp::config::ConfigValueVariant, recomp::config::OptionChangeContext) {
                bt_set_draw_distance(int(std::get<uint32_t>(cur)));
            });
        static EnumOptionVector model_detail_options = {
            {0u, "Original", "Original"},
            {1u, "High", "High"},
        };
        graphics_config.add_enum_option(
            "android_model_detail",
            "Model Detail",
            "Original: as on the N64, characters, trees and other models switch to simpler "
            "versions a short way from the camera. High: they keep their detailed versions four "
            "times as far out.",
            model_detail_options,
            1u
        );
        graphics_config.add_option_change_callback("android_model_detail",
            [](recomp::config::ConfigValueVariant cur, recomp::config::ConfigValueVariant, recomp::config::OptionChangeContext) {
                bt_set_model_detail(int(std::get<uint32_t>(cur)));
            });
        static EnumOptionVector full30_options = {
            {0u, "Original", "Original"},
            {1u, "30 Everywhere", "30 Everywhere"},
            {2u, "60 Test", "60 (Test)"},
        };
        graphics_config.add_enum_option(
            "android_full_30",
            "Game Frame Rate",
            "How often the game itself runs (the 60 FPS smoothing works on top of this). "
            "Original: 30 frames a second, and 20 in the places the N64 couldn't keep up. "
            "30 Everywhere: those places run at 30 too. Some of the game counts frames, so "
            "things there may run a little faster; switch back if they do. 60 (Test): the game "
            "itself at 60. It currently runs too fast; it's there to measure why (the log says).",
            full30_options,
            0u
        );
        graphics_config.add_option_change_callback("android_full_30",
            [](recomp::config::ConfigValueVariant cur, recomp::config::ConfigValueVariant, recomp::config::OptionChangeContext) {
                bt_set_full_30(int(std::get<uint32_t>(cur)));
            });
        graphics_config.add_enum_option(
            "android_glitch_capture",
            "Glitch Capture",
            "For testing: keeps the last few seconds of the game screen as small pictures, so a glitch "
            "report (the Glitch button, or both sticks pressed together) also shows the frames just "
            "before and after it. Costs a little performance; leave it off when you're not testing.",
            live_options,
            0u
        );
        graphics_config.add_option_change_callback("android_glitch_capture",
            [](recomp::config::ConfigValueVariant cur, recomp::config::ConfigValueVariant, recomp::config::OptionChangeContext) {
                glitch_capture.store(std::get<uint32_t>(cur) == 1u);
            });
        graphics_config.add_enum_option(
            "android_banjo_shadow",
            "Banjo's Shadow",
            "For testing: Off hides Banjo's shadow, to check whether a glitch is the shadow.",
            live_options,
            1u
        );
        graphics_config.add_option_change_callback("android_banjo_shadow",
            [](recomp::config::ConfigValueVariant cur, recomp::config::ConfigValueVariant, recomp::config::OptionChangeContext) {
                bt_set_shadow_hidden(std::get<uint32_t>(cur) == 1u ? 0 : 1);
            });
        // Developer Options (0.9.118): the performance experiments and testing tools stay out of
        // the way unless they're asked for. Their values still apply while hidden.
        graphics_config.add_enum_option(
            "android_dev_options",
            "Developer Options",
            "Show the testing tools and performance experiments (GPU queues, batching, frame pacing, "
            "the interpolation test, glitch capture, the live debug log, ...). Their settings keep "
            "working while they're hidden.",
            live_options,
            0u
        );
        {
            static const char* const kDevOptions[] = {
                "android_frame_copy", "android_keep_gpu_awake", "android_perf_hints", "android_gpu_queues",
                "android_shader_mode", "android_draw_batching", "android_overlap_frames", "android_early_depth",
                "android_fast_clears", "android_frame_pacing_v2", "android_interp_test", "android_live_log",
                "android_glitch_capture", "android_banjo_shadow",
            };
            for (const char* id : kDevOptions) {
                std::vector<recomp::config::ConfigValueVariant> hide_when{ uint32_t(0) };
                graphics_config.add_option_hidden_dependency(id, "android_dev_options", hide_when);
            }
        }
    }

    auto& touch_config = recompui::config::create_config_tab("Touch", touch_config_id, false);
    add_touch_options(touch_config);
    recompui::config::set_tab_visible(touch_config_id, false);

    const std::string g = recompui::config::general::id;
    const std::string t = touch_config_id;
    namespace gopts = recompui::config::general::options;
    auto header = [](const std::string& text) { Entry e; e.kind = Kind::Header; e.text = text; return e; };
    auto option = [](const std::string& cfg, const std::string& id) { Entry e; e.kind = Kind::Option; e.config_id = cfg; e.option_id = id; return e; };

    Entry configure;
    configure.kind = Kind::Button;
    configure.text = "Configure Inputs";
    configure.description = "Choose which button does what on your controller, or pick the Classic or Modern layout.";
    configure.on_press = []() { recompui::config::set_tab(recompui::config::controls::id); };

    Entry edit_touch;
    edit_touch.kind = Kind::Button;
    edit_touch.text = "Edit Touch Layout";
    edit_touch.description = "Move and resize the on-screen buttons: drag one to move it, pinch or use - and + to resize it. "
        "Add and remove buttons, and save layouts to load later. Each screen shape (landscape, portrait, square) keeps its own layout.";
    edit_touch.on_press = []() { bt_android_edit_touch_layout(); };

    recompui::config::create_layout_tab("Input", "input", {
        header("Inputs"),
        configure,
        option(g, gopts::joystick_deadzone),
        option(g, gopts::rumble_strength),
        header("Camera"),
        option(t, "android_analog_camera"),
        option(t, "android_camera_sensitivity"),
        option(t, "android_camera_invert"),
        option(t, "android_camera_assist"),
        option(t, "android_camera_distance"),
        option(t, "android_fp_right_stick"),
        header("Touch"),
        option(t, "android_touch_controls"),
        edit_touch,
        option(t, "android_drag_camera"),
        option(t, "android_drag_camera_speed"),
        option(t, "android_touch_feedback"),
        header("Dual Screen"),
        option(t, "android_bottom_screen"),
        option(t, "android_bottom_buttons"),
        option(t, "android_bottom_map"),
        option(t, "android_map_style"),
        option(t, "android_map_background"),
        option(t, "android_map_layers"),
        option(t, "android_cutscene_dim"),
    }, { g, t });

    recompui::config::create_sound_tab("Audio");

    // Where saves, settings, mods and the ROM are kept: app storage or a shared folder.
    // Moving them restarts the app, so (like the graphics driver) only from the main menu.
    Entry files;
    files.kind = Kind::Button;
    files.text = "Game Files Location";
    {
        const std::string where = storage_description();
        files.description = "Move your saves, settings, mods and ROM between app storage and a shared folder "
            "(easy to reach from a PC, and kept if the app is uninstalled). Everything is copied, then the app restarts; "
            "only from the main menu."
            + (where.empty() ? std::string() : "<br />Now in " + where + ".");
    }
    files.on_press = []() {
        if (ultramodern::is_game_started()) {
            recompui::open_info_prompt("Game Files Location",
                "The game files can only be moved from the main menu, because the app restarts to use the new place. "
                "Use QUIT > Main Menu, then open Settings > Gameplay > Game Files Location.",
                "OK", []() {});
            return;
        }
        change_storage_location();
    };

    Entry share;
    share.kind = Kind::Button;
    share.text = "Share Log";
    share.description = "Send a log report (app version, device, graphics driver and the game's output from this "
        "and the previous session) to fix a problem. Nothing personal is included. App version: "
        + app_version() + ".";
    share.on_press = []() { share_log(); };

    recompui::config::create_layout_tab("Gameplay", "gameplay", {
        option(g, experience_option),
        header("Storage"),
        files,
        header("Help"),
        share,
    }, { g });

    set_control_defaults();
    set_control_descriptions();
    recompui::config::create_controls_tab("Configure Inputs");
    recompui::config::create_mods_tab();
}

void bt::android::after_config_loaded() {
    {
        recomp::config::Config& graphics = recompui::config::get_graphics_config();
        // Once (0.9.22): Frame Copy's old default, Late, becomes Smart.
        const std::filesystem::path copy_marker = config_file("frame_copy_smart.txt");
        if (!std::filesystem::exists(copy_marker)) {
            const recomp::config::ConfigValueVariant old_mode = graphics.get_option_value("android_frame_copy");
            if (const uint32_t* value = std::get_if<uint32_t>(&old_mode); value != nullptr && *value == 0u) {
                graphics.update_option_value("android_frame_copy", 3u);
                graphics.save_config();
            }
            std::ofstream out{ copy_marker };
            out << "done\n";
        }
        const recomp::config::ConfigValueVariant mode = graphics.get_option_value("android_frame_copy");
        if (const uint32_t* value = std::get_if<uint32_t>(&mode)) {
            apply_frame_copy(*value);
        }
    }
    {
        const recomp::config::ConfigValueVariant mode = recompui::config::get_graphics_config().get_option_value("android_auto_framerate");
        if (const uint32_t* value = std::get_if<uint32_t>(&mode)) {
            apply_auto_framerate(*value);
        }
    }
    {
        const recomp::config::ConfigValueVariant mode = recompui::config::get_graphics_config().get_option_value("android_live_log");
        if (const uint32_t* value = std::get_if<uint32_t>(&mode)) {
            apply_live_log(*value);
        }
    }
    {
        const recomp::config::ConfigValueVariant mode = recompui::config::get_graphics_config().get_option_value("android_glitch_capture");
        if (const uint32_t* value = std::get_if<uint32_t>(&mode)) {
            glitch_capture.store(*value == 1u);
        }
    }
    // Analog Camera: the right stick stops being the C buttons while it's on (the callback keeps
    // this in step when the setting changes).
    recompinput::set_right_analog_suppressed(analog_camera.load());
    {
        const recomp::config::ConfigValueVariant mode = recompui::config::get_graphics_config().get_option_value("android_player_detail");
        if (const uint32_t* value = std::get_if<uint32_t>(&mode)) {
            bt_set_always_detailed(*value == 1u ? 1 : 0);
        }
    }
    {
        const recomp::config::ConfigValueVariant mode = recompui::config::get_graphics_config().get_option_value("android_draw_distance");
        if (const uint32_t* value = std::get_if<uint32_t>(&mode)) {
            bt_set_draw_distance(int(*value));
        }
    }
    {
        const recomp::config::ConfigValueVariant mode = recompui::config::get_graphics_config().get_option_value("android_model_detail");
        if (const uint32_t* value = std::get_if<uint32_t>(&mode)) {
            bt_set_model_detail(int(*value));
        }
    }
    {
        const recomp::config::ConfigValueVariant mode = recompui::config::get_graphics_config().get_option_value("android_full_30");
        if (const uint32_t* value = std::get_if<uint32_t>(&mode)) {
            bt_set_full_30(int(*value));
        }
    }
    {
        const recomp::config::ConfigValueVariant mode = recompui::config::get_graphics_config().get_option_value("android_banjo_shadow");
        if (const uint32_t* value = std::get_if<uint32_t>(&mode)) {
            bt_set_shadow_hidden(*value == 1u ? 0 : 1);
        }
    }
    {
        recomp::config::Config& graphics = recompui::config::get_graphics_config();
        const recomp::config::ConfigValueVariant hints = graphics.get_option_value("android_perf_hints");
        const recomp::config::ConfigValueVariant pacing = graphics.get_option_value("android_frame_pacing_v2");
        const uint32_t* h = std::get_if<uint32_t>(&hints);
        const uint32_t* p = std::get_if<uint32_t>(&pacing);
        const recomp::config::ConfigValueVariant queues = graphics.get_option_value("android_gpu_queues");
        const uint32_t* q = std::get_if<uint32_t>(&queues);
        bt_android_set_shared_gpu_queue(q == nullptr || *q == 1u);
        std::printf("GPU Queues: %s\n", (q == nullptr || *q == 1u) ? "Shared" : "Separate");
        // Once (0.9.28): 0.9.27 had Dynamic Resolution on; it's off by default now.
        {
            const std::filesystem::path dynres_marker = config_file("dynamic_resolution_off.txt");
            if (!std::filesystem::exists(dynres_marker)) {
                graphics.update_option_value("android_dynamic_resolution", 0u);
                graphics.save_config();
                std::ofstream out{ dynres_marker };
                out << "done\n";
            }
        }
        const recomp::config::ConfigValueVariant batching = graphics.get_option_value("android_draw_batching");
        const uint32_t* db = std::get_if<uint32_t>(&batching);
        bt_android_set_draw_batching(db == nullptr || *db != 0u);
        rt64_android_set_batch_any_texture((db != nullptr && *db == 2u) ? 1 : 0);
        std::printf("Draw Batching: %s\n", (db == nullptr || *db == 1u) ? "Same Textures" : ((*db == 2u) ? "All" : "Off"));
        const recomp::config::ConfigValueVariant overlap = graphics.get_option_value("android_overlap_frames");
        const uint32_t* ov = std::get_if<uint32_t>(&overlap);
        bt_android_set_overlap_frames(ov == nullptr || *ov == 1u);
        std::printf("Overlap Frames: %s\n", (ov == nullptr || *ov == 1u) ? "on" : "off");
        const recomp::config::ConfigValueVariant shader_mode = graphics.get_option_value("android_shader_mode");
        const uint32_t* sm = std::get_if<uint32_t>(&shader_mode);
        rt64_android_set_single_shader((sm != nullptr && *sm == 1u) ? 1 : 0);
        std::printf("Shader Mode: %s\n", (sm != nullptr && *sm == 1u) ? "Single" : "Specialized");
        const recomp::config::ConfigValueVariant dynres = graphics.get_option_value("android_dynamic_resolution");
        const uint32_t* dr = std::get_if<uint32_t>(&dynres);
        rt64_android_set_dynamic_resolution((dr != nullptr && *dr == 1u) ? 1 : 0);
        const recomp::config::ConfigValueVariant early = graphics.get_option_value("android_early_depth");
        const uint32_t* ed = std::get_if<uint32_t>(&early);
        rt64_android_set_hardware_depth_clip((ed == nullptr || *ed == 1u) ? 1 : 0);
        std::printf("Dynamic Resolution: %s, Early Depth Test: %s\n", (dr != nullptr && *dr == 1u) ? "on" : "off", (ed == nullptr || *ed == 1u) ? "on" : "off");
        const recomp::config::ConfigValueVariant clears = graphics.get_option_value("android_fast_clears");
        const uint32_t* fc = std::get_if<uint32_t>(&clears);
        bt_android_set_fast_clears(fc == nullptr || *fc == 1u);
        std::printf("Fast Clears: %s\n", (fc == nullptr || *fc == 1u) ? "on" : "off");
        bt_android_set_perf_hints(h != nullptr && *h == 1u);
        bt_android_set_frame_pacing(p != nullptr && *p == 1u);
        {
            const recomp::config::ConfigValueVariant interp = graphics.get_option_value("android_interp_test");
            const uint32_t* m = std::get_if<uint32_t>(&interp);
            apply_interp_test(m != nullptr ? *m : 0u);
        }
        std::printf("Performance Hints: %s, Frame Pacing: %s\n", (h != nullptr && *h == 1u) ? "on" : "off", (p != nullptr && *p == 1u) ? "on" : "off");
        std::fflush(stdout);
    }
    {
        // Once (0.9.24): 0.9.22 switched Keep GPU Awake on; it's off again.
        recomp::config::Config& graphics = recompui::config::get_graphics_config();
        const std::filesystem::path awake_marker = config_file("keep_gpu_awake_off.txt");
        if (!std::filesystem::exists(awake_marker)) {
            graphics.update_option_value("android_keep_gpu_awake", 0u);
            graphics.save_config();
            std::ofstream out{ awake_marker };
            out << "done\n";
        }
        const recomp::config::ConfigValueVariant mode = graphics.get_option_value("android_keep_gpu_awake");
        if (const uint32_t* value = std::get_if<uint32_t>(&mode)) {
            bt_android_set_gpu_keep_awake(*value == 1u);
            std::printf("Keep GPU Awake: %s\n", *value == 1u ? "on" : "off");
            std::fflush(stdout);
        }
    }
    // Once: set-ups made before B backed out of menus get Back (Menu) on B.
    const std::filesystem::path marker = config_file("menu_back_b.txt");
    if (!std::filesystem::exists(marker)) {
        using namespace recompinput;
        const int profile = profiles::get_sp_controller_profile_index();
        const InputField b = InputField::controller_digital(SDL_CONTROLLER_BUTTON_B);
        bool has_b = false;
        for (size_t i = 0; profile >= 0 && i < num_bindings_per_input; i++) {
            has_b = has_b || profiles::get_input_binding(profile, GameInput::BACK_MENU, i) == b;
        }
        if (profile >= 0 && !has_b) {
            profiles::set_input_binding(profile, GameInput::BACK_MENU, 0, b);
            profiles::save_controls_config(recomp::get_config_path() / (recompui::config::controls::id + ".json"));
        }
        std::ofstream out{ marker };
        out << "done\n";
    }
}

void bt::android::on_launcher_first_update() {
    ask_for_experience();
}

// ---- State for the on-screen controls (TouchInput.java) ----------------------------------

// Bit 1: a menu (the launcher, the menu bar, settings) is taking input, so the touch buttons
// are hidden and touches go to it. Bit 2: reserved for a camera mode with its own layout.
// Bit 4: Drag to Move Camera is on. Bit 16: the game has started (not just the launcher).
extern "C" JNIEXPORT jint JNICALL
Java_io_github_bownz_btrecomp_TouchInput_nativeUiState(JNIEnv*, jclass) {
    jint bits = 0;
    if (recompui::is_context_capturing_input()) {
        bits |= 1;
    }
    if (drag_camera.load()) {
        bits |= 4;
    }
    if (ultramodern::is_game_started()) {
        bits |= 16;
    }
    return bits;
}

// Camera Drag Speed, 1 (slowest) to 5 (fastest).
extern "C" JNIEXPORT jint JNICALL
Java_io_github_bownz_btrecomp_TouchInput_nativeDragSpeed(JNIEnv*, jclass) {
    return drag_camera_speed.load();
}

// Touch Feedback: 0 off, 1 light, 2 medium, 3 strong.
extern "C" JNIEXPORT jint JNICALL
Java_io_github_bownz_btrecomp_TouchInput_nativeTouchFeedback(JNIEnv*, jclass) {
    return touch_feedback.load();
}

// Bit 1 Bottom Screen Buttons, bit 2 Dim During Cutscenes, bit 4 Video > Show FPS, bit 8 buttons
// slide in while Z is held, bit 16 Bottom Screen Map off, bit 32 Map Style Classic, 64 Plain
// background, 128 Illustrated, 256 Map Layers off, 512 Video > Glitch Capture on.
extern "C" JNIEXPORT jint JNICALL
Java_io_github_bownz_btrecomp_GameState_nativeBottomSettings(JNIEnv*, jclass) {
    const int buttons = bottom_buttons.load();
    return (buttons != 0 ? 1 : 0) | (cutscene_dim.load() ? 2 : 0) | (show_fps.load() ? 4 : 0) | (buttons == 2 ? 8 : 0) | (bottom_map.load() ? 0 : 16) | (map_style.load() == 1 ? 32 : 0) | (map_background.load() == 1 ? 64 : 0) | (map_style.load() == 2 ? 128 : 0)
        | (map_layers.load() ? 0 : 256) | (glitch_capture.load() ? 512 : 0);
}


// Analog Camera (0.9.85; src/recomp_api.cpp tooie_analog_camera, and the C-Up / C-Down kept in
// src/main.cpp). The right stick's sideways push, -1..1 (deadzone applied; inverted if asked),
// and the camera speed setting 1..5. Returns 0 while the Analog Camera is off.
// Camera Assist (0.9.97; src/bt_camera.cpp): 1 when on.
extern "C" int bt_camera_assist(void) {
    return camera_assist.load() ? 1 : 0;
}

// Camera Distance (0.9.101; src/bt_camera.cpp): 0 Steady, 1 Game's.
extern "C" int bt_fp_right_stick(void) {
    return fp_right_stick.load() ? 1 : 0;
}

extern "C" int bt_camera_distance_mode(void) {
    return camera_distance.load();
}

extern "C" int bt_analog_camera_stick(float* x, float* y, int* sensitivity) {
    if (!analog_camera.load()) return 0;
    float sx = 0.0f, sy = 0.0f;
    recompinput::get_right_analog(0, &sx, &sy);
    if (camera_invert_x.load()) sx = -sx;
    if (x != nullptr) *x = sx;
    if (y != nullptr) *y = sy;
    if (sensitivity != nullptr) *sensitivity = camera_sensitivity.load();
    return 1;
}
