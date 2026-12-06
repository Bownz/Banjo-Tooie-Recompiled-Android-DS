#ifndef __TOOIE_RECOMP_H__
#define __TOOIE_RECOMP_H__

// Host-side bridge functions referenced from the recompiler config's
// `[[patches.hook]]` entries. Every generated `funcs_*.c` includes this header
// via the config's `recomp_include`, so these declarations must be valid C.

#include <stdint.h>

#include "recomp.h"

#ifdef __cplusplus
extern "C" {
#endif

// Boot-stage bridges. Tooie's boot loader places core1 and core2 directly into
// their final RDRAM ranges without a PI DMA the runtime can observe, so both
// sections are registered explicitly; the boot's own PI DMA is routed through
// the runtime's ROM image.
void tooie_boot_pi_raw_start_dma(uint8_t* rdram, recomp_context* ctx);
void tooie_boot_register_core1(uint8_t* rdram, recomp_context* ctx);
void tooie_boot_register_core2(uint8_t* rdram, recomp_context* ctx);

// Supplied for the boot-prefixed copies of libultra whose hardware-facing
// implementations cannot run on the host.
void tooie_rom_read_word(uint8_t* rdram, recomp_context* ctx);

// Supplies the per-overlay relocation XOR key that func_80082088 would
// otherwise read from the cartridge via PI MMIO.
void tooie_overlay_read_relocation_key(uint8_t* rdram, recomp_context* ctx);

// Keep N64ModernRuntime's loaded-function map in sync with Tooie's own overlay
// loader / unloader / heap-defragmentation paths.
void tooie_register_loaded_overlay(uint8_t* rdram, recomp_context* ctx);
void tooie_unregister_loaded_overlay(uint8_t* rdram, recomp_context* ctx);
void tooie_reregister_shifted_overlay(uint8_t* rdram, recomp_context* ctx);

// Bounded diagnostic hook points in the overlay loader path. Currently inert.
void tooie_trace_overlay_loader(uint8_t* rdram, recomp_context* ctx,
                                uint32_t stage);

// TEMPORARY diagnostics (see AGENTS.md "Instrumentation to remove before
// shipping").
void tooie_probe(uint8_t* rdram, recomp_context* ctx, uint32_t id);
void tooie_probe_slot(uint8_t* rdram, recomp_context* ctx, uint32_t id);
void tooie_probe_ret(uint8_t* rdram, recomp_context* ctx, uint32_t id);
void tooie_probe_ptr(uint8_t* rdram, recomp_context* ctx, uint32_t id);
void tooie_probe_ea(uint8_t* rdram, recomp_context* ctx, uint32_t offset);
void tooie_probe_slot_table(uint8_t* rdram, recomp_context* ctx);
void tooie_probe_create(uint8_t* rdram, recomp_context* ctx);
void tooie_probe_actor_setup(uint8_t* rdram, recomp_context* ctx);
void tooie_probe_dispatch(uint8_t* rdram, recomp_context* ctx);
void tooie_probe_kseg1_entry(uint8_t* rdram, recomp_context* ctx);
void tooie_probe_record_free(uint8_t* rdram, recomp_context* ctx);
void tooie_probe_task_dispatch(uint8_t* rdram, recomp_context* ctx,
                               uint32_t id);
void tooie_probe_gate(uint8_t* rdram, recomp_context* ctx);

// Gives the cooperative scheduler a preemption point inside Tooie's
// level-transition cleanup sweep, which otherwise spins forever waiting for a
// sound-object release delivered as an external runtime message.
void tooie_yield_pending_sound(uint8_t* rdram, recomp_context* ctx);

// Clears the runtime's RDP freeze bit when Tooie signals the frame barrier.
void tooie_clear_dp_freeze(uint8_t* rdram, recomp_context* ctx);

// Widens only the camera's horizontal visibility planes for RT64 Expand.
// Called at the end of func_800CAF34 before it restores s0 (the camera).
void tooie_expand_frustum(uint8_t* rdram, recomp_context* ctx);

// Expand-only complete bounds around the shared composite-pickup bowl draw.
void tooie_expand_pickup_scope(uint8_t* rdram, recomp_context* ctx, uint32_t stage);
void tooie_expand_pickup_radius(uint8_t* rdram, recomp_context* ctx);

// RT64 interpolation metadata. The game emits none of its own, so every
// transform looks new to RT64 and it blends matrices that do not correspond,
// which distorts the player model above the game's own frame rate. These add
// transform-group identities around the player's root and bone matrices
// without touching a single game matrix; see src/recomp_api.cpp.
void tooie_rt64_begin_frame(uint8_t* rdram, recomp_context* ctx);
void tooie_rt64_player_scope(uint8_t* rdram, recomp_context* ctx,
                             uint32_t stage);
// func_800DE498's position argument, for the object transform ids (0.9.104).
void tooie_rt64_model_pos(uint8_t* rdram, recomp_context* ctx);
void tooie_rt64_push_player_root(uint8_t* rdram, recomp_context* ctx);
void tooie_rt64_pop_player_root(uint8_t* rdram, recomp_context* ctx);
void tooie_rt64_push_player_bone(uint8_t* rdram, recomp_context* ctx);
void tooie_rt64_pop_player_bone(uint8_t* rdram, recomp_context* ctx);
void tooie_rt64_sky_scope(uint8_t* rdram, recomp_context* ctx, uint32_t stage);
void tooie_rt64_sky_layer(uint8_t* rdram, recomp_context* ctx);
void tooie_rt64_tag_projection(uint8_t* rdram, recomp_context* ctx,
                               uint32_t kind, uint32_t cursor_address);
void tooie_dump(uint8_t* rdram, uint32_t addr);

// Analog Camera (0.9.85): the right stick turns the camera through the game's own C-Left /
// C-Right turn (func_801111D0), every frame, where func_800A4878 would check those buttons.
// Returns 1 when it turned the camera (the C-button checks are then skipped).
int tooie_analog_camera(uint8_t* rdram, recomp_context* ctx);
// The camera's turn speed for that turn (func_80111154 passes 75.0f): faster while the stick
// is pushed further. Takes and returns the float's bits.
uint32_t tooie_camera_turn_speed(uint32_t game_speed_bits);
// Our own Analog Camera (0.9.86): at the end of func_800CA628 (the viewport's position and
// rotation setter), replaces what the game wrote with our orbit camera while it's allowed.
void tooie_own_camera(uint8_t* rdram, recomp_context* ctx);
// The game's centre-camera button, about to turn its camera behind Banjo (0.9.89).
void tooie_camera_recenter(uint8_t* rdram, recomp_context* ctx);
// Banjo's shadow: a steep floor normal (a silo's rim, a wall) taken as straight up (0.9.103).
void tooie_shadow_normal(uint8_t* rdram, recomp_context* ctx);
void tooie_unit_normal(uint8_t* rdram, recomp_context* ctx);
void tooie_shadow_draw(uint8_t* rdram, recomp_context* ctx);
void tooie_draw_distance(uint8_t* rdram, recomp_context* ctx);
void tooie_model_lod(uint8_t* rdram, recomp_context* ctx);
void tooie_frame_divisor(uint8_t* rdram, recomp_context* ctx);
void tooie_frames_elapsed(uint8_t* rdram, recomp_context* ctx);
void tooie_actor_shadow_draw(uint8_t* rdram, recomp_context* ctx);
void tooie_model_draw_probe(uint8_t* rdram, recomp_context* ctx);
int tooie_projected_shadow(uint8_t* rdram, recomp_context* ctx);
// Diagnostics (0.9.90): which of func_800A4878's checks kept the camera from turning this frame
// (1 func_800A4D40, 2 func_8009CC68, 3 func_800F65D0, 4 the byte at (player+0x38)+0x3B).
// Inserted by hand in RecompiledFuncs/funcs_23.c (not in banjotooie.us.toml: they sit inside
// branch bodies).
void tooie_camera_gate(int which);

// TEMPORARY: report every indirect dispatch with the host caller, so a
// `Failed to find function at <vram>` can be attributed to the generated
// function that made the call. Callers are symbolized against the linker map.
recomp_func_t* tooie_lookup_func(int32_t vram);

#ifdef __cplusplus
}
#endif

#undef LOOKUP_FUNC
#define LOOKUP_FUNC(val) tooie_lookup_func((int32_t)(val))

#endif
