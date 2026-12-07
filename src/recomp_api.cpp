// Host-side implementation of Tooie's overlay syscall subsystem.
//
// Tooie enters a relocatable overlay through a MIPS `syscall` instruction in
// the `overlay_syscalls` table (0x80082540). N64Recomp emits every such
// instruction as `recomp_syscall_handler(rdram, ctx, <thunk vram>)`, and
// nothing in N64ModernRuntime defines that function (Banjo-Kazooie has no
// syscalls, so BanjoRecomp never links it).
//
// The design mirrors the retail `syscall_handler` (0x80081E74):
//
//   1. First entry: the thunk word is still the raw `syscall`. Restore the
//      exception path's `$t0` contract (the faulting thunk address) and run the
//      game's own recompiled `syscall_handler`. That performs the real overlay
//      load (`ovl_load`), relocation, and then patches the thunk into
//      `j overlay+0x10` via `func_80081F64`.
//
//   2. Re-entry: the thunk word is now that `j`. Decode the trampoline, read
//      the requested entrypoint offset from the delay slot, and dispatch
//      natively through librecomp's loaded-function map.
//
// The `jr $t0` tail of `syscall_handler` cannot be left to the recompiled
// handler: N64Recomp emits `LOOKUP_FUNC(ctx->r8)` there, and on first entry
// `$t0` is the thunk address rather than a function. A `[[patches.hook]]` at
// 0x80081F5C replaces that tail with a call back into this function.

#include <atomic>
#ifdef __ANDROID__
#include <android/log.h>
#endif
#include <mutex>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <vector>
#include <unordered_map>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <span>
#include <thread>

#include "funcs.h"
#include "recomp.h"
#include "register_overlays.hpp"
#include "tooie_recomp.h"
#include "tooie_visibility.hpp"

// CIC-NUS-6105 challenge/response, vendored by RT64's mupen64plus-core copy.
extern "C" {
#include "mupen64plus-core/src/device/pif/n64_cic_nus_6105.h"
}

#include "librecomp/addresses.hpp"
#include "librecomp/game.hpp"
#include "librecomp/overlays.hpp"
#include "ultramodern/config.hpp"
#include "ultramodern/ultramodern.hpp"

// --- Host backtraces, for the diagnostics below -----------------------------
//
// Several probes print the *host* call stack, because the generated C calls the
// guest's callees as plain C functions: the host stack names the recompiled
// functions that led to a call, where the guest `$ra` cannot (see the note in
// `tooie_probe_slot_table`).
//
// The two platforms need different primitives, so the probes go through these
// two helpers rather than calling either directly. On Windows the frames are
// made image-relative with the linker's `__ImageBase`, so they symbolize
// against `build-cmake/BanjoTooieRecompiled.map`; on ELF there is no image base
// and the values are absolute, for `addr2line`.
#if defined(_WIN32)
// The linker-provided image base, used to turn a host return address into
// an image RVA that `build-cmake/BanjoTooieRecompiled.map` can symbolize.
extern "C" const char __ImageBase;

// ntdll, linked by the CRT's default libraries.
extern "C" __declspec(dllimport) unsigned short __stdcall
RtlCaptureStackBackTrace(unsigned long frames_to_skip,
                         unsigned long frames_to_capture,
                         void** back_trace, unsigned long* back_trace_hash);

inline unsigned short host_backtrace(void** frames, unsigned count) {
    return RtlCaptureStackBackTrace(0, count, frames, nullptr);
}

inline uintptr_t host_image_base() {
    return reinterpret_cast<uintptr_t>(&__ImageBase);
}
#elif defined(__ANDROID__)
// Android's libc only has backtrace(3) from API 33, and the app supports API 28, so walk
// the stack with the unwinder instead. The frames are absolute, as on Linux.
#include <unwind.h>

struct HostBacktraceState {
    void** frames;
    unsigned count;
    unsigned captured;
};

inline _Unwind_Reason_Code host_backtrace_frame(_Unwind_Context* context, void* arg) {
    auto* state = static_cast<HostBacktraceState*>(arg);
    if (state->captured >= state->count) {
        return _URC_END_OF_STACK;
    }
    const uintptr_t pc = _Unwind_GetIP(context);
    if (pc != 0) {
        state->frames[state->captured++] = reinterpret_cast<void*>(pc);
    }
    return _URC_NO_REASON;
}

inline unsigned short host_backtrace(void** frames, unsigned count) {
    HostBacktraceState state{ frames, count, 0 };
    _Unwind_Backtrace(host_backtrace_frame, &state);
    return static_cast<unsigned short>(state.captured);
}

inline uintptr_t host_image_base() { return 0; }
#else
#include <execinfo.h>

inline unsigned short host_backtrace(void** frames, unsigned count) {
    const int captured = ::backtrace(frames, static_cast<int>(count));
    return captured > 0 ? static_cast<unsigned short>(captured) : 0;
}

inline uintptr_t host_image_base() { return 0; }
#endif

namespace {

constexpr uint32_t kSyscallInstructionMask = 0xFC00003FU;
constexpr uint32_t kSyscallInstruction = 0x0000000CU;

constexpr uint32_t kJumpInstructionMask = 0xFC000000U;
constexpr uint32_t kJumpInstruction = 0x08000000U;
constexpr uint32_t kJumpTargetMask = 0x03FFFFFFU;

constexpr uint32_t kOverlayTrampolineOffset = 0x10U;
constexpr uint32_t kOverlayEntrypointTableOffset = 0x38U;
constexpr uint32_t kOverlayEntrypointCountOffset = 0x08U;
constexpr uint32_t kOverlayRelocationCountOffset = 0x0AU;
constexpr uint32_t kOverlaySecondaryRelocationCountOffset = 0x0CU;
constexpr uint32_t kOverlayNameLengthOffset = 0x0EU;
constexpr uint32_t kOverlayIndexOffset = 0x2CU;
constexpr uint32_t kOverlayRuntimeStateOffset = 0x32U;
constexpr uint32_t kOverlayRomRelocationKeyTableOffset = 0x40U;
constexpr uint16_t kOverlayAutoUnloadInstructionBit = 0x1000U;

constexpr uint32_t kCartridgeRomAddressMask = 0x0FFFFFFFU;
constexpr uint32_t kRdramStart = 0x80000000U;
constexpr uint32_t kRdramEnd = 0x80800000U;

// Boot-time constants. core1 and core2 are both inflated directly into their
// final RDRAM ranges by Tooie's own boot loader (core1 by the inflated image's
// entry point, core2 by the generic decompressor `func_80019EC0`), so the
// runtime's PI layer never observes a DMA and both sections must be registered
// explicitly or every indirect call into them fails in `LOOKUP_FUNC`.
constexpr gpr kOsRead = 0;
constexpr gpr kOsWrite = 1;

// PIF request block layout, as used by Tooie's SI submission helper at
// 0x8007D850 (func_8001E048 zeroes 0x40 bytes and sets status 0x02 to request
// a CIC challenge).
constexpr uint32_t kPifStatusOffset = 0x3FU;
constexpr uint32_t kCicChallengeOffset = 0x30U;
constexpr uint32_t kCicChallengeBytes = 0x0FU;
constexpr uint32_t kCicChallengeNibbles = kCicChallengeBytes * 2U;
constexpr uint8_t kPifCicChallenge = 0x02U;
constexpr uint32_t kCore1RomStart = 0x01E29B60U;
constexpr int32_t kCore1Vram = static_cast<int32_t>(0x80012030U);
constexpr uint32_t kCore1Size = 0x00031350U;
constexpr uint32_t kCore2RomStart = 0x01E5AEB0U;
constexpr int32_t kCore2Vram = static_cast<int32_t>(0x800815C0U);
constexpr uint32_t kCore2Size = 0x000A5170U;
constexpr gpr kCicBootWord1 = 0xFFFFFFFF802FB1F4ULL;
constexpr gpr kCicBootWord2 = 0xFFFFFFFF802FE1C0ULL;
constexpr uint32_t kCicBootValue1 = 0xAD090010U;
constexpr uint32_t kCicBootValue2 = 0xAD170014U;

// core1's `__osViCurr` (decomp/symbol_addrs.us.txt), the guest-side VI context
// pointer libultra's `__osViGetCurrentContext` returns.
constexpr uint32_t kOsViCurrAddress = 0x80041540U;

uint32_t align_up(uint32_t value, uint32_t alignment) {
    return (value + alignment - 1U) & ~(alignment - 1U);
}

// TEMPORARY diagnostics: the overlay traces below fire on every dispatch. A
// game that enters a dispatch loop turns them into a flood that buries every
// other message, so cap each site and say once that it stopped reporting.
#ifdef __ANDROID__
// Android keeps the session log for Share Log; thousands of trace lines push out everything else.
constexpr uint32_t kTracePrintLimit = 40U;
#else
constexpr uint32_t kTracePrintLimit = 2000U;
#endif

bool should_trace(uint32_t& counter) {
    const uint32_t index = counter++;
    if (index < kTracePrintLimit) {
        return true;
    }
    if (index == kTracePrintLimit) {
        std::fprintf(stderr,
                     "  ... this trace site is now suppressed (further "
                     "occurrences are not printed)\n");
        std::fflush(stderr);
    }
    return false;
}

// Mirrors the field walk the retail loader uses to find the relocated code
// block inside a loaded overlay struct.
uint32_t get_overlay_code_base(uint8_t* rdram, const gpr overlay_address) {
    uint32_t cursor = static_cast<uint32_t>(overlay_address) +
        kOverlayEntrypointTableOffset;
    cursor += static_cast<uint32_t>(
        MEM_HU(kOverlayEntrypointCountOffset, overlay_address)) * sizeof(uint32_t);
    cursor += MEM_BU(kOverlayNameLengthOffset, overlay_address);
    cursor = align_up(cursor, alignof(uint32_t));
    cursor += static_cast<uint32_t>(
        MEM_HU(kOverlayRelocationCountOffset, overlay_address)) * sizeof(uint16_t);
    cursor = align_up(cursor, alignof(uint32_t));
    cursor += static_cast<uint32_t>(
        MEM_HU(kOverlaySecondaryRelocationCountOffset, overlay_address)) * sizeof(uint32_t);
    return align_up(cursor, 0x10U);
}

} // namespace

extern "C" void tooie_rom_read_word(uint8_t* rdram, recomp_context* ctx) {
    const uint32_t rom_address = static_cast<uint32_t>(ctx->r4);
    const bool is_kseg1_cartridge_address =
        (rom_address & 0xF0000000U) == 0xB0000000U;
    const uint32_t rom_offset = is_kseg1_cartridge_address
        ? rom_address & kCartridgeRomAddressMask
        : rom_address;
    const gpr destination = ctx->r5;
    const std::span<const uint8_t> rom = recomp::get_rom();

    if (rom_offset > rom.size() ||
        sizeof(uint32_t) > rom.size() - rom_offset) {
        std::fprintf(stderr,
            "[Tooie] ROM PIO exceeds ROM: offset=0x%08X ROM=0x%zX\n",
            rom_offset, rom.size());
        ctx->r2 = static_cast<gpr>(-1);
        return;
    }

    recomp::do_rom_pio(rdram, destination, recomp::rom_base | rom_offset);
    ctx->r2 = 0;
}

// Tooie's boot-local __osPiRawStartDma receives a ROM offset rather than a
// physical cartridge address; the original libultra routine ORs that offset
// with osRomBase before programming the PI registers. N64ModernRuntime owns the
// selected ROM bytes, so perform the equivalent synchronous copy directly.
extern "C" void tooie_boot_pi_raw_start_dma(uint8_t* rdram,
                                            recomp_context* ctx) {
    const gpr direction = ctx->r4;
    const uint32_t device_address = static_cast<uint32_t>(ctx->r5);
    const gpr dram_address = ctx->r6;
    const uint32_t size = static_cast<uint32_t>(ctx->r7);
    const std::span<const uint8_t> rom = recomp::get_rom();

    if (direction != kOsRead) {
        std::fprintf(stderr,
            "[Tooie] Unsupported boot PI DMA direction %lld\n",
            static_cast<long long>(direction));
        ctx->r2 = static_cast<gpr>(-1);
        return;
    }

    if (device_address > rom.size() || size > rom.size() - device_address) {
        std::fprintf(stderr,
            "[Tooie] Boot PI DMA exceeds ROM: offset=0x%08X size=0x%08X "
            "ROM=0x%zX\n",
            device_address, size, rom.size());
        ctx->r2 = static_cast<gpr>(-1);
        return;
    }

    recomp::do_rom_read(rdram, dram_address,
                        recomp::rom_base | device_address, size);
    std::fprintf(stderr,
        "[probe-dma] dir=%d dev=0x%08X dram=0x%08X size=0x%X\n",
        (int)direction, device_address, (uint32_t)dram_address, size);
    std::fflush(stderr);
    ctx->r2 = 0;
}

extern "C" void tooie_probe(uint8_t* rdram, recomp_context* ctx, uint32_t id) {
    (void)rdram;
    std::fprintf(stderr,
        "[probe%u] a0=0x%08X a1=0x%08X a2=0x%08X a3=0x%08X s6=0x%08X s7=0x%08X "
        "sp=0x%08X ra=0x%08X\n",
        id, (uint32_t)ctx->r4, (uint32_t)ctx->r5, (uint32_t)ctx->r6,
        (uint32_t)ctx->r7, (uint32_t)ctx->r22, (uint32_t)ctx->r23,
        (uint32_t)ctx->r29, (uint32_t)ctx->r31);
    std::fflush(stderr);
}

extern "C" void tooie_probe_slot(uint8_t* rdram, recomp_context* ctx,
                                 uint32_t id) {
    (void)rdram;
    std::fprintf(stderr,
        "[slot%u] sp=0x%08X *(sp+0x1C)=0x%08X *(sp+0x18)=0x%08X\n",
        id, (uint32_t)ctx->r29, (uint32_t)MEM_W(0x1C, ctx->r29),
        (uint32_t)MEM_W(0x18, ctx->r29));
    std::fflush(stderr);
}

extern "C" void tooie_probe_ret(uint8_t* rdram, recomp_context* ctx,
                                uint32_t id) {
    (void)rdram;
    std::fprintf(stderr,
        "[ret%u] v0=0x%08X flag=0x%08X s7=0x%08X fp=0x%08X gp=0x%08X\n",
        id, (uint32_t)ctx->r2, (uint32_t)MEM_W(0xA70, ctx->r29),
        (uint32_t)ctx->r23, (uint32_t)ctx->r30, (uint32_t)ctx->r28);
    std::fflush(stderr);
}

// TEMPORARY diagnostic: print a leaf function's a0/ra.
extern "C" void tooie_probe_ptr(uint8_t* rdram, recomp_context* ctx,
                                uint32_t id) {
    (void)rdram;
    static int count = 0;
    if (count++ < 80) {
        std::fprintf(stderr,
            "[ptr%u] a0=0x%08X a1=0x%08X ra=0x%08X sp=0x%08X\n",
            id, (uint32_t)ctx->r4, (uint32_t)ctx->r5, (uint32_t)ctx->r31,
            (uint32_t)ctx->r29);
        std::fflush(stderr);
    }
}

// TEMPORARY diagnostic: print the effective address of `lw reg, offset(a0)`.
extern "C" void tooie_probe_ea(uint8_t* rdram, recomp_context* ctx,
                               uint32_t offset) {
    (void)rdram;
    static int count = 0;
    if (count++ < 60) {
        const uint64_t sum = static_cast<uint64_t>(ctx->r4) + offset;
        const uint64_t ea = sum - 0xFFFFFFFF80000000ULL;
        std::fprintf(stderr,
            "[ea] a0=0x%016llX off=0x%X sum=0x%016llX rdram_off=0x%llX "
            "guest=0x%08X\n",
            static_cast<unsigned long long>(ctx->r4), offset,
            static_cast<unsigned long long>(sum),
            static_cast<unsigned long long>(ea),
            static_cast<uint32_t>(ea + 0x80000000ULL));
        std::fflush(stderr);
    }
}

// TEMPORARY diagnostic: the record destructor's slot unlink.
//
// `func_800205D0(record)` is the only writer that clears a slot's *value* word:
// it reads `record + 0x30` (the slot address the creator stored there) and, if
// the slot still points back at this record, zeroes it. The level-load gate
// (`func_800C2AB8` -> `func_800C269C`) refuses an entry while its slot's value
// is non-zero, so if this never runs for the stuck records, the gate spins
// forever. Logging every call answers that directly.
extern "C" void tooie_probe_record_free(uint8_t* rdram, recomp_context* ctx) {
    (void)rdram;
    static uint32_t calls = 0;
    // `ctx->r4` is already sign-extended to a 64-bit gpr, which is what
    // `MEM_W` needs; truncating it to 32 bits and passing that back in
    // underflows the address computation and reads host memory before RDRAM.
    const gpr record = ctx->r4;
    const gpr slot_ptr = record ? MEM_W(0x30, record) : 0;
    const gpr slot_value = slot_ptr ? MEM_W(0x0, slot_ptr) : 0;
    const gpr frame = MEM_W(0, 0xFFFFFFFF800459C8ULL);
    if (calls < 40U) {
        std::fprintf(stderr,
            "[rec-free] #%u frame=%u record=0x%08X slot_ptr=0x%08X "
            "slot_value=0x%08X\n",
            calls, static_cast<uint32_t>(frame), static_cast<uint32_t>(record),
            static_cast<uint32_t>(slot_ptr),
            static_cast<uint32_t>(slot_value));
        std::fflush(stderr);
    }
    ++calls;
}

// TEMPORARY diagnostic: the gfx-task callback chain that retires records.
//
// `func_8001ED68(task)` is a task callback with no static caller -- it is
// reached through the task machinery. For a non-audio task it calls
// `func_8001EE34(task + 0x28)`, the gfx-record manager, whose only path to the
// record destructor (`func_800200B8` -> `func_800205D0`, the sole writer that
// clears an effect slot's value word) is inside it. If neither runs, records
// are created and never retired, so the level-load gate never sees a free slot.
extern "C" void tooie_probe_task_dispatch(uint8_t* rdram, recomp_context* ctx,
                                          uint32_t id) {
#ifdef __ANDROID__
    // Per-frame upstream diagnostic (with a host backtrace): off on Android, where it
    // floods the session log and logcat and costs time every frame.
    (void)rdram; (void)ctx;
    return;
#endif
    (void)rdram;
    // One counter per probe id: sharing a single static across both hooks made
    // the first hook consume the whole print budget and the second look dead.
    static uint32_t calls[4] = {0, 0, 0, 0};
    static uint32_t seen[4] = {0, 0, 0, 0};
    if (id >= 4U) {
        return;
    }
    ++seen[id];
    const gpr frame = MEM_W(0, 0xFFFFFFFF800459C8ULL);
    // Print the first few calls and then once per frame change, so the log
    // shows whether the callback is still being driven *after* the game stops
    // advancing frames (a frozen frame counter with no further prints means the
    // task pipeline itself has stopped).
    static uint32_t last_frame[4] = {0xFFFFFFFFU, 0xFFFFFFFFU, 0xFFFFFFFFU,
                                     0xFFFFFFFFU};
    const bool frame_changed =
        static_cast<uint32_t>(frame) != last_frame[id];
    if (calls[id] < 12U || frame_changed) {
        std::fprintf(stderr, "[task%u] #%u frame=%u a0=0x%08X\n", id,
                     seen[id], static_cast<uint32_t>(frame),
                     static_cast<uint32_t>(ctx->r4));
        if (id == 1U && calls[id] < 12U) {
            const uintptr_t base = host_image_base();
            void* frames[10]{};
            const unsigned short n = host_backtrace(frames, 10);
            std::fprintf(stderr, "[task%u] host frames=%u:", id, n);
            for (unsigned i = 0; i < n; ++i) {
                std::fprintf(stderr, " 0x%zX",
                             reinterpret_cast<uintptr_t>(frames[i]) - base);
            }
            std::fprintf(stderr, "\n");
        }
        std::fflush(stderr);
    }
    last_frame[id] = static_cast<uint32_t>(frame);
    ++calls[id];
}

// Gives the cooperative scheduler a preemption point inside a pure-MIPS spin.
//
// `func_800C2AB8` is Tooie's level-transition cleanup: it sweeps object IDs
// 1..59 and retries the whole sweep while any type-3 entry is still pending.
// An entry is pending while its object-sound result slot is non-null, and that
// slot is released by the synthesizer player's event callback
// (`func_8001ED68` -> `func_8001EE34` -> `func_800200B8` -> `func_800205D0`),
// which is delivered to this thread as an external runtime message.
//
// On hardware that loop is preemptible, so the callback gets to run and the
// sweep terminates. The pinned N64ModernRuntime is cooperative and has no
// preemption point inside generated code, so the spin never delivers the
// message and the sweep retries forever -- measured: >1e9 iterations with game
// frame 1022 frozen, sound slot 2 still holding record 0x8005C0D8.
//
// Give the runtime one bounded scheduling point per sweep pass that still
// reports pending work. This changes neither the loop condition nor the object
// lifetimes; it only lets the message that releases the sound be delivered.
// `yield_self_1ms` is the runtime's own timed external-message drain followed
// by its priority check.
extern "C" void yield_self_1ms(uint8_t* rdram);

extern "C" void tooie_yield_pending_sound(uint8_t* rdram, recomp_context* ctx) {
    // `s3` counts the entries this pass refused, i.e. the work still pending.
    // When it is zero the sweep is about to return, so there is nothing to wait
    // for and yielding would only slow the normal path down.
    if (ctx->r19 == 0) {
        return;
    }
    static uint32_t yields = 0;
    if (yields == 64U) {
        std::fprintf(stderr,
            "[Tooie] sound-release spin: 64 scheduling points at frame %u "
            "(still converging)\n",
            static_cast<uint32_t>(MEM_W(0, 0xFFFFFFFF800459C8ULL)));
        std::fflush(stderr);
    }
    ++yields;
    yield_self_1ms(rdram);
}

// TEMPORARY diagnostic: the level-load gate's accept/refuse decision.
//
// Hooked at `0x800C2B28` in `func_800C2AB8`, i.e. immediately before
// `beql $v0, $zero, L_800C2B44`. At that point `r2` holds
// `func_800C269C(s2)`'s result and `r18` the entry index being swept, so this
// prints exactly which entries the gate accepts and which it refuses, and how
// many times each is retried. That distinguishes "the sweep is retrying one
// stuck entry forever" from "the sweep is progressing".
extern "C" void tooie_probe_gate(uint8_t* rdram, recomp_context* ctx) {
    (void)rdram;
    static uint32_t calls = 0;
    static uint32_t last_index = 0xFFFFFFFFU;
    static uint32_t last_result = 0xFFFFFFFFU;
    const uint32_t index = static_cast<uint32_t>(ctx->r18) & 0xFFU;
    const uint32_t result = static_cast<uint32_t>(ctx->r2);
    const gpr frame = MEM_W(0, 0xFFFFFFFF800459C8ULL);
    const bool changed = index != last_index || result != last_result;
    const bool periodic = calls != 0U && (calls % 200000U) == 0U;
    // Only the first calls now: printing every change flooded the log (and the game thread)
    // on each area load (13 Nov, 60 FPS work).
    if (calls < 40U || periodic) {
        std::fprintf(stderr,
            "[gate] #%u frame=%u index=%u result=%u%s\n", calls,
            static_cast<uint32_t>(frame), index, result,
            changed ? "" : " (repeat)");
        std::fflush(stderr);
    }
    last_index = index;
    last_result = result;
    ++calls;
}

// TEMPORARY diagnostic: entry probe for suexpression_entrypoint_10. Prints the
// entry arguments and the host call stack, which names the recompiled functions
// that led here.
extern "C" void tooie_probe_kseg1_entry(uint8_t* rdram, recomp_context* ctx) {
#ifdef __ANDROID__
    // Per-frame upstream diagnostic (with a host backtrace): off on Android, where it
    // floods the session log and logcat and costs time every frame.
    (void)rdram; (void)ctx;
    return;
#endif
    (void)rdram;
    std::fprintf(stderr,
        "[entry-probe] a0=0x%016llX a1=0x%016llX a2=0x%016llX a3=0x%016llX "
        "sp=0x%016llX ra=0x%08X\n",
        (unsigned long long)ctx->r4, (unsigned long long)ctx->r5,
        (unsigned long long)ctx->r6, (unsigned long long)ctx->r7,
        (unsigned long long)ctx->r29, (uint32_t)ctx->r31);
    void* frames[16]{};
    const unsigned short n = host_backtrace(frames, 16);
    const uintptr_t base = host_image_base();
    std::fprintf(stderr, "[entry-probe] host frames=%u:", n);
    for (unsigned i = 0; i < n; ++i) {
        std::fprintf(stderr, " 0x%zX",
                     reinterpret_cast<uintptr_t>(frames[i]) - base);
    }
    std::fprintf(stderr, "\n");
    std::fflush(stderr);
}

// TEMPORARY diagnostic.
//
// func_80100094(object, index) returns
//
//     slot_table[*(int16_t*)(object + 0x82 + 2 * index)]
//
// where `slot_table` is the 8-byte-entry array at 0x8007BF10 (`func_8001B798`
// is its getter, `func_8001B754` frees an entry through `heap_free`). It
// returns 0 when *either* the object's own slot holds 0 *or* the table entry is
// 0, and `func_808034C4_chintrochar` hands that 0 straight to
// suexpression_entrypoint_10 as `a0`, which dereferences it. Report both sides
// of the lookup plus enough of the table to tell "this slot is empty" from
// "the table was never populated".
namespace {
// The MEM_* macros subtract 0xFFFFFFFF80000000, which is only the KSEG0 ->
// host offset for a 64-bit value whose high half is all ones; a computed
// 32-bit guest address has to be sign extended first.
gpr guest_address(uint32_t address) {
    return static_cast<gpr>(static_cast<int64_t>(static_cast<int32_t>(address)));
}

constexpr uint32_t kSlotTableBase = 0x8007BF10U;
constexpr uint32_t kSlotTableStride = 8U;
constexpr uint32_t kSlotTableSlots = 0xFAU;
}

// TEMPORARY diagnostic: `func_80100074(actor, index, size)` is the actor
// resource allocator (`func_800FFECC`): it creates/zeroes `size` bytes for
// `actor->slots[index]` and returns the pointer, and **frees** the slot when
// `size == 0`. Nothing else in the game can make `slots[index]` non-zero.
extern "C" void tooie_probe_create(uint8_t* rdram, recomp_context* ctx) {
    (void)rdram;
    static int count = 0;
    if (count++ >= 40) {   // was 400: a burst of lines on the game thread at each area load
        return;
    }
    std::fprintf(stderr, "[create] obj=0x%08X index=%u size=0x%X\n",
                 static_cast<uint32_t>(ctx->r4), static_cast<uint32_t>(ctx->r5),
                 static_cast<uint32_t>(ctx->r6));
    std::fflush(stderr);
}

// TEMPORARY diagnostic: `func_80800000_chintrochar` is the chintrochar code
// segment's first function. It is the only place that creates the actor's
// slot-1 (spline/expression) resource, via `suexpression_entrypoint_7(actor, 1,
// size)` with `size` read out of a per-actor-type table indexed by
// `*(u16*)(actor + 0x76) >> 7`. Report whether it runs, on which actor, and
// from where.
extern "C" void tooie_probe_actor_setup(uint8_t* rdram, recomp_context* ctx) {
    (void)rdram;
    static int count = 0;
    if (count++ >= 40) {
        return;
    }
    void* frames[20]{};
    const unsigned short n = host_backtrace(frames, 20);
    const uintptr_t base = host_image_base();
    std::fprintf(stderr, "[setup] a0=0x%08X type=0x%04X host frames=%u:",
                 static_cast<uint32_t>(ctx->r4),
                 static_cast<uint32_t>(MEM_HU(0x76, ctx->r4)), n);
    for (unsigned i = 0; i < n; ++i) {
        std::fprintf(stderr, " 0x%zX",
                     reinterpret_cast<uintptr_t>(frames[i]) - base);
    }
    std::fprintf(stderr, "\n");
    std::fflush(stderr);
}

// TEMPORARY diagnostic: the actor update calls `*(def + 0x34)` as a function
// pointer, where `def` is the actor's definition block (returned by
// `func_80100368`). Log every dispatch so a `Failed to find function at ...`
// can be attributed to the actor and def that produced the pointer.
extern "C" void tooie_probe_dispatch(uint8_t* rdram, recomp_context* ctx) {
    (void)rdram;
    static int count = 0;
    if (count++ >= 400) {
        return;
    }
    std::fprintf(stderr,
        "[dispatch] actor=0x%08X def=0x%08X target=0x%08X def[0]=0x%08X "
        "def[0x34]=0x%08X\n",
        static_cast<uint32_t>(ctx->r16), static_cast<uint32_t>(ctx->r2),
        static_cast<uint32_t>(ctx->r3),
        static_cast<uint32_t>(MEM_W(0, ctx->r2)),
        static_cast<uint32_t>(MEM_W(0x34, ctx->r2)));
    std::fflush(stderr);
}

extern "C" void tooie_probe_slot_table(uint8_t* rdram, recomp_context* ctx) {
    (void)rdram;
    static int count = 0;
    if (count++ >= 64) {
        return;
    }
    const uint32_t object = static_cast<uint32_t>(ctx->r4);
    const uint32_t index = static_cast<uint32_t>(ctx->r5);
    const uint32_t slot_address = object + 0x82U + index * 2U;
    const int32_t slot = MEM_H(0, guest_address(slot_address));
    const uint32_t entry_address =
        kSlotTableBase + static_cast<uint32_t>(slot) * kSlotTableStride;
    const uint32_t entry = MEM_W(0, guest_address(entry_address));

    std::fprintf(stderr,
        "[slot] obj=0x%08X idx=%u slot_addr=0x%08X slot=%d entry_addr=0x%08X "
        "entry=0x%08X\n",
        object, index, slot_address, static_cast<int>(slot), entry_address,
        entry);
    std::fprintf(stderr,
        "[slot] obj+0x80=0x%08X +0x84=0x%08X +0x88=0x%08X +0x8C=0x%08X\n",
        static_cast<uint32_t>(MEM_W(0x80, ctx->r4)),
        static_cast<uint32_t>(MEM_W(0x84, ctx->r4)),
        static_cast<uint32_t>(MEM_W(0x88, ctx->r4)),
        static_cast<uint32_t>(MEM_W(0x8C, ctx->r4)));

    // Is the slot table populated at all? A table that is entirely zero says
    // the allocator never ran, which is a different bug from one empty slot.
    uint32_t populated = 0;
    for (uint32_t i = 1; i < kSlotTableSlots; ++i) {
        const uint32_t address = kSlotTableBase + i * kSlotTableStride;
        if (MEM_W(0, guest_address(address)) != 0) {
            ++populated;
        }
    }
    std::fprintf(stderr, "[slot] slot_table populated=%u/%u:", populated,
                 kSlotTableSlots - 1U);
    for (int32_t delta = -2; delta <= 2; ++delta) {
        if (slot + delta < 0) {
            continue;
        }
        const uint32_t address =
            kSlotTableBase + static_cast<uint32_t>(slot + delta) * kSlotTableStride;
        std::fprintf(stderr, " %d:0x%08X", static_cast<int>(slot + delta),
                     static_cast<uint32_t>(MEM_W(0, guest_address(address))));
    }
    std::fprintf(stderr, "\n");

    // The generated C calls the callee as a plain C function, so the *host*
    // call stack identifies the recompiled functions involved exactly. The
    // guest `$ra` cannot: N64Recomp does not maintain it across calls. Nor can
    // the guest stack, because it can be left unbalanced by a mis-detected
    // boundary (see AGENTS.md "core boundaries are heuristic").
    void* frames[24]{};
    const unsigned short frame_count = host_backtrace(frames, 24);
    const uintptr_t base = host_image_base();
    std::fprintf(stderr, "[slot] host frames=%u:", frame_count);
    for (unsigned i = 0; i < frame_count; ++i) {
        std::fprintf(stderr, " 0x%zX",
                     reinterpret_cast<uintptr_t>(frames[i]) - base);
    }
    std::fprintf(stderr, "\n");
    std::fflush(stderr);
}

extern "C" void tooie_dump(uint8_t* rdram, uint32_t addr) {
    const gpr base = static_cast<gpr>(static_cast<int32_t>(addr));
    std::fprintf(stderr, "[dump 0x%08X]", addr);
    for (uint32_t i = 0; i < 24; i++) {
        std::fprintf(stderr, " %02X", MEM_BU(i, base));
    }
    std::fprintf(stderr, "\n");
    std::fflush(stderr);
}

// TEMPORARY diagnostic: every indirect dispatch, with the host caller's
// image-relative address so the call site can be symbolized against the linker
// map (`build-cmake/BanjoTooieRecompiled.map`).
//
// Off by default and enabled with TOOIE_TRACE_LOOKUP=1. This fires on *every*
// indirect dispatch -- tens of thousands per second in the render loop -- and
// each line is an fprintf plus an fflush, so leaving it on throttles the game
// to a small fraction of real speed and makes a stalled run indistinguishable
// from a slow one. Only turn it on for a short targeted capture.

namespace {
bool lookup_trace_enabled() {
    static const bool enabled = [] {
        const char* value = std::getenv("TOOIE_TRACE_LOOKUP");
        return value != nullptr && value[0] != '\0' && value[0] != '0';
    }();
    return enabled;
}
}

extern "C" recomp_func_t* tooie_lookup_func(int32_t vram) {
    if (lookup_trace_enabled()) {
        static const uintptr_t image_base = host_image_base();
        const uintptr_t caller =
            reinterpret_cast<uintptr_t>(__builtin_return_address(0));
        std::fprintf(stderr, "[lookup] 0x%08X from rva 0x%zX\n",
            static_cast<uint32_t>(vram), caller - image_base);
        std::fflush(stderr);
    }
    return get_function(vram);
}

// TEMPORARY diagnostic: periodic frame-pipeline heartbeat.
//
// The game can stall with every guest thread parked in `osRecvMesg` and no
// crash and no message, which is invisible in the trace because nothing is
// printing. This reports, once every two seconds, the runtime's VI framebuffer
// pointers and Tooie's own VI-worker bookkeeping, so a stall can be localised
// to the frame pipeline instead of guessed at.
//
// The guest addresses are Tooie's VI manager globals, which are unnamed in the
// decomp's symbol file (they sit in core1 BSS); they are the same ones the
// shipping reference port reads for its watchdog.
extern "C" PTR(void) osViGetCurrentFramebuffer();
extern "C" PTR(void) osViGetNextFramebuffer();

namespace {

constexpr uint32_t kViEventQueueCount = 0x80078FD0U + 0x08U;
constexpr uint32_t kFrameBarrierQueueCount = 0x80079010U + 0x08U;
constexpr uint32_t kViRetraceQueueCount = 0x80079030U + 0x08U;
constexpr uint32_t kViListenerTable = 0x80078F90U;
constexpr uint32_t kViListenerCount = 8U;
constexpr uint32_t kViTargetRetraces = 0x80079138U;
constexpr uint32_t kViRetraceInterval = 0x8007913CU;
constexpr uint32_t kViConsumedRetraces = 0x80079704U;
constexpr uint32_t kGameMode = 0x80043380U;
constexpr uint32_t kPendingGameMode = 0x80043384U;
constexpr uint32_t kGameFrameCount = 0x800459C8U;
constexpr uint32_t kInitialSection = 0x800459CCU;
constexpr uint32_t kLoadedOverlayCount = 0x80117C60U;
constexpr uint32_t kGameUpdateState = 0x80127630U;
constexpr uint32_t kRenderBufferState = 0x80127658U;
// func_800149BC is a one-shot VI initialiser (it calls osViSetMode and sets
// this flag so it never runs twice). func_80014A54 gates it on CP0 Cause bit
// 12, and our config replaces func_80014A54 with a bare `return`.
constexpr uint32_t kViInitDoneFlag = 0x80078F5CU;
constexpr uint32_t kOsViCurr = 0x80041540U;
constexpr uint32_t kWatchdogIntervalMs = 2000U;
constexpr uint32_t kWatchdogReportCount = 30U;

uint8_t* g_watchdog_rdram = nullptr;

uint32_t watchdog_read(uint32_t address) {
    return *reinterpret_cast<const uint32_t*>(
        g_watchdog_rdram + (address - kRdramStart));
}

void watchdog_thread_func() {
    for (uint32_t report = 0; report < kWatchdogReportCount; ++report) {
        std::this_thread::sleep_for(
            std::chrono::milliseconds(kWatchdogIntervalMs));

        std::fprintf(stderr,
            "[watchdog] %u ms fb=0x%08X/0x%08X frame=%u mode=%u/%u "
            "section=%u overlays=%u update=0x%08X render=0x%08X "
            "vi_init=%u vi_curr=0x%08X "
            "vi_event=%u barrier=%u retrace=%u generated=%u interval=%u "
            "consumed=%u\n",
            (report + 1U) * kWatchdogIntervalMs,
            static_cast<uint32_t>(osViGetCurrentFramebuffer()),
            static_cast<uint32_t>(osViGetNextFramebuffer()),
            watchdog_read(kGameFrameCount),
            watchdog_read(kGameMode),
            watchdog_read(kPendingGameMode),
            watchdog_read(kInitialSection),
            watchdog_read(kLoadedOverlayCount),
            watchdog_read(kGameUpdateState),
            watchdog_read(kRenderBufferState),
            watchdog_read(kViInitDoneFlag),
            watchdog_read(kOsViCurr),
            watchdog_read(kViEventQueueCount),
            watchdog_read(kFrameBarrierQueueCount),
            watchdog_read(kViRetraceQueueCount),
            watchdog_read(kViTargetRetraces),
            watchdog_read(kViRetraceInterval),
            watchdog_read(kViConsumedRetraces));
        std::fflush(stderr);
    }
}

}

// The DP status shadow `librecomp/src/dp.cpp` keeps; the game reads it through
// osDpGetStatus.
extern uint32_t rdp_state;

constexpr uint32_t kDpStatusFreeze = 1U << 1;

// `func_80015190` signals the frame barrier. Tooie's gfx manager pairs that
// signal with the freeze `func_800142F0` sets on the RDP (`osDpSetStatus(8)`,
// i.e. DPC_SET_FREEZE). On hardware the VI-retrace handler clears the freeze
// once the swapped framebuffer is on screen, and the task submission that runs
// in between then re-arms the flag the next DP completion tests. Emulated
// retraces can arrive after the next DP completion instead, which leaves
// `D_80078484` stale at 2 and stops `func_800142F0` sending the third frame
// signal. Clear the freeze here, exactly as DPC_CLR_FREEZE (0x4) would: this is
// the same operation both shipping ports apply to this engine's gfx manager.
extern "C" void tooie_clear_dp_freeze(uint8_t* rdram, recomp_context* ctx) {
    (void)rdram;
    (void)ctx;
    rdp_state &= ~kDpStatusFreeze;
}

// RT64 Expand derives its target aspect from the window, with a 4:3 floor.
// Publish dimensions on the SDL thread instead of querying SDL from guest code.
namespace tooie::visibility {
namespace {
std::atomic<float> current_display_aspect{4.0f / 3.0f};
}

void update_display_size(int width, int height) {
    if (width > 0 && height > 0) {
        current_display_aspect.store(static_cast<float>(width) / height,
                                     std::memory_order_relaxed);
    }
}

float display_aspect_ratio() {
    return current_display_aspect.load(std::memory_order_relaxed);
}
} // namespace tooie::visibility

// Hook the completed camera-plane rebuild, before s0 is restored. The game
// rebuilds these from its original cached normals each time, so widening never
// accumulates. Only the two horizontal planes change; all original visibility
// consumers retain their own box/sphere tests, including the zoomed FOV.
extern "C" void tooie_expand_frustum(uint8_t* rdram, recomp_context* ctx) {
    if (ultramodern::renderer::get_graphics_config().ar_option !=
        ultramodern::renderer::AspectRatio::Expand) {
        return;
    }
    const float expansion = tooie::visibility::display_aspect_ratio() /
                            (4.0f / 3.0f);
    if (expansion <= 1.0f) {
        return;
    }
    const gpr camera = ctx->r16;
    tooie::visibility::Plane planes[2]{};
    for (int side = 0; side < 2; ++side) {
        const int offset = 0x24 + side * 0x10;
        for (int axis = 0; axis < 3; ++axis) {
            const uint32_t bits = MEM_W(offset + axis * 4, camera);
            std::memcpy(&planes[side].normal[axis], &bits, sizeof(bits));
        }
        const uint32_t bits = MEM_W(offset + 0xC, camera);
        std::memcpy(&planes[side].distance, &bits, sizeof(bits));
    }
    if (!tooie::visibility::widen_side_planes(planes, expansion)) {
        return;
    }
    for (int side = 0; side < 2; ++side) {
        const int offset = 0x24 + side * 0x10;
        for (int axis = 0; axis < 3; ++axis) {
            uint32_t bits;
            std::memcpy(&bits, &planes[side].normal[axis], sizeof(bits));
            MEM_W(offset + axis * 4, camera) = bits;
        }
        uint32_t bits;
        std::memcpy(&bits, &planes[side].distance, sizeof(bits));
        MEM_W(offset + 0xC, camera) = bits;
    }
}

// Composite pickups draw a radius-70 bowl before their larger contents.
// Only Expand gives that prerequisite draw the complete pickup's bounds.
// The whitelist is limited to the 13 audited chnests descriptors. Model radii
// are unscaled; func_800DE498 still applies the original actor draw scale.
namespace {
struct PickupVisualBounds {
    uint32_t descriptor_thunk;
    float model_radius;
};
constexpr PickupVisualBounds kCompositePickupBounds[] = {
    {0x80085A70U, 107.0f}, // chnests export 0, model 0x06EA
    {0x80085A78U, 107.0f}, // chnests export 1, model 0x06EA
    {0x80085A80U, 107.0f}, // chnests export 2, model 0x06EA
    {0x80085A88U, 107.0f}, // chnests export 3, model 0x06EA
    {0x80085A90U, 107.0f}, // chnests export 4, model 0x06EA
    {0x80085A98U, 107.0f}, // chnests export 5, model 0x06EA
    {0x80085AA0U, 107.0f}, // chnests export 6, model 0x06EA
    {0x80085AA8U, 160.0f}, // chnests export 7, model 0x06EF
    {0x80085AB0U, 160.0f}, // chnests export 8, model 0x06EF
    {0x80085AB8U, 101.0f}, // chnests export 9, model 0x06EC
    {0x80085AC0U, 177.0f}, // chnests export 10, model 0x06ED
    {0x80085AC8U, 107.0f}, // chnests export 11, model 0x06EA
    {0x80085AD0U, 160.0f}, // chnests export 12, model 0x06EF
};
thread_local float expand_pickup_radius = 0.0f;
}
extern "C" void tooie_expand_pickup_scope(uint8_t* rdram, recomp_context* ctx, uint32_t stage) {
    expand_pickup_radius = 0.0f;
    if (stage != 1 || ultramodern::renderer::get_graphics_config().ar_option !=
        ultramodern::renderer::AspectRatio::Expand) {
        return;
    }
    const gpr actor = ctx->r16;
    const uint32_t descriptor = static_cast<uint32_t>(MEM_W(0x10, actor));
    for (const PickupVisualBounds& bounds : kCompositePickupBounds) {
        if (descriptor == bounds.descriptor_thunk) {
            // Captures include unpopulated cached radii. The authored model
            // radius also covers the first draw, before contents are loaded.
            const float cached_radius = static_cast<float>(MEM_HU(0x6A, actor));
            expand_pickup_radius = cached_radius > bounds.model_radius ? cached_radius : bounds.model_radius;
            break;
        }
    }
}
extern "C" void tooie_expand_pickup_radius(uint8_t*, recomp_context* ctx) {
    if (ultramodern::renderer::get_graphics_config().ar_option ==
        ultramodern::renderer::AspectRatio::Expand && expand_pickup_radius > ctx->f14.fl) {
        ctx->f14.fl = expand_pickup_radius;
    }
    // Consume only this model's test; the return hook clears early-return paths.
    expand_pickup_radius = 0.0f;
}

// ---------------------------------------------------------------------------
// RT64 transform groups: interpolation metadata for the player model
// ---------------------------------------------------------------------------
//
// RT64's `Display` and `Manual` refresh-rate modes present interpolated frames
// between the game's own 20/30 Hz frames. Blending a transform requires knowing
// which transform in the current frame is the same object as which in the
// previous one, and Tooie never says: every frame is a fresh `gSPMatrix`.
// BanjoRecomp supplies that identity through RT64's extended GBI; Tooie emits
// none, so RT64 treats every transform as new, blends matrices that do not
// correspond, and shears Banjo's snout and feet above the game's own rate.
//
// This section emits the metadata and changes no game matrix:
//
//   * `tooie_rt64_begin_frame` enables the extended GBI at the head of Tooie's
//     real scene display list and reports the live VI rate. RT64 resets the
//     enable on every display list, so it is re-emitted every frame;
//   * `tooie_rt64_push_player_root` / `pop_player_root` bracket the root model
//     matrix with a group whose id is the stable player slot;
//   * `tooie_rt64_push_player_bone` / `pop_player_bone` do the same for each
//     animated bone, keyed by the model's own bone index.
//
// Deliberately not tagged: camera and projection transforms (blending two
// unrelated views across a cut is worse than not interpolating, and Tooie's
// camera-cut detection is not mapped), billboards, other actors, and the
// CPU-skinned alternate forms, which need vertex segments rather than ids.

// Tooie submits `gspF3DEX2_NoN`. The extended-GBI hook is that microcode's
// SPNOOP, opcode 0xE0; the header defaults RT64_HOOK_OPCODE to F3D's 0x00, and
// a 0x00 word is not a command the F3DEX2 parser dispatches to the hook
// handler, so with the default the hooks below run, RT64 decodes zero enables,
// and nothing reports an error. Selecting the F3DEX2 opcode is therefore what
// makes the rest of this section do anything at all.
#define F3DEX_GBI_2 1
#include "rt64_extended_gbi.h"
#undef F3DEX_GBI_2

namespace {

// The `gEXMatrixGroup` field layout, written out so the flags are derived
// rather than copied: push and proj are the first two bits, then the
// interpolation modes for each component.
constexpr uint32_t matrix_group_flags(
    uint32_t push, uint32_t proj, uint32_t mode, uint32_t pos, uint32_t rot,
    uint32_t scale, uint32_t skew, uint32_t persp, uint32_t vert,
    uint32_t tile, uint32_t order, uint32_t aspect, uint32_t tc,
    uint32_t lookat) {
    return (push & 1U)
        | ((proj & 1U) << 1)
        | ((mode & 1U) << 2)
        | ((pos & 3U) << 3)
        | ((rot & 3U) << 5)
        | ((scale & 3U) << 7)
        | ((skew & 3U) << 9)
        | ((persp & 3U) << 11)
        | ((vert & 3U) << 13)
        | ((tile & 3U) << 15)
        | ((order & 3U) << 17)
        | ((aspect & 3U) << 20)
        | ((tc & 3U) << 22)
        | ((lookat & 3U) << 24);
}

constexpr uint32_t kExtendedOpcodeWord =
    static_cast<uint32_t>(RT64_EXTENDED_OPCODE) << 24;
constexpr uint32_t kEnableWord0 =
    (static_cast<uint32_t>(RT64_HOOK_OPCODE) << 24) | RT64_HOOK_MAGIC_NUMBER;
constexpr uint32_t kEnableWord1 =
    (static_cast<uint32_t>(RT64_HOOK_OP_ENABLE) << 28) | RT64_EXTENDED_OPCODE;
constexpr uint32_t kSetRefreshRateWord0 =
    kExtendedOpcodeWord | G_EX_SETREFRESHRATE_V1;
constexpr uint32_t kMatrixGroupWord0 =
    kExtendedOpcodeWord | G_EX_MATRIXGROUP_V1;
constexpr uint32_t kPopMatrixGroupWord0 =
    kExtendedOpcodeWord | G_EX_POPMATRIXGROUP_V1;
// gEXPopMatrixGroup's second word: pop one group, and it is not a projection.
constexpr uint32_t kPopMatrixGroupWord1 = 1U;

// Decomposed interpolation: position, rotation, scale and skew are blended
// separately instead of the raw matrix entries, and RT64's quaternion slerp
// takes the short arc across +/-180 degrees, so a rotation that crosses that
// boundary follows it instead of snapping. `order = LINEAR` is what makes RT64
// match these groups by id (`buildTransformIdMap`) rather than by draw order,
// and `lookat = AUTO` leaves the lighting vector alone. Vertex interpolation is
// skipped: the ordinary player's vertices are static in the model buffer, so
// there is no CPU-side motion to carry.
constexpr uint32_t kRootGroupFlags = matrix_group_flags(
    1U, 0U, G_EX_INTERPOLATE_DECOMPOSE,
    G_EX_COMPONENT_INTERPOLATE, G_EX_COMPONENT_INTERPOLATE,
    G_EX_COMPONENT_INTERPOLATE, G_EX_COMPONENT_INTERPOLATE,
    G_EX_COMPONENT_INTERPOLATE, G_EX_COMPONENT_SKIP,
    G_EX_COMPONENT_INTERPOLATE, G_EX_ORDER_LINEAR,
    G_EX_ASPECT_AUTO, G_EX_COMPONENT_INTERPOLATE, G_EX_COMPONENT_AUTO);
// The bones differ from the root only in texcoords, which the player's geometry
// does not animate.
constexpr uint32_t kBoneGroupFlags = matrix_group_flags(
    1U, 0U, G_EX_INTERPOLATE_DECOMPOSE,
    G_EX_COMPONENT_INTERPOLATE, G_EX_COMPONENT_INTERPOLATE,
    G_EX_COMPONENT_INTERPOLATE, G_EX_COMPONENT_INTERPOLATE,
    G_EX_COMPONENT_INTERPOLATE, G_EX_COMPONENT_SKIP,
    G_EX_COMPONENT_INTERPOLATE, G_EX_ORDER_LINEAR,
    G_EX_ASPECT_AUTO, G_EX_COMPONENT_SKIP, G_EX_COMPONENT_AUTO);
// Projections are tagged with push = 0: a projection id stack entry *is* the
// current projection, so each load overwrites rather than nests and no matching
// pop is needed. Simple (whole-matrix) interpolation, because RT64 itself notes
// that cameras look better without decomposition.
constexpr uint32_t kProjectionGroupFlags = matrix_group_flags(
    0U, 1U, G_EX_INTERPOLATE_SIMPLE,
    G_EX_COMPONENT_INTERPOLATE, G_EX_COMPONENT_INTERPOLATE,
    G_EX_COMPONENT_INTERPOLATE, G_EX_COMPONENT_INTERPOLATE,
    G_EX_COMPONENT_INTERPOLATE, G_EX_COMPONENT_SKIP,
    G_EX_COMPONENT_INTERPOLATE, G_EX_ORDER_LINEAR,
    G_EX_ASPECT_AUTO, G_EX_COMPONENT_SKIP, G_EX_COMPONENT_AUTO);

static_assert(kEnableWord0 == 0xE0525464U,
              "extended-GBI enable must use the F3DEX2 SPNOOP hook opcode");
static_assert(kEnableWord1 == 0x10000064U, "extended-GBI enable second word");
static_assert(kSetRefreshRateWord0 == 0x64000009U, "G_EX_SETREFRESHRATE_V1");
static_assert(kMatrixGroupWord0 == 0x6400000CU, "G_EX_MATRIXGROUP_V1");
static_assert(kPopMatrixGroupWord0 == 0x6400000DU, "G_EX_POPMATRIXGROUP_V1");
static_assert(kRootGroupFlags == 0x02408AADU, "root matrix group flags");
static_assert(kBoneGroupFlags == 0x02008AADU, "bone matrix group flags");
static_assert(kProjectionGroupFlags == 0x02008AAAU, "projection group flags");

// The skybox is a dome anchored to the camera, so its view matrix is the
// *current* camera's; RT64 interpolating that view blends the dome with the
// previous frame's camera position. The projection processor lerps the view
// (`rigidBody->lerp`) and then interpolates the projection with it, and the amount
// of the shift is the camera's per-frame movement -- which is why the artifact
// appears while moving and changes size with the movement, and why it is confined
// to the sky: every other projection belongs to geometry that really is in the
// world.
//
// This is the same flag layout as kProjectionGroupFlags with position and
// rotation set to SKIP, which makes RigidBody::updateLinear/updateAngular clear
// lerpTranslation/lerpRotation, so `interpolateProjection` is false and the view
// and projection are used exactly as the game submitted them. Scale, skew,
// perspective, tile, order and lookat are unchanged.
constexpr uint32_t kSkyProjectionGroupFlags = matrix_group_flags(
    0U, 1U, G_EX_INTERPOLATE_SIMPLE,
    G_EX_COMPONENT_SKIP, G_EX_COMPONENT_SKIP,
    G_EX_COMPONENT_INTERPOLATE, G_EX_COMPONENT_INTERPOLATE,
    G_EX_COMPONENT_INTERPOLATE, G_EX_COMPONENT_SKIP,
    G_EX_COMPONENT_INTERPOLATE, G_EX_ORDER_LINEAR,
    G_EX_ASPECT_AUTO, G_EX_COMPONENT_SKIP, G_EX_COMPONENT_AUTO);
// pos and rot occupy bits 3-4 and 5-6 of the flags word (see matrix_group_flags).
static_assert(kSkyProjectionGroupFlags == (kProjectionGroupFlags & ~0x78U),
              "sky projection flags must differ from the projection flags only in pos/rot");

// ⚠ A deliberate trade, not a fix -- see rt64_sky_stretch. `G_EX_ASPECT_STRETCH`
// tells RT64 not to widen this projection at all: the sky is drawn with the field
// of view the game built it for and the result is stretched across the wider
// viewport, so it always covers. But Tooie's dome ends at the 4:3 frustum edge, so
// the only way to cover is to draw the sky 1.333x zoomed in horizontally relative
// to the world -- which slides. The vertical field of view is identical either
// way, so the horizon still lines up with the terrain. Aspect is bits 20-21.
constexpr uint32_t kSkyProjectionStretchFlags =
    (kProjectionGroupFlags & ~(3U << 20)) |
    (static_cast<uint32_t>(G_EX_ASPECT_STRETCH) << 20);
static_assert(kSkyProjectionStretchFlags == 0x02108AAAU,
              "sky stretch flags must differ from the projection flags only in aspect");
// Projection ids. RT64 pairs a projection with the previous frame's projection
// *at the same index in the scene's projection list* (rt64_game_frame.cpp,
// matchScene), and whether to blend is gated on the id there:
//
//   explicit id   -> mapped = (curId == prevId)
//   G_EX_ID_AUTO  -> mapped = true, unconditionally
//
// Tooie's projection list is not the same every frame: the sky draw loads one of
// its own, and in first person `func_80093E18` loads two. An explicit id makes
// the pairing exact instead of positional.
//
// NOTE: this was measured to be *inert* in every state reachable without input
// (the sky's projection is always index 0 and matches sky-to-sky, so the
// sequence's common prefix always matches), and it did NOT fix the first-person
// skybox black box. It is retained because it removes a real wrong-blend class
// that first person's extra projections could trigger, not because it fixed
// anything observed. See "First-person skybox black box" in AGENTS.md.
constexpr uint32_t kGameplayProjectionId = 0x00001000U;
constexpr uint32_t kSkyboxProjectionId = 0x00001001U;
constexpr uint32_t kOrthoProjectionId = 0x00001002U;

// Tooie globals, each confirmed against the generated code that reads it:
// func_800DCF48 loads the animation matrix list as its second argument, and
// func_800F5008 iterates the eight player-state slots.
constexpr uint32_t kAnimationMatrixList = 0x8012C968U;
constexpr uint32_t kPlayerStateSlotTable = 0x80135490U;
constexpr uint32_t kPlayerStateSlotCount = 8U;

// Transform ids are 0x10000000 + model_slot * 0x100, leaving 0x100 ids per
// model for its bones. Ids only have to be stable between one frame and the
// next, so they are assigned in order of first sight.
constexpr uint32_t kPlayerTransformIdBase = 0x10000000U;
constexpr uint32_t kPlayerTransformIdStride = 0x100U;
constexpr uint32_t kPlayerModelCount = 256U;
constexpr uint32_t kRootScopeCount = 16U;
constexpr uint32_t kBoneScopeCount = 64U;

// The skybox draws up to three layers through the *same* shared model renderer
// as everything else (`func_800DE448` -> `func_800DE498`), so without an id each
// layer is matched to the previous frame by RT64's heuristic: the draw-call hash
// first, then the smallest matrix difference. The layers are typically the same
// mesh at different scales and rotation speeds, which is exactly the case that
// heuristic can get wrong -- layer 0 paired with last frame's layer 1, and the
// two then blended into each other. Giving each layer its own id makes the
// pairing exact. The id namespace is well clear of the projection ids and the
// player's.
constexpr uint32_t kSkyboxTransformIdBase = 0x00F20000U;
constexpr uint32_t kSkyboxTransformIdStride = 0x100U;
constexpr uint32_t kSkyboxLayerCount = 4U;

uint32_t read_word(uint8_t* rdram, uint32_t address) {
    return static_cast<uint32_t>(
        MEM_W(0, static_cast<gpr>(static_cast<int32_t>(address))));
}

void write_word(uint8_t* rdram, uint32_t address, uint32_t value) {
    MEM_W(0, static_cast<gpr>(static_cast<int32_t>(address))) =
        static_cast<int32_t>(value);
}

bool in_rdram(uint32_t address, uint32_t size) {
    return address >= kRdramStart && address <= kRdramEnd - size;
}

// The game builds its display list through a cursor: `cursor` is the guest
// address of the word holding the next free command, which is how every append
// site in Tooie's renderer advances it. Both the cursor and the command it
// points at are range-checked, so a bad stack slot cannot scribble on the host.
bool append_command(uint8_t* rdram, uint32_t cursor, uint32_t word0,
                    uint32_t word1) {
    if (!in_rdram(cursor, sizeof(uint32_t))) {
        return false;
    }
    const uint32_t gfx = read_word(rdram, cursor);
    if (!in_rdram(gfx, 2U * sizeof(uint32_t))) {
        return false;
    }
    write_word(rdram, gfx + 0U, word0);
    write_word(rdram, gfx + 4U, word1);
    write_word(rdram, cursor, gfx + 2U * sizeof(uint32_t));
    return true;
}

bool append_matrix_group(uint8_t* rdram, uint32_t cursor, uint32_t transform_id,
                         uint32_t flags) {
    if (!in_rdram(cursor, sizeof(uint32_t))) {
        return false;
    }
    const uint32_t gfx = read_word(rdram, cursor);
    if (!in_rdram(gfx, 4U * sizeof(uint32_t))) {
        return false;
    }
    write_word(rdram, gfx + 0U, kMatrixGroupWord0);
    write_word(rdram, gfx + 4U, transform_id);
    write_word(rdram, gfx + 8U, flags);
    write_word(rdram, gfx + 12U, 0U);
    write_word(rdram, cursor, gfx + 4U * sizeof(uint32_t));
    return true;
}

struct RootScope {
    uint32_t transform_id;
    bool pushed;
};

struct PlayerModelKey {
    uint32_t player;
    uint32_t model;
};

// The player draw runs on one guest thread, and the ids only have to be stable
// between adjacent frames, so this state is thread-local and never shared.
thread_local uint32_t g_player_scope_depth = 0;
thread_local uint32_t g_player_key = 0;
thread_local PlayerModelKey g_player_models[kPlayerModelCount] = {};
thread_local uint32_t g_player_model_count = 0;
thread_local RootScope g_root_scopes[kRootScopeCount] = {};

// Interpolation Test mode (0.9.48+, android_config.cpp). 5 = Tag every model (0.9.57).
std::atomic<int> g_bt_interp_mode{0};

// Tag every model (0.9.57): like the DK64 port, every model drawn through the shared renderer
// (func_800DE498) gets a transform id, not just Banjo and the sky, so RT64 pairs it with itself
// by id instead of guessing (same draw setup, nearest matrix). The id is the model's geometry
// pointer plus which copy of that model this is in the frame (the game draws its objects in the
// same order every frame), so 40 identical bushes are 40 ids. Bones get the root id + 1 + bone.
constexpr uint32_t kAllModelIdBase = 0x20000000U;
std::atomic<uint32_t> g_model_frame{0};
struct ModelCount { uint32_t model; uint32_t count; };
constexpr uint32_t kModelCountSlots = 1024U;
thread_local ModelCount g_model_counts[kModelCountSlots] = {};
thread_local uint32_t g_model_counts_frame = 0;
thread_local uint32_t g_model_ids_used = 0;
uint32_t g_frame_model_groups = 0;
uint64_t g_window_model_groups = 0;

uint32_t all_model_transform_id(uint32_t model) {
    const uint32_t frame = g_model_frame.load(std::memory_order_relaxed);
    if (g_model_counts_frame != frame) {
        std::memset(g_model_counts, 0, sizeof(g_model_counts));
        g_model_counts_frame = frame;
        g_model_ids_used = 0;
    }
    // Open addressing on the model pointer.
    uint32_t h = (model >> 3) * 2654435761U;
    for (uint32_t probe = 0; probe < 16U; ++probe) {
        ModelCount& slot = g_model_counts[(h + probe) & (kModelCountSlots - 1U)];
        if (slot.model == model || slot.model == 0U) {
            slot.model = model;
            const uint32_t nth = slot.count++;
            if (nth >= 64U) {
                return 0U;   // more copies than ids: left to RT64's own pairing
            }
            // 14 bits from the model pointer, 6 for the copy, 8 left for bones.
            const uint32_t key = ((model >> 2) ^ (model >> 16)) & 0x3FFFU;
            return kAllModelIdBase | (key << 14) | (nth << 8);
        }
    }
    return 0U;
}
// Object ids (0.9.104, the user's "split-second glitches": enemies in Glitter Gulch Mine
// blended with the wrong limb when they jumped). Every object drawn through the shared model
// renderer gets a transform id keyed by WHERE ITS POSITION LIVES: func_800DE448's position
// argument is, for an actor, the address of that actor's own position field (as Banjo-Kazooie's
// modelRender_draw(gfx, mtx, this->position, ...) calls show), which stays the same for as long
// as the actor exists. So an enemy is paired with itself frame to frame by id, whatever else is
// near it and whatever order things are drawn in; its bones get root id + 1 + bone index. 0.9.57's
// "tag every model" keyed ids by draw order instead, and pairs swapped when things appeared or
// disappeared. Positions on the stack (a caller's local copy, the same address for different
// objects) get no id and are left to RT64's own matching. Interpolation Test > "Guess objects"
// turns this off for comparison.
constexpr uint32_t kObjectIdBase = 0x30000000U;
constexpr uint32_t kObjectIdSlots = 4096U;   // ids 0x30000000 .. 0x300FFF00
struct ObjectIdSlot { uint32_t pos; uint32_t model; uint32_t nth; uint32_t last_frame; float at[3]; };
ObjectIdSlot g_object_ids[kObjectIdSlots] = {};
struct ObjectCount { uint32_t pos; uint32_t model; uint32_t count; };
constexpr uint32_t kObjectCountSlots = 2048U;
ObjectCount g_object_counts[kObjectCountSlots] = {};
uint32_t g_object_counts_frame = 0;
thread_local uint32_t g_model_pos = 0;   // func_800DE498's position argument, this call
thread_local uint32_t g_model_sp = 0;
uint32_t g_frame_object_groups = 0;
uint64_t g_window_object_groups = 0;
uint64_t g_window_object_jumps = 0;   // objects that warped or respawned: drawn fresh, not blended

uint32_t object_transform_id(uint8_t* rdram, uint32_t pos, uint32_t model, uint32_t sp) {
    if (pos == 0U || !in_rdram(pos, 12U)) {
        return 0U;
    }
    // A position on the stack is a local copy: not the object's own.
    if (pos + 0x4000U > sp && pos < sp + 0x4000U) {
        return 0U;
    }
    const uint32_t frame = g_model_frame.load(std::memory_order_relaxed);
    if (g_object_counts_frame != frame) {
        std::memset(g_object_counts, 0, sizeof(g_object_counts));
        g_object_counts_frame = frame;
    }
    // Which draw of this model at this position this is, this frame (an object drawing the same
    // model twice, or several objects sharing one position buffer).
    uint32_t nth = 0;
    {
        const uint32_t h = ((pos >> 2) ^ (model * 2654435761U)) & (kObjectCountSlots - 1U);
        bool found = false;
        for (uint32_t probe = 0; probe < 16U; ++probe) {
            ObjectCount& c = g_object_counts[(h + probe) & (kObjectCountSlots - 1U)];
            if ((c.pos == pos && c.model == model) || c.pos == 0U) {
                c.pos = pos;
                c.model = model;
                nth = c.count++;
                found = true;
                break;
            }
        }
        if (!found || nth >= 8U) {
            return 0U;
        }
    }
    // The id: a slot in a table that remembers each (position, model, nth) while it keeps being
    // drawn; a slot not drawn for 30 game frames can be given to something new.
    // Where it is now. An object that moved further than anything walks or flies in one game
    // frame warped, or its memory was reused by something that just spawned (the Banjo-Kazooie
    // engine reuses actor slots): it gets a new id, so RT64 draws it fresh instead of sliding it
    // across the gap (0.9.106).
    float at[3];
    for (int k = 0; k < 3; ++k) {
        const uint32_t bits = read_word(rdram, pos + 4U * k);
        std::memcpy(&at[k], &bits, sizeof(float));
    }
    const uint32_t h = ((pos >> 2) * 2654435761U ^ (model >> 3) ^ (nth * 0x9E37U)) & (kObjectIdSlots - 1U);
    uint32_t reuse = UINT32_MAX;
    uint32_t skip = UINT32_MAX;
    for (uint32_t probe = 0; probe < 24U; ++probe) {
        const uint32_t i = (h + probe) & (kObjectIdSlots - 1U);
        ObjectIdSlot& slot = g_object_ids[i];
        if (slot.pos == pos && slot.model == model && slot.nth == nth) {
            const float dx = at[0] - slot.at[0], dy = at[1] - slot.at[1], dz = at[2] - slot.at[2];
            const float d2 = dx * dx + dy * dy + dz * dz;
            const bool jumped = !(d2 <= 500.0f * 500.0f) && (frame - slot.last_frame) <= 2U;
            if (!jumped) {
                slot.last_frame = frame;
                std::memcpy(slot.at, at, sizeof(at));
                return kObjectIdBase + i * 0x100U;
            }
            slot.pos = 0U;   // let it go; take another slot below
            skip = i;
            ++g_window_object_jumps;
            continue;
        }
        const bool free = slot.pos == 0U || (frame - slot.last_frame) > 30U;
        if (free && reuse == UINT32_MAX && i != skip) {
            reuse = i;
        }
    }
    if (reuse == UINT32_MAX) {
        return 0U;
    }
    g_object_ids[reuse] = { pos, model, nth, frame, { at[0], at[1], at[2] } };
    return kObjectIdBase + reuse * 0x100U;
}

thread_local uint32_t g_root_scope_depth = 0;
thread_local bool g_bone_scopes[kBoneScopeCount] = {};
thread_local uint32_t g_bone_scope_depth = 0;

// Zero is reserved for "no active player", so the eight slots map to 1..8.
uint32_t stable_player_key(uint8_t* rdram, uint32_t player_state) {
    for (uint32_t slot = 0; slot < kPlayerStateSlotCount; ++slot) {
        if (read_word(rdram, kPlayerStateSlotTable + slot * sizeof(uint32_t)) ==
            player_state) {
            return slot + 1U;
        }
    }

    // Some special draw paths use a state that is not installed in the table.
    // Its address is still stable across adjacent frames, so fold it into the
    // same range rather than blending it with a known slot.
    return kPlayerStateSlotCount + 1U + ((player_state >> 4U) % 240U);
}

uint32_t player_model_transform_id(uint32_t player, uint32_t model) {
    for (uint32_t slot = 0; slot < g_player_model_count; ++slot) {
        if (g_player_models[slot].player == player &&
            g_player_models[slot].model == model) {
            return kPlayerTransformIdBase + slot * kPlayerTransformIdStride;
        }
    }

    if (g_player_model_count >= kPlayerModelCount) {
        return 0;
    }

    const uint32_t slot = g_player_model_count++;
    g_player_models[slot] = {player, model};
    return kPlayerTransformIdBase + slot * kPlayerTransformIdStride;
}

// Opt-in counters, in the same style as TOOIE_TRACE_LOOKUP. They report both
// the metadata this file emits and what RT64 decoded from it, because the
// failure mode here is silent: hooks that emit into a display list RT64 does
// not parse look exactly like hooks that work.
bool rt64_trace_enabled() {
    static const bool enabled = [] {
        const char* value = std::getenv("TOOIE_TRACE_RT64");
        return value != nullptr && value[0] != '0';
    }();
    return enabled;
}

// TEMPORARY A/B: BT_RT64_GROUPS=off suppresses the metadata from the same
// binary, so a stall can be attributed to this metadata or excluded from it
// without rebuilding.
bool rt64_disabled() {
    static const bool disabled = [] {
        const char* value = std::getenv("BT_RT64_GROUPS");
        return value != nullptr && value[0] == 'o';
    }();
    return disabled;
}

// Fine-grained A/B levers, so a regression can be attributed to one addition
// without a rebuild. `BT_RT64_GROUPS=off` is the coarse one (everything off);
// these isolate the skybox tagging from the projection tagging.
bool rt64_env_off(const char* name) {
    const char* value = std::getenv(name);
    return value != nullptr && value[0] == 'o';
}

// BT_RT64_SKY=off: no sky scope and no sky layer ids, so the skybox is left to
// RT64's own heuristics exactly as it was before this tagging existed.
bool rt64_sky_off() {
    static const bool off = rt64_env_off("BT_RT64_SKY");
    return off;
}

// BT_RT64_SKY_STRETCH=on: do not widen the skybox projection's field of view.
//
// ⚠ NOT the default, and it must not become one. It is the only way to make the
// dome cover a 16:9 frame -- Tooie's sky ends at the 4:3 frustum edge, so widening
// leaves the sky draw's own black fill showing at the sides -- but it buys that
// coverage by drawing the sky 1.333x zoomed in horizontally relative to the world.
// Measured with RT64's own divergence metric: with it on, RT64 reports 400
// `[fbdiv]` records in 3 minutes, sky `net=1.00` against world `net=0.75`; with it
// off, 0 records and both agree. A sky at a different horizontal scale than the
// world slides against the world whenever the camera turns -- and the amount is
// large (1.333x, i.e. ~30 degrees of drift over a 90 degree turn), which is far
// more objectionable than the edge band it removes.
//
// So this is a deliberate trade, not a fix: coverage at the cost of alignment.
// `--sky-stretch` in tools/trace_play.py turns it on to demonstrate the trade.
bool rt64_sky_stretch() {
    static const bool on = [] {
        const char* value = std::getenv("BT_RT64_SKY_STRETCH");
        return (value != nullptr) && ((value[0] == 'o') || (value[0] == '1'));
    }();
    return on;
}

// BT_RT64_SKY_VIEW_NOINTERP=on: render the skybox projection with the current
// frame's view instead of RT64's blend of it with the previous frame's.
//
// ⚠ NOT the default, and it must not become one. `lerpTransforms` falls back to
// the *current* transform when lerpTranslation/lerpRotation are false, so this
// freezes the dome to one camera while the world keeps interpolating -- and RT64
// renders each displayed frame at a weight between the previous and current
// camera. The dome is anchored to the camera, so freezing it makes the sky slide
// against the world whenever the camera moves. Measured: it does drive the sky's
// camDelta to exactly 0, which is why it looked like a fix, but camDelta is not
// the quantity that matters here -- matching the world's interpolation is.
bool rt64_sky_view_nointerp() {
    static const bool on = [] {
        const char* value = std::getenv("BT_RT64_SKY_VIEW_NOINTERP");
        return (value != nullptr) && ((value[0] == 'o') || (value[0] == '1'));
    }();
    return on;
}

// BT_RT64_PROJ=off: no projection ids.
bool rt64_proj_off() {
    static const bool off = rt64_env_off("BT_RT64_PROJ");
    return off;
}

uint32_t g_frame_enables = 0;
uint32_t g_frame_root_groups = 0;
uint32_t g_frame_bone_groups = 0;
uint32_t g_frame_projections = 0;
// The projection-id sequence for this frame and the previous one. RT64 matches
// projections positionally, so a change in this sequence between frames is
// exactly the condition under which a projection would be blended with a
// different one. Printing it only when it changes keeps the log small while
// still showing the moment a reproduction depends on.
constexpr uint32_t kProjectionIdLogCount = 8U;
uint32_t g_frame_proj_ids[kProjectionIdLogCount] = {};
uint32_t g_frame_proj_count = 0;
uint32_t g_prev_proj_ids[kProjectionIdLogCount] = {};
uint32_t g_prev_proj_count = 0;
uint32_t g_frame_sky_groups = 0;
uint32_t g_frame_failures = 0;
// Which append site refused, as a bitmask, so a non-zero failure count names
// itself instead of needing a bisect. Bits: 0 enable, 1 refresh rate, 2 player
// root, 3 sky root, 4 root pop, 5 bone push, 6 bone pop, 7 perspective
// projection, 8 orthographic projection.
uint32_t g_frame_failure_mask = 0;

void note_append_failure(uint32_t site) {
    ++g_frame_failures;
    g_frame_failure_mask |= (1U << site);
}

// Set for the duration of func_800BFD6C, Tooie's sky draw. That function has a
// single exit (`L_800BFEF8`), reached both by its early-out and by the normal
// path, so the flag is set on entry and cleared there without needing a
// push/pop pair.
thread_local uint32_t g_sky_draw_depth = 0;
// Which sky layer the draw loop is on, set at the loop head where the counter
// lives, and read by the root-group hook that tags the layer's model matrix.
thread_local uint32_t g_sky_layer = 0;

} // namespace

// RT64 counts what it decoded, so "the hooks ran" can be told apart from "RT64
// saw them". Defined in rt64/src/gbi/rt64_gbi_extended.cpp and
// rt64/src/hle/rt64_game_frame.cpp.
extern "C" {
extern std::atomic<uint32_t> g_bt_rt64_decoded_enables;
extern std::atomic<uint32_t> g_bt_rt64_decoded_groups;
extern std::atomic<uint32_t> g_bt_rt64_matched_transforms;
extern std::atomic<uint32_t> g_bt_rt64_matched_sky;
extern std::atomic<uint32_t> g_bt_rt64_projection_mismatches;
// What RT64 actually received. A zero here while the game reports sky tags means
// the tags were emitted into the display list but never reached RT64's parser.
extern std::atomic<uint32_t> g_bt_rt64_proj_id_auto;
extern std::atomic<uint32_t> g_bt_rt64_proj_id_gameplay;
extern std::atomic<uint32_t> g_bt_rt64_proj_id_sky;
extern std::atomic<uint32_t> g_bt_rt64_proj_id_ortho;
extern std::atomic<uint32_t> g_bt_rt64_proj_adjusted_sky;
extern std::atomic<uint32_t> g_bt_rt64_cam_lerped;
extern std::atomic<uint32_t> g_bt_rt64_cam_not_lerped;
extern std::atomic<uint32_t> g_bt_rt64_teleports;
extern std::atomic<uint32_t> g_bt_rt64_proj_adjusted_other;
extern std::atomic<uint32_t> g_bt_rt64_proj_skipped_sky;
extern std::atomic<uint32_t> g_bt_rt64_proj_skipped_other;
}

// func_800A73F4 builds and submits Tooie's real scene display list, and RT64
// resets the extended-GBI enable whenever a display list starts, so the enable
// is re-emitted at the head of every frame's list.
#if defined(__ANDROID__)
extern "C" void bt_android_perf_hint_add_thread();
extern "C" void bt_android_set_thread_role(int role);
#endif

// The game's rate as measured from its frames (0 = not yet), the rate its VI divisor gives, and
// how many frames the two disagreed (0.9.50).
static int g_bt_measured_rate = 0;
static uint32_t g_bt_vi_rate = 0;
static uint32_t g_bt_rate_overrides = 0;

// Analog Camera, our own camera (0.9.86; 0.9.85 asked the game's camera to turn a little each
// frame and it fought back: re-aimed, pumped its distance, the user found it bad and asked for
// our own, as in DK64).
//
// The game hands its final camera to the viewport with func_800CA628(viewport, position,
// rotation): it copies position to viewport+0 and the rotation (pitch, yaw, roll in degrees) to
// viewport+0x18; the renderer reads them from there (func_800CA8B4 copies them into
// 0x8012CE98 / 0x8012CEA8 for the model code). The game's camera code calls it (func_8010FC38,
// func_8010FE14), and so does the player's code (func_800A4338). A hook at its end
// (tooie_own_camera) replaces what it wrote with our orbit camera, but only in frames where the
// game would let the camera turn: func_800A4878 reaches its C-Left / C-Right check at
// 0x800A4920 (tooie_analog_camera) only then, so cutscenes, first person, fixed cameras keep
// the game's camera.
//
// Our camera circles Banjo (0x80136F50): yaw (direction from Banjo to the camera, the game's
// convention: 0 = +z, 90 = +x) turned by the right stick; distance, height and the height it
// looks at taken from the game's camera the moment we take over, so there's no jump.
// Pitch = 360 - the angle down. Found 3 Dec.
// 0.9.89: the camera itself is in src/bt_camera.cpp (DK64's Modern Camera, made for Tooie).
extern "C" void bt_camera_new_frame(void);
extern "C" void bt_camera_allowed(void);
extern "C" void bt_camera_recenter(void);
extern "C" void bt_camera_gate(int which);
extern "C" void bt_camera_place(uint8_t* rdram, uint32_t vp);

extern "C" int tooie_analog_camera(uint8_t* rdram, recomp_context* ctx) {
    (void)rdram; (void)ctx;
    bt_camera_allowed();
    return 0;   // the face buttons' C-Left / C-Right are still checked (the stick no longer makes them)
}

// func_800A4878 at 0x800A4910: the game's centre-camera button is about to turn its camera
// behind Banjo (func_80110EFC(camera, 2)); ours swings behind him too.
// Banjo's shadow (func_800A5DB0 at 0x800A5E48: $a0 points at the floor normal, three floats,
// that func_800F1988 turns into the shadow's yaw and pitch). Hopping onto a silo's rim the
// normal comes from the steep side of the silo, and the shadow (a flat disc, model 0x637) was
// stood on end: a tall dark spike above Banjo for a frame (user, 4 Dec; "it's been happening
// the whole time"). A normal steeper than 60 degrees from straight up, or not a sensible one at
// all, is taken as straight up, so the shadow stays flat; real slopes keep their tilt.
// 0.9.107 (user, 4 Dec: "the shadow on the silo still isn't fixed"): func_800F1988 takes the tilt
// as asin of the normal's horizontal length, so it expects a unit normal. Object collision
// (the silo is an object) gives normals that aren't unit length: a gentle slope with a long
// normal had a horizontal part over 1, and the tilt came out at 90 degrees, so the disc still
// stood on end. The normal is now always made unit length first.
extern "C" void tooie_shadow_normal(uint8_t* rdram, recomp_context* ctx) {
    const auto base = ctx->r4;
    float n[3];
    for (int i = 0; i < 3; i++) {
        const uint32_t w = (uint32_t)MEM_W(i * 4, base);
        std::memcpy(&n[i], &w, 4);
    }
    const float len = std::sqrt(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
    float out[3] = { 0.0f, 1.0f, 0.0f };
    const bool sensible = std::isfinite(len) && len > 1e-4f;
    if (sensible && n[1] / len >= 0.5f) {
        if (std::fabs(len - 1.0f) < 0.001f) return;   // already unit: the game's own result
        for (int i = 0; i < 3; i++) out[i] = n[i] / len;
    }
    static int logged = 0;
    if (logged < 12) {
        logged++;
        std::printf("[shadow] floor normal %.3f %.3f %.3f (length %.3f) -> %.3f %.3f %.3f\n",
                    n[0], n[1], n[2], len, out[0], out[1], out[2]);
    }
    for (int i = 0; i < 3; i++) {
        uint32_t w;
        std::memcpy(&w, &out[i], 4);
        MEM_W(i * 4, base) = (int32_t)w;
    }
}

// func_800F1988 (normal -> tilt, yaw) for every caller (0.9.108): a vector that isn't unit
// length is copied, made unit, into scratch space well below the stack pointer (the function
// and its callees use 0x38 bytes of stack; the copy is at $sp - 0x80), and $a0 points at the copy. The caller's own
// vector is left as it was.
extern "C" void tooie_unit_normal(uint8_t* rdram, recomp_context* ctx) {
    const auto base = ctx->r4;
    if ((static_cast<uint32_t>(base) & 0xFF800003U) != 0x80000000U) return;
    float n[3];
    for (int i = 0; i < 3; i++) {
        const uint32_t w = (uint32_t)MEM_W(i * 4, base);
        std::memcpy(&n[i], &w, 4);
    }
    const float len = std::sqrt(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
    if (!std::isfinite(len) || len < 1e-4f || std::fabs(len - 1.0f) < 0.001f) return;
    static int logged = 0;
    if (logged < 12) {
        logged++;
        std::printf("[normal] func_800F1988 given length %.3f (%.3f %.3f %.3f): made unit\n", len, n[0], n[1], n[2]);
    }
    const gpr scratch = ADD32(ctx->r29, -0x80);   // below the 0x38 bytes the function and its callees use
    for (int i = 0; i < 3; i++) {
        const float v = n[i] / len;
        uint32_t w;
        std::memcpy(&w, &v, 4);
        MEM_W(i * 4, scratch) = (int32_t)w;
    }
    ctx->r4 = scratch;
}

// Banjo's shadow just before it's drawn (func_800A5DB0 at 0x800A5EA8: $a0 = position, this + 4;
// $a1 = rotation f32[3] (tilt, yaw, 0); $a2 = scale). 0.9.108 still showed a long thin dark
// streak rising from a silo's rim (user video, 5 Dec 00:01), in many frames in a row while Banjo
// stood on the rim. Whatever the cause, a shadow lies on the ground: a tilt over 40 degrees is
// flattened. Anything unusual (tilt, scale, a floor far from Banjo) is logged, rate-limited, so
// the next log shows exactly what the game asked for.
// Developer Options > Banjo's Shadow (0.9.119): off draws it at size 0, to tell whether a glitch
// (the silo-side streak) is the shadow at all.
static std::atomic<bool> g_bt_shadow_hidden{ false };
extern "C" void bt_set_shadow_hidden(int hidden) { g_bt_shadow_hidden.store(hidden != 0); }
static std::atomic<uint32_t> g_bt_shadow_model[2]{ {0}, {0} };   // model 0x637 as loaded (0.9.122)
static std::atomic<uint32_t> g_bt_shadow_calls[2]{ {0}, {0} };   // 0.9.123
extern "C" void tooie_shadow_draw(uint8_t* rdram, recomp_context* ctx) {
    g_bt_shadow_model[0].store(static_cast<uint32_t>(MEM_W(0x10, ctx->r29)), std::memory_order_relaxed);
    if (g_bt_shadow_hidden.load(std::memory_order_relaxed)) {
        ctx->r6 = 0;   // scale 0.0f
        return;
    }
    auto rf = [&](gpr a) { const uint32_t w = (uint32_t)MEM_W(0, a); float f; std::memcpy(&f, &w, 4); return f; };
    const gpr pos = ctx->r4, rot = ctx->r5;
    if ((static_cast<uint32_t>(pos) & 0xFF800003U) != 0x80000000U || (static_cast<uint32_t>(rot) & 0xFF800003U) != 0x80000000U) return;
    float r[3] = { rf(rot), rf(ADD32(rot, 4)), rf(ADD32(rot, 8)) };
    float p[3] = { rf(pos), rf(ADD32(pos, 4)), rf(ADD32(pos, 8)) };
    float scale; { const uint32_t w = (uint32_t)ctx->r6; std::memcpy(&scale, &w, 4); }
    const float floorY = rf(ADD32(pos, 0x20));   // this + 0x24
    const float banjoY = rf(static_cast<gpr>(static_cast<int32_t>(0x80136F54U)));
    auto wrap = [](float a) { if (!std::isfinite(a)) return 999.0f; a = std::fmod(a + 180.0f, 360.0f); if (a < 0) a += 360.0f; return a - 180.0f; };
    const bool steep = std::fabs(wrap(r[0])) > 40.0f || std::fabs(wrap(r[2])) > 40.0f;
    // Walking into a silo's side, the floor the game finds under Banjo can be the silo's rim,
    // above his feet: the shadow was put up there, and with the floor switching between the
    // ground and the rim from frame to frame it streaked up and down the silo (user, 5 Dec, on
    // 0.9.110: "it's specifically when I'm walking against the silo"). A floor can't be above his
    // feet, so the shadow goes no higher than them (0.9.111).
    const bool above = std::isfinite(banjoY) && p[1] > banjoY + 12.0f;
    const bool odd = steep || above || !(scale > 0.0f && scale < 1.5f) || std::fabs(p[1] - banjoY) > 400.0f;
    static int logged = 0;
    if (odd && logged < 40) {
        logged++;
#ifdef __ANDROID__
        __android_log_print(ANDROID_LOG_INFO, "BTShadow", "shadow: rot %.1f %.1f %.1f scale %.3f pos %.0f %.0f %.0f floor %.0f banjo y %.0f%s",
                            r[0], r[1], r[2], scale, p[0], p[1], p[2], floorY, banjoY, steep ? " -> flattened" : (above ? " -> down to his feet" : ""));
#endif
        std::fprintf(stderr, "[shadow] rot %.1f %.1f %.1f scale %.3f pos %.0f %.0f %.0f floor %.0f banjo y %.0f%s\n",
                     r[0], r[1], r[2], scale, p[0], p[1], p[2], floorY, banjoY, steep ? " -> flattened" : (above ? " -> down to his feet" : ""));
    }
    if (above) {
        const float y = banjoY + 4.0f;   // the game's own lift off the floor (BK: +4)
        uint32_t w; std::memcpy(&w, &y, 4);
        MEM_W(4, pos) = (int32_t)w;
    }
    if (steep) {
        const float zero = 0.0f;
        uint32_t w; std::memcpy(&w, &zero, 4);
        MEM_W(0, rot) = (int32_t)w;
        MEM_W(8, rot) = (int32_t)w;
    }
}

// The shadow actually drawn under Banjo (0.9.121): the chbadshad actor (model 0x637, in every
// area), not func_800A5DB0, which never ran in the logs (no BTShadow lines, and Banjo's Shadow Off
// didn't hide it; user, 5 Dec). Its draw, func_808000E0_chbadshad, calls func_800DE448(pos = this
// + 4, rot = this + 0x44, scale, 0 or an alpha, model). func_8080086C_chbadshad places it: a ray from
// 80 above its owner down to 100 below (then to 2000 below) finds the floor, and func_800F1988
// turns the floor's normal into its tilt. Walking into a silo's side, that ray finds the rim above
// Banjo's feet, so the shadow is put up there and tilted to the rim's slope.
// The same rules as tooie_shadow_draw: no tilt over 40 degrees for any actor's shadow; for the one
// under Banjo (within 120 units of him across the ground), never above his feet, and hidden with
// Developer Options > Banjo's Shadow off.
extern "C" void tooie_actor_shadow_draw(uint8_t* rdram, recomp_context* ctx) {
    g_bt_shadow_calls[1].fetch_add(1, std::memory_order_relaxed);
    g_bt_shadow_model[1].store(static_cast<uint32_t>(MEM_W(0x10, ctx->r29)), std::memory_order_relaxed);
    auto rf = [&](gpr a) { const uint32_t w = (uint32_t)MEM_W(0, a); float f; std::memcpy(&f, &w, 4); return f; };
    auto wf = [&](gpr a, float v) { uint32_t w; std::memcpy(&w, &v, 4); MEM_W(0, a) = (int32_t)w; };
    const gpr pos = ctx->r4, rot = ctx->r5;
    if ((static_cast<uint32_t>(pos) & 0xFF800003U) != 0x80000000U || (static_cast<uint32_t>(rot) & 0xFF800003U) != 0x80000000U) return;
    const float p[3] = { rf(pos), rf(ADD32(pos, 4)), rf(ADD32(pos, 8)) };
    const float r[3] = { rf(rot), rf(ADD32(rot, 4)), rf(ADD32(rot, 8)) };
    const gpr banjo_at = static_cast<gpr>(static_cast<int32_t>(0x80136F50U));
    const float b[3] = { rf(banjo_at), rf(ADD32(banjo_at, 4)), rf(ADD32(banjo_at, 8)) };
    const float dx = p[0] - b[0], dz = p[2] - b[2];
    const bool banjos = std::isfinite(dx) && std::isfinite(dz) && dx * dx + dz * dz < 120.0f * 120.0f &&
                        std::fabs(p[1] - b[1]) < 600.0f;
    if (banjos && g_bt_shadow_hidden.load(std::memory_order_relaxed)) {
        ctx->r6 = 0;   // scale 0.0f
        return;
    }
    auto wrap = [](float a) { if (!std::isfinite(a)) return 999.0f; a = std::fmod(a + 180.0f, 360.0f); if (a < 0) a += 360.0f; return a - 180.0f; };
    const bool steep = std::fabs(wrap(r[0])) > 40.0f || std::fabs(wrap(r[2])) > 40.0f;
    const bool above = banjos && p[1] > b[1] + 12.0f;
    // 0.9.124: chbadshad drew only while Banjo walked into the silo (23:35 log: 33, 120 and 91
    // draws in those 2-second windows, none otherwise), yet never within 150 units of him or
    // steeply tilted. Log every one: where it is from Banjo, its tilt, scale and alpha, and,
    // for each new actor, the first 0x60 bytes of its record (to find what it belongs to).
    static int every = 0;
    static std::vector<uint32_t> actors;
    const uint32_t self = static_cast<uint32_t>(ctx->r16);
    float sc; { const uint32_t w = (uint32_t)ctx->r6; std::memcpy(&sc, &w, 4); }
#ifdef __ANDROID__
    if (every < 10 || every % 600 == 0) {
        __android_log_print(ANDROID_LOG_INFO, "BTShadow", "chbadshad %08X: %+.0f %+.0f %+.0f from Banjo, rot %.1f %.1f %.1f, scale %.3f, a3 %08X",
                            self, p[0] - b[0], p[1] - b[1], p[2] - b[2], r[0], r[1], r[2], sc, (uint32_t)ctx->r7);
    }
    if (actors.size() < 8 && std::find(actors.begin(), actors.end(), self) == actors.end() &&
        (self & 0xFF800003U) == 0x80000000U) {
        actors.push_back(self);
        char line[640]; int o = 0;
        for (int i = 0; i < 0x60 && o < 600; i += 4) o += std::snprintf(line + o, sizeof(line) - o, "%08X ", (uint32_t)MEM_W(i, static_cast<gpr>(static_cast<int32_t>(self))));
        __android_log_print(ANDROID_LOG_INFO, "BTShadow", "chbadshad %08X record: %s", self, line);
    }
#endif
    every++;
    static int logged = 0;
    if ((steep || above) && logged < 40) {
        logged++;
#ifdef __ANDROID__
        __android_log_print(ANDROID_LOG_INFO, "BTShadow", "actor shadow%s: rot %.1f %.1f %.1f pos %.0f %.0f %.0f banjo %.0f %.0f %.0f%s%s",
                            banjos ? " (Banjo's)" : "", r[0], r[1], r[2], p[0], p[1], p[2], b[0], b[1], b[2],
                            steep ? " -> flattened" : "", above ? " -> down to his feet" : "");
#endif
    }
    if (steep) {
        wf(rot, 0.0f);
        wf(ADD32(rot, 8), 0.0f);
    }
    if (above) {
        wf(ADD32(pos, 4), b[1] + 4.0f);
    }
}

// 0.9.131: the blink detector. The user sees things vanish for a moment and come back, with
// either camera, and can't make it happen again. Every model draw (func_800DE498) is keyed by
// its position pointer and model; one drawn on 20+ frames in a row, then missing for 1-3 frames,
// then drawn again, is logged (BTBlink) with where it is, how far from Banjo and the camera, its
// scale and area. (It sees what reaches the renderer: the game deciding not to draw something.
// The renderer's own size cull happens later and isn't covered.)
static std::atomic<uint32_t> g_bt_draw_frame{ 0 };   // counted in tooie_rt64_begin_frame
static void bt_blink_check(uint8_t* rdram, recomp_context* ctx, gpr pos) {
    struct Seen { uint32_t last; uint32_t run; float p[3]; };
    static std::unordered_map<uint64_t, Seen> seen;
    static uint32_t cleaned = 0;
    static int logged = 0;
    static auto window = std::chrono::steady_clock::now();
    static int window_logs = 0;
    auto rf = [&](gpr a) { const uint32_t w = (uint32_t)MEM_W(0, a); float f; std::memcpy(&f, &w, 4); return f; };
    const uint32_t cur = g_bt_draw_frame.load(std::memory_order_relaxed);
    const gpr sp = ADD32(ctx->r29, 0xF8);
    const uint32_t model = static_cast<uint32_t>(MEM_W(0x14, sp));
    const uint64_t key = (uint64_t(static_cast<uint32_t>(pos)) << 32) | model;
    Seen& s = seen[key];
    if (s.last == cur && s.run > 0) return;   // drawn twice this frame
    const uint32_t gap = s.run == 0 ? 0 : cur - s.last;
    const float p[3] = { rf(pos), rf(ADD32(pos, 4)), rf(ADD32(pos, 8)) };
    if (gap >= 2 && gap <= 4 && s.run >= 20) {
        const float moved = std::sqrt((p[0] - s.p[0]) * (p[0] - s.p[0]) + (p[1] - s.p[1]) * (p[1] - s.p[1]) + (p[2] - s.p[2]) * (p[2] - s.p[2]));
        const auto now = std::chrono::steady_clock::now();
        if (now - window > std::chrono::seconds(1)) { window = now; window_logs = 0; }
        if (moved < 400.0f && logged < 400 && window_logs < 6) {
            logged++;
            window_logs++;
            const gpr banjo_at = static_cast<gpr>(static_cast<int32_t>(0x80136F50U));
            const float b[3] = { rf(banjo_at), rf(ADD32(banjo_at, 4)), rf(ADD32(banjo_at, 8)) };
            const float db = std::sqrt((p[0] - b[0]) * (p[0] - b[0]) + (p[1] - b[1]) * (p[1] - b[1]) + (p[2] - b[2]) * (p[2] - b[2]));
            float scale; { const uint32_t w = (uint32_t)ctx->r7; std::memcpy(&scale, &w, 4); }
#ifdef __ANDROID__
            __android_log_print(ANDROID_LOG_INFO, "BTBlink", "missing %u frame%s after %u: model %08X at %.0f %.0f %.0f (pos %08X), %.0f from Banjo, scale %.3f, map 0x%X",
                                gap - 1, gap - 1 == 1 ? "" : "s", s.run, model, p[0], p[1], p[2], static_cast<uint32_t>(pos), db, scale,
                                static_cast<uint32_t>(MEM_H(0, static_cast<gpr>(static_cast<int32_t>(0x80132DC2U)))) & 0xFFFFu);
#endif
        }
    }
    s.run = (gap == 1) ? s.run + 1 : 1;
    s.last = cur;
    std::memcpy(s.p, p, sizeof s.p);
    if (cur - cleaned > 600) {
        cleaned = cur;
        for (auto it = seen.begin(); it != seen.end();) {
            if (cur - it->second.last > 300) it = seen.erase(it); else ++it;
        }
    }
}

// 0.9.122: the silo streak survived both shadow hooks (no BTShadow lines at all in the 07:00
// log, and Banjo's Shadow Off hid nothing), so Banjo's shadow is drawn some other way. Every model
// draw goes through func_800DE498 (pos $a1, rot $a2, scale $a3, model at the caller's sp + 0x14):
// draws of the shadow model (the pointer either shadow hook saw) near Banjo get the same rules
// wherever they come from, and every caller that draws something at Banjo's feet is logged once
// (BTDraw), with any steeply tilted draw near him, to find the one that makes the streak.
extern "C" void tooie_model_draw_probe(uint8_t* rdram, recomp_context* ctx) {
    auto rf = [&](gpr a) { const uint32_t w = (uint32_t)MEM_W(0, a); float f; std::memcpy(&f, &w, 4); return f; };
    auto wf = [&](gpr a, float v) { uint32_t w; std::memcpy(&w, &v, 4); MEM_W(0, a) = (int32_t)w; };
    const gpr pos = ctx->r5, rot = ctx->r6;
    // 0.9.123: every 2 seconds, one whole game frame of draws near Banjo is logged (the log
    // only keeps the last minute or two, so 0.9.122's once-per-caller lines had scrolled away).
    const uint32_t frame = static_cast<uint32_t>(MEM_W(0, static_cast<gpr>(static_cast<int32_t>(0x800459C8U))));
    static uint32_t dump_frame = 0;
    static int dump_lines = 0;
    static uint32_t draws = 0;
    draws++;
    if (frame - dump_frame >= 120U) {
#ifdef __ANDROID__
        __android_log_print(ANDROID_LOG_INFO, "BTDraw", "2 s: %u model draws, shadow draws: projected (func_800A6250) %u, chbadshad %u",
                            draws, g_bt_shadow_calls[0].exchange(0), g_bt_shadow_calls[1].exchange(0));
#endif
        draws = 0;
        dump_frame = frame;
        dump_lines = 0;
    }
    const bool dumping = frame == dump_frame && dump_lines < 40;
    if ((static_cast<uint32_t>(pos) & 0xFF800003U) != 0x80000000U) return;
    bt_blink_check(rdram, ctx, pos);
    const gpr banjo_at = static_cast<gpr>(static_cast<int32_t>(0x80136F50U));
    const float b[3] = { rf(banjo_at), rf(ADD32(banjo_at, 4)), rf(ADD32(banjo_at, 8)) };
    const float p[3] = { rf(pos), rf(ADD32(pos, 4)), rf(ADD32(pos, 8)) };
    const float dx = p[0] - b[0], dz = p[2] - b[2], dy = p[1] - b[1];
    if (!(dx * dx + dz * dz < 150.0f * 150.0f) || !(dy > -300.0f && dy < 400.0f)) return;
    const bool has_rot = (static_cast<uint32_t>(rot) & 0xFF800003U) == 0x80000000U;
    float r[3] = { 0.0f, 0.0f, 0.0f };
    if (has_rot) { r[0] = rf(rot); r[1] = rf(ADD32(rot, 4)); r[2] = rf(ADD32(rot, 8)); }
    const gpr sp = ADD32(ctx->r29, 0xF8);   // the caller's sp (tooie_rt64_model_pos runs after the frame is made)
    const uint32_t model = static_cast<uint32_t>(MEM_W(0x14, sp));
    uint32_t caller = static_cast<uint32_t>(ctx->r31);
    if (caller >= 0x800DE448U && caller < 0x800DE498U) caller = static_cast<uint32_t>(MEM_W(0x1C, sp));   // through func_800DE448
    float scale; { const uint32_t w = (uint32_t)ctx->r7; std::memcpy(&scale, &w, 4); }
    auto wrap = [](float a) { if (!std::isfinite(a)) return 999.0f; a = std::fmod(a + 180.0f, 360.0f); if (a < 0) a += 360.0f; return a - 180.0f; };
    const bool steep = has_rot && (std::fabs(wrap(r[0])) > 40.0f || std::fabs(wrap(r[2])) > 40.0f);
    const bool shadow = model != 0 && (model == g_bt_shadow_model[0].load(std::memory_order_relaxed) ||
                                       model == g_bt_shadow_model[1].load(std::memory_order_relaxed));
    static std::mutex m;
    static std::vector<uint32_t> seen;
    static int steep_logged = 0;
    {
        std::lock_guard<std::mutex> lock(m);
        const bool fresh = seen.size() < 64 && std::find(seen.begin(), seen.end(), caller) == seen.end();
        if (fresh) seen.push_back(caller);
        if (fresh || dumping || (steep && steep_logged < 60)) {
            if (dumping) dump_lines++;
            else if (!fresh) steep_logged++;
#ifdef __ANDROID__
            __android_log_print(ANDROID_LOG_INFO, "BTDraw", "%s %u: caller %08X model %08X%s: pos %+.0f %+.0f %+.0f from Banjo, rot %.1f %.1f %.1f, scale %.3f",
                                fresh ? "new" : dumping ? "frame" : "steep", frame, caller, model, shadow ? " (shadow model)" : "",
                                dx, dy, dz, r[0], r[1], r[2], scale);
#endif
        }
    }
    if (!shadow) return;
    if (g_bt_shadow_hidden.load(std::memory_order_relaxed)) { ctx->r7 = 0; return; }
    if (steep) { wf(rot, 0.0f); wf(ADD32(rot, 8), 0.0f); }
    if (dy > 12.0f) wf(ADD32(pos, 4), b[1] + 4.0f);
}

// 0.9.125: Banjo's shadow, found at last. Tooie draws it as a projected shadow: func_800A6250
// (from func_800A69F0 / func_800A6B24 / func_800A6DAC) builds a matrix that flattens the
// owner's own model onto the floor plane along a light direction ($a3), from the floor's normal
// ($a2, 3 floats) and a point on it ($a1, whose y func_800A69F0 sets to the floor height), then
// draws the model through it (the two draws at Banjo's feet in the 0.9.123/124 BTDraw logs).
// Walking into a silo's side, the floor found is the silo's sloped rim above Banjo's feet, so his
// silhouette is projected onto a steep plane: the dark spike. A plane steeper than 45 degrees
// becomes level, and near Banjo the plane goes no higher than his feet. Banjo's Shadow Off (the
// developer option) skips the draw. Returns 0 to skip.
extern "C" int tooie_projected_shadow(uint8_t* rdram, recomp_context* ctx) {
    auto rf = [&](gpr a) { const uint32_t w = (uint32_t)MEM_W(0, a); float f; std::memcpy(&f, &w, 4); return f; };
    auto wf = [&](gpr a, float v) { uint32_t w; std::memcpy(&w, &v, 4); MEM_W(0, a) = (int32_t)w; };
    const gpr pos = ctx->r5, nrm = ctx->r6;
    if ((static_cast<uint32_t>(pos) & 0xFF800003U) != 0x80000000U || (static_cast<uint32_t>(nrm) & 0xFF800003U) != 0x80000000U) return 1;
    const gpr banjo_at = static_cast<gpr>(static_cast<int32_t>(0x80136F50U));
    const float b[3] = { rf(banjo_at), rf(ADD32(banjo_at, 4)), rf(ADD32(banjo_at, 8)) };
    const float p[3] = { rf(pos), rf(ADD32(pos, 4)), rf(ADD32(pos, 8)) };
    const float n[3] = { rf(nrm), rf(ADD32(nrm, 4)), rf(ADD32(nrm, 8)) };
    const float dx = p[0] - b[0], dz = p[2] - b[2];
    const bool banjos = std::isfinite(dx) && std::isfinite(dz) && dx * dx + dz * dz < 100.0f * 100.0f;
    g_bt_shadow_calls[0].fetch_add(1, std::memory_order_relaxed);
    if (banjos && g_bt_shadow_hidden.load(std::memory_order_relaxed)) return 0;
    const float len = std::sqrt(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
    const bool steep = !std::isfinite(len) || len < 1e-4f || n[1] / len < 0.7071f;
    // 0.9.126: 0.9.125 got rid of the spike, but on the silo the plane still came out 7-17
    // above his feet (17:11 log), and only over 12 was lowered, so the flattened silhouette cut
    // through his legs and he looked black (user, 6 Dec). Near Banjo the plane now never goes
    // over 2 above his feet, and when the floor was a wall it's put right at them.
    const bool above = banjos && (p[1] > b[1] + 2.0f || (steep && p[1] > b[1]));
    static int logged = 0;
    if ((steep || above) && logged < 60) {
        logged++;
#ifdef __ANDROID__
        __android_log_print(ANDROID_LOG_INFO, "BTShadow", "projected shadow%s: normal %.2f %.2f %.2f, plane %+.0f %+.0f %+.0f from Banjo%s%s",
                            banjos ? " (Banjo's)" : "", n[0], n[1], n[2], dx, p[1] - b[1], dz,
                            steep ? " -> level" : "", above ? " -> down to his feet" : "");
#endif
    }
    if (steep) { wf(nrm, 0.0f); wf(ADD32(nrm, 4), 1.0f); wf(ADD32(nrm, 8), 0.0f); }
    if (above) wf(ADD32(pos, 4), b[1] + 0.5f);
    return 1;
}

extern "C" void tooie_camera_recenter(uint8_t* rdram, recomp_context* ctx) {
    (void)rdram; (void)ctx;
    bt_camera_recenter();
}

extern "C" void tooie_camera_gate(int which) {
    bt_camera_gate(which);
}

extern "C" void tooie_own_camera(uint8_t* rdram, recomp_context* ctx) {
    const uint32_t vp = uint32_t(ctx->r3) - 12U;   // func_800CA628's $v1 has walked 3 floats on
    if ((vp & 0xFF800000U) != 0x80000000U) return;
    bt_camera_place(rdram, vp);
}

extern "C" uint32_t tooie_camera_turn_speed(uint32_t game_speed_bits) {
    return game_speed_bits;   // 0.9.85's faster turn; unused since our own camera (0.9.86)
}

// Video > Banjo & Kazooie Detail (0.9.75). The game draws Banjo and Kazooie with a detailed
// model (asset 0x62A, 1756 triangles) when the camera is within 800 units and a lighter one
// (0x62B, 1384) beyond that. The choice comes from a two-entry table in the game's data at
// 0x80117DD0, 16 bytes each: f32 from-distance, u32, u32 model, u32 (found 3 Dec from the
// user's marks: camera 924 away -> 0x62B, 636 -> 0x62A; the field at player+0x4D8 switched).
// Always Detailed moves the second entry's distance (0x80117DE0, 800.0) out to 1e9, after
// checking both model ids are where expected; Auto puts 800.0 back.
// Video > Draw Distance (0.9.109). func_800DE498, the shared model renderer, culls a model
// further than 4000 units from the camera when it's further than 50 x its size x its draw scale
// (0x800DE654..0x800DE688: f2 = scale * radius * D_8012C830 * 50.0, kept as the model's max
// distance if under the default 30000); then max x the zoom factor (func_800E42C0) against the
// distance. Banjo-Kazooie's modelRender does the same. Far doubles the 50, Very Far quadruples
// it; the 30000 cap and the level geometry are untouched.
static std::atomic<int> g_bt_draw_distance{ 1 };
extern "C" void bt_set_draw_distance(int level) { g_bt_draw_distance.store(level); }
extern "C" void tooie_draw_distance(uint8_t* rdram, recomp_context* ctx) {
    (void)rdram;
    const int level = g_bt_draw_distance.load(std::memory_order_relaxed);
    if (level <= 0) return;
    ctx->f2.fl *= (level >= 2) ? 4.0f : 2.0f;
}
// Video > Model Detail (0.9.109). Models carry level-of-detail branches in their geo layout:
// func_800DD214 (cmd 8 of the geo command table at *0x8012CF8C; Banjo-Kazooie's
// modelRender_geoCmd_LOD) draws a branch when min < distance <= max, comparing squares; the
// squared distance is in f0 at 0x800DD298. High divides it by 16 (the distance by 4).
static std::atomic<int> g_bt_model_detail{ 1 };
extern "C" void bt_set_model_detail(int level) { g_bt_model_detail.store(level); }
extern "C" void tooie_model_lod(uint8_t* rdram, recomp_context* ctx) {
    (void)rdram;
    if (g_bt_model_detail.load(std::memory_order_relaxed) <= 0) return;
    ctx->f0.fl *= (1.0f / 16.0f);
}
// Video > Game Frame Rate (0.9.115): see banjotooie.us.toml (func_80015178). 0 Original;
// 1 "30 Everywhere": an area asking for 20 fps (divisor 3) gets 30 (divisor 2); 2 "60
// (Experimental)": 20 and 30 both become 60 (divisor 1). The game's logic is timed by the real
// frame time (Banjo-Kazooie's time.c: delta = VI frames elapsed / 60), so it shouldn't speed up,
// but anything counted in frames would. Minigames asking for 15 (4) are left alone.
static std::atomic<int> g_bt_frame_rate{ 0 };
static std::atomic<uint32_t> g_bt_frames_raw{ 0 };   // what func_80014F4C last returned
static std::atomic<uint32_t> g_bt_divisor_asked{ 0 };   // what the game last asked for
#if defined(__ANDROID__)
extern "C" void rt64_android_set_game_native_rate(int enabled);   // android/patches/rt64-android.patch
extern "C" void bt_android_set_vsync_vi(bool on);                   // android/jni/perf_hint.cpp
extern "C" uint64_t bt_android_vi_count();                          // 0 unless the VI is tied to the screen
#endif
// 0.9.121: at 60 the game draws every frame, so RT64 stops adding in-between frames (with them
// as well it never held a steady 60; RT64's Frame Rate at 30 fixed it by hand; user, 5 Dec).
extern "C" void bt_set_full_30(int mode) {
    g_bt_frame_rate.store(mode);
#if defined(__ANDROID__)
    rt64_android_set_game_native_rate(mode == 2 ? 1 : 0);
    bt_android_set_vsync_vi(mode == 2);   // 0.9.127
#endif
}
static uint32_t bt_divisor_for(uint32_t asked) {
    const int mode = g_bt_frame_rate.load(std::memory_order_relaxed);
    if (mode == 1 && asked == 3U) return 2U;
    // 60 (mode 2) sped the game up (user, 5 Dec): it's back as a test (0.9.120) while that's tracked down.
    if (mode == 2 && (asked == 2U || asked == 3U)) return 1U;
    return asked;
}
// Once a frame (tooie_rt64_begin_frame): the setting applies at once, not only at the next area.
extern "C" void bt_camera_frame_begin(uint8_t* rdram);   // src/bt_camera.cpp
void bt_apply_frame_rate(uint8_t* rdram, uint32_t current) {
    const uint32_t asked = g_bt_divisor_asked.load(std::memory_order_relaxed);
    if (asked == 0U) return;
    const uint32_t want = bt_divisor_for(asked);
    if (want != current) {
        MEM_W(0, static_cast<gpr>(static_cast<int32_t>(0x8007913CU))) = static_cast<int32_t>(want);
    }
    // While testing 60 (0.9.120): what the game's clock does, every 2 s. func_800D8FA0(frames)
    // makes the delta (0x8012C760) from the VI frames elapsed (halfword at 0x80078F64, via
    // func_80014F4C), so at 60 frames should read 1 and the delta 0.0167; if frames stays 2, the
    // game counts 2 VI frames per frame and runs double speed.
    static auto last = std::chrono::steady_clock::now();
    static uint32_t frames_seen = 0;
    ++frames_seen;
    const auto now = std::chrono::steady_clock::now();
    if (g_bt_frame_rate.load(std::memory_order_relaxed) == 2 && now - last > std::chrono::seconds(2)) {
        const double secs = std::chrono::duration<double>(now - last).count();
        const uint32_t dw = read_word(rdram, 0x8012C760U);
        float delta; std::memcpy(&delta, &dw, 4);
        const int16_t frames = static_cast<int16_t>(MEM_HU(0, static_cast<gpr>(static_cast<int32_t>(0x80078F64U))));
        std::fprintf(stderr, "[fps60] divisor %u, game frames/s %.1f, VI frames per game frame %d (raw %u), delta %.4f (x%.2f real time)\n",
                     read_word(rdram, 0x8007913CU), frames_seen / secs, int(frames), g_bt_frames_raw.load(), double(delta), frames_seen / secs * double(delta));
        frames_seen = 0;
        last = now;
    }
}
// func_80014F4C returns the VI frames elapsed since the last game frame; the main loop feeds it to
// func_800D8FA0, which makes the game's delta. At 60 (Game Frame Rate test), more than the divisor
// (1) can't be real time passing at that rate, so it's limited to the divisor (0.9.120).
extern "C" void tooie_frames_elapsed(uint8_t* rdram, recomp_context* ctx) {
    (void)rdram;
    const int32_t frames = static_cast<int32_t>(ctx->r2);
    g_bt_frames_raw.store(static_cast<uint32_t>(frames), std::memory_order_relaxed);
    if (g_bt_frame_rate.load(std::memory_order_relaxed) == 2 && frames > 1) {
        ctx->r2 = 1;
    }
#if defined(__ANDROID__)
    // 0.9.128: with the VI tied to the screen (0.9.127), the refreshes that really went by since
    // the last game frame are known. When a frame ran late (one refresh missed), the game now
    // moves two steps' worth instead of one, so it catches up instead of slowing down and
    // stuttering (up to 2; the game thread was near its limit, at 55-60 frames a second).
    // 0.9.130: off again. It ran the game at double speed (user, 6 Dec): the frame counter at
    // 0x800459C8 doesn't advance once per game frame at 60, so two refreshes always seemed to
    // have passed. Back to a fixed 1/60 per frame until it's keyed to something reliable.
    if (false && g_bt_frame_rate.load(std::memory_order_relaxed) == 2) {
        const uint64_t vi = bt_android_vi_count();
        const uint32_t frame = static_cast<uint32_t>(MEM_W(0, static_cast<gpr>(static_cast<int32_t>(0x800459C8U))));
        static uint64_t last_vi = 0;
        static uint32_t last_frame = 0;
        static int32_t steps = 1;
        if (vi != 0 && frame != last_frame) {
            const uint64_t passed = last_vi == 0 ? 1 : vi - last_vi;
            steps = static_cast<int32_t>(std::clamp<uint64_t>(passed, 1, 2));
            last_vi = vi;
            last_frame = frame;
        }
        if (vi != 0) ctx->r2 = steps;
    }
#endif
}
extern "C" void tooie_frame_divisor(uint8_t* rdram, recomp_context* ctx) {
    (void)rdram;
    const uint32_t asked = static_cast<uint32_t>(ctx->r4);
    g_bt_divisor_asked.store(asked, std::memory_order_relaxed);
    const uint32_t want = bt_divisor_for(asked);
    static int logged = 0;
    if (want != asked) {
        ctx->r4 = want;
        if (logged < 8) {
            logged++;
            std::fprintf(stderr, "[fps] the game asked for divisor %u (%u fps): running at %u fps\n", asked, 60U / asked, 60U / want);
        }
    }
}
static std::atomic<bool> g_bt_always_detailed{ false };
extern "C" void bt_set_always_detailed(int on) { g_bt_always_detailed.store(on != 0); }

static void bt_apply_player_detail(uint8_t* rdram) {
    constexpr uint32_t kLodTable = 0x80117DD0U;
    if (read_word(rdram, kLodTable + 0x8U) != 0x62AU || read_word(rdram, kLodTable + 0x18U) != 0x62BU) return;
    constexpr uint32_t kGameDistance = 0x44480000U;   // 800.0f
    constexpr uint32_t kFar = 0x4E6E6B28U;            // 1e9f
    const uint32_t cur = read_word(rdram, kLodTable + 0x10U);
    const uint32_t want = g_bt_always_detailed.load(std::memory_order_relaxed) ? kFar : kGameDistance;
    if (cur != want && (cur == kGameDistance || cur == kFar)) write_word(rdram, kLodTable + 0x10U, want);
}

extern "C" void tooie_rt64_begin_frame(uint8_t* rdram, recomp_context* ctx) {
    (void)ctx;
    g_bt_draw_frame.fetch_add(1, std::memory_order_relaxed);
    bt_camera_new_frame();
    bt_camera_frame_begin(rdram);
    bt_apply_player_detail(rdram);
#if defined(__ANDROID__)
    // The game's own thread (the one building each frame): part of the performance hints, and on
    // the prime core(s) (android/jni/perf_hint.cpp, cpu_layout.cpp; from DK64, 18 Nov).
    static thread_local bool android_thread_set = false;
    if (!android_thread_set) {
        android_thread_set = true;
        bt_android_perf_hint_add_thread();
        bt_android_set_thread_role(0);
    }
    // Smoothness (0.9.45): how evenly the game's own frames come. RT64 blends between the last
    // two game frames by time, so uneven game frames show as uneven motion (camera judder) even
    // when the screen holds 60. Every 5 s: the gaps between game frames.
    {
        static std::vector<float> gaps, yawSteps;
        static auto last = std::chrono::steady_clock::time_point{};
        // The game camera's turn per game frame (yaw, 0x8012CEAC, degrees): if the game itself
        // turns unevenly (a step, then none), blending can't hide it.
        {
            static float prevYaw = 0; static bool havePrev = false;
            const uint32_t yw = read_word(rdram, 0x8012CEACU);
            float yaw; std::memcpy(&yaw, &yw, sizeof yaw);
            if (std::isfinite(yaw)) {
                if (havePrev) {
                    float d = yaw - prevYaw;
                    while (d > 180.0f) d -= 360.0f;
                    while (d < -180.0f) d += 360.0f;
                    yawSteps.push_back(d);
                }
                prevYaw = yaw; havePrev = true;
            }
        }
        static auto windowStart = std::chrono::steady_clock::time_point{};
        const auto now = std::chrono::steady_clock::now();
        if (last.time_since_epoch().count() != 0) {
            gaps.push_back(std::chrono::duration<float, std::milli>(now - last).count());
        }
        last = now;
        // The rate the game really runs at (0.9.50): the median of the last 9 gaps, snapped to
        // 20/30/60 and held until a new rate has lasted 6 frames. The VI divisor RT64 was told
        // can disagree with it (title screens run at 20 Hz), which spaces the in-between frames
        // wrongly: a small regular jitter.
        if (!gaps.empty()) {
            static float ring[9]; static int ringN = 0, ringAt = 0, candidate = 0, candidateRun = 0;
            ring[ringAt] = gaps.back(); ringAt = (ringAt + 1) % 9; if (ringN < 9) ringN++;
            if (ringN >= 5) {
                float r[9]; std::copy(ring, ring + ringN, r); std::sort(r, r + ringN);
                const float m = r[ringN / 2];
                const int rate = m > 42.0f ? 20 : (m > 25.0f ? 30 : 60);
                if (rate == candidate) candidateRun++; else { candidate = rate; candidateRun = 1; }
                if (candidateRun >= 6 || g_bt_measured_rate == 0) g_bt_measured_rate = candidate;
            }
        }
        if (windowStart.time_since_epoch().count() == 0) windowStart = now;
        if (now - windowStart >= std::chrono::seconds(5) && gaps.size() > 10) {
            std::vector<float> g = gaps;
            std::sort(g.begin(), g.end());
            const float med = g[g.size() / 2];
            int off = 0, jumps = 0;
            for (size_t i = 0; i < gaps.size(); i++) {
                if (std::fabs(gaps[i] - med) > 5.0f) off++;
                if (i > 0 && std::fabs(gaps[i] - gaps[i - 1]) > 8.0f) jumps++;
            }
            static uint32_t lastOverrides = 0;
            std::fprintf(stderr, "Perf game frames: %zu, gap median %.1f ms, p10 %.1f, p90 %.1f, max %.1f | off by > 5 ms %d, jumps > 8 ms %d | rate measured %d, VI %u, frames corrected %u\n",
                         gaps.size(), med, g[g.size() / 10], g[g.size() * 9 / 10], g.back(), off, jumps,
                         g_bt_measured_rate, g_bt_vi_rate, g_bt_rate_overrides - lastOverrides);
            lastOverrides = g_bt_rate_overrides;
            // Camera: game frames spent turning, how evenly (a step half or double the one before
            // is uneven; a stop in the middle of a turn is a hitch), and whether RT64 blended it.
            int turning = 0, uneven = 0, stops = 0;
            float maxStep = 0;
            for (size_t i = 0; i < yawSteps.size(); i++) {
                const float a = std::fabs(yawSteps[i]);
                maxStep = std::max(maxStep, a);
                if (a > 0.3f) turning++;
                if (i > 0) {
                    const float b = std::fabs(yawSteps[i - 1]);
                    if (a > 0.3f && b > 0.3f && (a > 2.0f * b || b > 2.0f * a)) uneven++;
                    if (a < 0.05f && b > 0.5f && i + 1 < yawSteps.size() && std::fabs(yawSteps[i + 1]) > 0.5f) stops++;
                }
            }
            static uint32_t lastLerped = 0, lastNotLerped = 0, lastMismatch = 0;
            const uint32_t lerped = g_bt_rt64_cam_lerped.load(std::memory_order_relaxed);
            const uint32_t notLerped = g_bt_rt64_cam_not_lerped.load(std::memory_order_relaxed);
            const uint32_t mismatch = g_bt_rt64_projection_mismatches.load(std::memory_order_relaxed);
            static uint32_t lastTeleports = 0;
            const uint32_t teleports = g_bt_rt64_teleports.load(std::memory_order_relaxed);
            std::fprintf(stderr, "Perf camera: turning %d of %zu game frames, uneven steps %d, stops mid-turn %d, biggest step %.1f deg | rendered with the camera blended %u, not blended %u, projection mismatches %u | teleports (objects not blended) %u | models tagged %.1f per frame (mode %d), objects with ids %.1f per frame, warped/respawned %llu\n",
                         turning, yawSteps.size(), uneven, stops, maxStep,
                         lerped - lastLerped, notLerped - lastNotLerped, mismatch - lastMismatch, teleports - lastTeleports,
                         gaps.empty() ? 0.0 : double(g_window_model_groups) / double(gaps.size()), g_bt_interp_mode.load(std::memory_order_relaxed),
                         gaps.empty() ? 0.0 : double(g_window_object_groups) / double(gaps.size()),
                         (unsigned long long)g_window_object_jumps);
            g_window_object_jumps = 0;
            g_window_model_groups = 0;
            g_window_object_groups = 0;
            lastLerped = lerped; lastNotLerped = notLerped; lastMismatch = mismatch; lastTeleports = teleports;
            std::fflush(stderr);
            gaps.clear();
            yawSteps.clear();
            windowStart = now;
        }
    }
#endif
    if (rt64_disabled()) {
        return;
    }

    const uint32_t frame = read_word(rdram, kGameFrameCount);
    if (rt64_trace_enabled()) {
        std::fprintf(stderr,
                     "[rt64] frame=%u enables=%u roots=%u bones=%u "
                     "sky=%u projs=%u failures=%u(0x%X) | rt64 decoded: enables=%u "
                     "groups=%u matched=%u matched_sky=%u proj_mismatch=%u "
                     "| proj ids: auto=%u game=%u sky=%u ortho=%u | widened: sky=%u other=%u | not-widened: sky=%u other=%u\n",
                     frame,
                     g_frame_enables,
                     g_frame_root_groups,
                     g_frame_bone_groups,
                     g_frame_sky_groups,
                     g_frame_projections,
                     g_frame_failures,
                     g_frame_failure_mask,
                     g_bt_rt64_decoded_enables.load(std::memory_order_relaxed),
                     g_bt_rt64_decoded_groups.load(std::memory_order_relaxed),
                     g_bt_rt64_matched_transforms.load(std::memory_order_relaxed),
                     g_bt_rt64_matched_sky.load(std::memory_order_relaxed),
                     g_bt_rt64_projection_mismatches.load(std::memory_order_relaxed),
                     g_bt_rt64_proj_id_auto.load(std::memory_order_relaxed),
                     g_bt_rt64_proj_id_gameplay.load(std::memory_order_relaxed),
                     g_bt_rt64_proj_id_sky.load(std::memory_order_relaxed),
                     g_bt_rt64_proj_id_ortho.load(std::memory_order_relaxed),
                     g_bt_rt64_proj_adjusted_sky.load(std::memory_order_relaxed),
                     g_bt_rt64_proj_adjusted_other.load(std::memory_order_relaxed),
                     g_bt_rt64_proj_skipped_sky.load(std::memory_order_relaxed),
                     g_bt_rt64_proj_skipped_other.load(std::memory_order_relaxed));
        std::fflush(stderr);
    }
    g_model_frame.fetch_add(1, std::memory_order_relaxed);
    g_window_model_groups += g_frame_model_groups;
    g_frame_model_groups = 0;
    g_window_object_groups += g_frame_object_groups;
    g_frame_object_groups = 0;
    g_frame_enables = 0;
    g_frame_root_groups = 0;
    g_frame_bone_groups = 0;
    g_frame_sky_groups = 0;
    g_frame_projections = 0;
    g_frame_failures = 0;
    g_frame_failure_mask = 0;

    // Report the projection sequence whenever it differs from last frame, which
    // is the condition RT64's positional matching cannot express.
    bool proj_sequence_changed = g_frame_proj_count != g_prev_proj_count;
    if (!proj_sequence_changed) {
        for (uint32_t i = 0; i < g_frame_proj_count && i < kProjectionIdLogCount; ++i) {
            if (g_frame_proj_ids[i] != g_prev_proj_ids[i]) {
                proj_sequence_changed = true;
                break;
            }
        }
    }
    if (proj_sequence_changed && rt64_trace_enabled()) {
        std::fprintf(stderr, "[rt64] frame=%u projection sequence ->", frame);
        for (uint32_t i = 0; i < g_frame_proj_count && i < kProjectionIdLogCount; ++i) {
            std::fprintf(stderr, " 0x%08X", g_frame_proj_ids[i]);
        }
        std::fprintf(stderr, "\n");
        std::fflush(stderr);
    }
    for (uint32_t i = 0; i < kProjectionIdLogCount; ++i) {
        g_prev_proj_ids[i] = g_frame_proj_ids[i];
        g_frame_proj_ids[i] = 0;
    }
    g_prev_proj_count = g_frame_proj_count;
    g_frame_proj_count = 0;

    // A draw interrupted by a state change would otherwise leave a scope open
    // and mis-pair every later group, so drop them at the frame boundary.
    if (g_root_scope_depth != 0U || g_bone_scope_depth != 0U) {
        if (rt64_trace_enabled()) {
            std::fprintf(stderr,
                         "[rt64] scope imbalance at frame boundary: roots=%u "
                         "bones=%u\n",
                         g_root_scope_depth,
                         g_bone_scope_depth);
            std::fflush(stderr);
        }
        g_root_scope_depth = 0;
        g_bone_scope_depth = 0;
    }
    g_player_scope_depth = 0;
    g_player_key = 0;

    if (!append_command(rdram, kRenderBufferState, kEnableWord0,
                        kEnableWord1)) {
        note_append_failure(0U);
        return;
    }
    ++g_frame_enables;

    // Tooie's VI manager keeps its current frame divisor at 0x8007913C: 2 for
    // the usual 30 Hz, 3 for the 20 Hz some overlays select. Report the rate
    // the game is actually running at, which is what RT64 interpolates from.
    bt_apply_frame_rate(rdram, read_word(rdram, kViRetraceInterval));
    const uint32_t divisor = read_word(rdram, kViRetraceInterval);
    const uint32_t vi_rate =
        (divisor > 0U && divisor <= 60U) ? 60U / divisor : 30U;
    // 0.9.50: the rate measured from the game's own frames wins when it disagrees.
    const uint32_t refresh_rate =
        g_bt_measured_rate != 0 ? static_cast<uint32_t>(g_bt_measured_rate) : vi_rate;
    g_bt_vi_rate = vi_rate;
    if (refresh_rate != vi_rate) ++g_bt_rate_overrides;
    if (!append_command(rdram, kRenderBufferState, kSetRefreshRateWord0,
                        refresh_rate)) {
        note_append_failure(1U);
    }
}

// func_80098BA8 is the player draw wrapper, so its entry and its exit bracket
// exactly the draws that belong to one player.
extern "C" void tooie_rt64_player_scope(uint8_t* rdram, recomp_context* ctx,
                                        uint32_t stage) {
    if (rt64_disabled()) {
        return;
    }
    if (stage == 1U) {
        if (g_player_scope_depth++ == 0U) {
            g_player_key =
                stable_player_key(rdram, static_cast<uint32_t>(ctx->r4));
            g_root_scope_depth = 0;
            g_bone_scope_depth = 0;
        }
        return;
    }

    if (g_player_scope_depth == 0U) {
        return;
    }

    if (--g_player_scope_depth == 0U) {
        g_player_key = 0;
        g_root_scope_depth = 0;
        g_bone_scope_depth = 0;
    }
}

// 0x800DF12C is where func_800DE498 has just written the root display-list
// pointer back to the graphics buffers, i.e. immediately after its own
// gSPMatrix and before CPU animation and the geometry walker. 0xF8($sp) holds
// the address of the display-list cursor and 0x10C($sp) the model's geometry
// list, both read from the same stack slots the function itself uses.
//
// The same site serves the skybox: it reaches the shared renderer through
// func_800DE448 as well, so whichever scope is active decides the identity --
// the player's model, or the sky layer the draw loop is on.
// func_800DE498's entry (0x800DE4A4, just after `or $s0, $a1, $zero`): its position argument,
// for the object id at the root hook further down the same call.
// Props for the Analog Camera (0.9.106): every model drawn this frame that carries its own
// collision list (rocks, tents, crates, silos, ... but not Banjo, enemies or the sky), with where
// it was drawn. func_800DE498(gfx, f32 pos[3], f32 rot[3], f32 scale, f32* ?, model): at this hook
// the frame is 0xF8 deep, so the model is the caller's fifth argument at sp + 0x10C. A model is
// Banjo-Kazooie's format (magic 0xB; vertex list at +0x10, collision list at +0x1C, the same as
// the map's). The camera reads the last complete frame's list.
namespace {
struct BtPropDrawC { float pos[3]; float rot[3]; float scale; uint32_t model; };
std::mutex g_prop_mutex;
std::vector<BtPropDrawC> g_props_building, g_props_done;
uint32_t g_props_frame = 0;
std::atomic<uint32_t> g_props_frame_seen{ 0xFFFFFFFFU };
}
extern "C" int bt_prop_draws(void* out, int max) {
    std::lock_guard<std::mutex> lock(g_prop_mutex);
    const int n = std::min<int>(max, int(g_props_done.size()));
    if (n > 0) std::memcpy(out, g_props_done.data(), sizeof(BtPropDrawC) * size_t(n));
    return n;
}
static void record_prop_draw(uint8_t* rdram, recomp_context* ctx) {
    if (g_player_scope_depth != 0U || g_sky_draw_depth != 0U) return;
    const uint32_t pos = static_cast<uint32_t>(ctx->r5);
    const uint32_t model = static_cast<uint32_t>(MEM_W(0x10CU, ctx->r29));
    const uint32_t frame = g_model_frame.load(std::memory_order_relaxed);
    // Most draws aren't props: check that before taking the lock (0.9.114).
    const bool candidate = pos != 0U && in_rdram(pos, 12U) && in_rdram(model, 0x20U) &&
                           read_word(rdram, model) == 0xBU &&
                           read_word(rdram, model + 0x1CU) != 0U && read_word(rdram, model + 0x1CU) <= 0x100000U;
    if (!candidate && frame == g_props_frame_seen.load(std::memory_order_relaxed)) return;
    std::lock_guard<std::mutex> lock(g_prop_mutex);
    if (frame != g_props_frame) {
        g_props_done.swap(g_props_building);
        g_props_building.clear();
        g_props_frame = frame;
        g_props_frame_seen.store(frame, std::memory_order_relaxed);
    }
    if (!candidate || g_props_building.size() >= 256U) return;
    BtPropDrawC d{};
    auto rf = [&](uint32_t a) { const uint32_t bits = read_word(rdram, a); float f; std::memcpy(&f, &bits, 4); return f; };
    for (int k = 0; k < 3; ++k) d.pos[k] = rf(pos + 4U * k);
    const uint32_t rot = static_cast<uint32_t>(ctx->r6);
    if (rot != 0U && in_rdram(rot, 12U)) {
        for (int k = 0; k < 3; ++k) d.rot[k] = rf(rot + 4U * k);
    }
    const uint32_t sbits = static_cast<uint32_t>(ctx->r7);
    std::memcpy(&d.scale, &sbits, 4);
    if (!(d.scale > 0.01f && d.scale < 100.0f)) d.scale = 1.0f;
    for (float v : d.pos) if (!std::isfinite(v)) return;
    for (float& v : d.rot) if (!std::isfinite(v)) v = 0.0f;
    d.model = model;
    g_props_building.push_back(d);
}

extern "C" void tooie_rt64_model_pos(uint8_t* rdram, recomp_context* ctx) {
    g_model_pos = static_cast<uint32_t>(ctx->r5);
    g_model_sp = static_cast<uint32_t>(ctx->r29);
    record_prop_draw(rdram, ctx);
}

extern "C" void tooie_rt64_push_player_root(uint8_t* rdram,
                                            recomp_context* ctx) {
    if (rt64_disabled()) {
        return;
    }

    const bool in_player = g_player_scope_depth != 0U;
    const bool in_sky = g_sky_draw_depth != 0U;
    const int interp_mode = g_bt_interp_mode.load(std::memory_order_relaxed);
    const bool tag_all = interp_mode == 5;
    const bool tag_objects = interp_mode != 5 && interp_mode != 6;   // 6 = Guess objects (before 0.9.104)
    if (!in_player && !in_sky && !tag_all && !tag_objects) {
        return;
    }

    const uint32_t depth = g_root_scope_depth++;
    if (depth >= kRootScopeCount) {
        return;
    }

    RootScope& scope = g_root_scopes[depth];
    scope = {};

    const uint32_t cursor = static_cast<uint32_t>(MEM_W(0xF8U, ctx->r29));
    if (!in_rdram(cursor, sizeof(uint32_t))) {
        return;
    }

    if (in_sky) {
        if (g_sky_layer >= kSkyboxLayerCount) {
            return;
        }
        scope.transform_id = kSkyboxTransformIdBase +
            g_sky_layer * kSkyboxTransformIdStride;
        scope.pushed = append_matrix_group(rdram, cursor, scope.transform_id,
                                           kRootGroupFlags);
        if (scope.pushed) {
            ++g_frame_sky_groups;
        }
        else {
            note_append_failure(3U);
        }
        return;
    }

    const uint32_t model = static_cast<uint32_t>(MEM_W(0x10CU, ctx->r29));
    if (!in_rdram(model, sizeof(uint32_t))) {
        return;
    }

    scope.transform_id = in_player ? player_model_transform_id(g_player_key, model)
                       : tag_all  ? all_model_transform_id(model)
                                  : object_transform_id(rdram, g_model_pos, model, g_model_sp);
    if (scope.transform_id == 0U) {
        return;
    }

    scope.pushed =
        append_matrix_group(rdram, cursor, scope.transform_id, kRootGroupFlags);
    if (scope.pushed) {
        if (in_player) {
            ++g_frame_root_groups;
        }
        else if (tag_all) {
            ++g_frame_model_groups;
        }
        else {
            ++g_frame_object_groups;
        }
    }
    else {
        note_append_failure(2U);
    }
}

// 0x800DF238 is the first instruction after Tooie restores or pops its root
// model matrix, so the N64 scope and the RT64 group close together.
extern "C" void tooie_rt64_pop_player_root(uint8_t* rdram,
                                           recomp_context* ctx) {
    if (rt64_disabled()) {
        return;
    }
    if (g_root_scope_depth == 0U) {
        return;
    }

    const uint32_t depth = --g_root_scope_depth;
    if (depth >= kRootScopeCount) {
        return;
    }

    RootScope& scope = g_root_scopes[depth];
    if (scope.pushed) {
        const uint32_t cursor = static_cast<uint32_t>(MEM_W(0xF8U, ctx->r29));
        if (!append_command(rdram, cursor, kPopMatrixGroupWord0,
                            kPopMatrixGroupWord1)) {
            note_append_failure(4U);
        }
    }
    scope = {};
}

// Table-0 command 2 has emitted its bone gSPMatrix by 0x800DCFC0. The bone
// index is the command's own signed byte at +9, which the trace showed to be
// unique within a model, so it is a stable sub-id under the root group.
extern "C" void tooie_rt64_push_player_bone(uint8_t* rdram,
                                            recomp_context* ctx) {
    if (rt64_disabled()) {
        return;
    }
    // (0.9.104: every tagged object's bones too, not only the player's; the root scope says
    // whether its model got an id.)
    if (g_root_scope_depth == 0U) {
        return;
    }

    const uint32_t depth = g_bone_scope_depth++;
    if (depth >= kBoneScopeCount) {
        return;
    }
    g_bone_scopes[depth] = false;

    const uint32_t root_depth = g_root_scope_depth - 1U;
    if (root_depth >= kRootScopeCount) {
        return;
    }

    RootScope& root_scope = g_root_scopes[root_depth];

    // Same path taken by the game's own `beq $a2, $zero, 0x800DCFC0`: with no
    // animation matrix list there is no bone matrix, so there is no group
    // either, and the matching pop must not run.
    if (!root_scope.pushed ||
        read_word(rdram, kAnimationMatrixList) == 0U) {
        return;
    }

    const int32_t bone = static_cast<int32_t>(MEM_B(9, ctx->r7));
    if (bone < 0 || bone >= static_cast<int32_t>(kPlayerTransformIdStride - 1U)) {
        return;
    }

    // func_800DCF48 keeps the graphics buffers in s0, and its bone pop runs
    // before s0 is restored, so the same register is valid at both sites.
    const uint32_t cursor = static_cast<uint32_t>(ctx->r16);
    g_bone_scopes[depth] = append_matrix_group(
        rdram, cursor, root_scope.transform_id + 1U + static_cast<uint32_t>(bone),
        kBoneGroupFlags);
    if (g_bone_scopes[depth]) {
        ++g_frame_bone_groups;
    }
    else {
        note_append_failure(5U);
    }
}

// 0x800DD014 follows Tooie's own conditional gSPPopMatrix. Only pop when the
// matching bone invocation emitted a group, so recursive nesting stays paired.
extern "C" void tooie_rt64_pop_player_bone(uint8_t* rdram,
                                           recomp_context* ctx) {
    if (rt64_disabled()) {
        return;
    }
    if (g_bone_scope_depth == 0U) {
        return;
    }

    const uint32_t depth = --g_bone_scope_depth;
    if (depth >= kBoneScopeCount) {
        return;
    }

    if (g_bone_scopes[depth]) {
        const uint32_t cursor = static_cast<uint32_t>(ctx->r16);
        if (!append_command(rdram, cursor, kPopMatrixGroupWord0,
                            kPopMatrixGroupWord1)) {
            note_append_failure(6U);
        }
    }
    g_bone_scopes[depth] = false;
}

// func_800BFD6C is Tooie's sky draw (`sky_draw`'s analogue: it sets near/far to
// 5..15000, fills the screen, loads its own projection via func_800E44FC, then
// draws up to three sky layers through the shared model renderer). Stage 1 runs
// on entry; stage 2 runs at `L_800BFEF8`, the single exit both the early-out
// and the normal path reach, so the flag can never be left set.
extern "C" void tooie_rt64_sky_scope(uint8_t* rdram, recomp_context* ctx,
                                     uint32_t stage) {
    (void)rdram;
    (void)ctx;
    if (rt64_disabled() || rt64_sky_off()) {
        return;
    }
    if (stage == 1U) {
        ++g_sky_draw_depth;
    }
    else {
        g_sky_draw_depth = 0;
    }
}

// The sky draw loop head carries the layer index in `$s2`, so record it there;
// the root-group hook reads it when the layer's model matrix is tagged. The
// loop's layers can be skipped (`model_bins[i] == 0`), so the index has to come
// from the game rather than from a count of layers seen.
extern "C" void tooie_rt64_sky_layer(uint8_t* rdram, recomp_context* ctx) {
    (void)rdram;
    if (rt64_disabled() || rt64_sky_off()) {
        return;
    }
    g_sky_layer = static_cast<uint32_t>(ctx->r18);

    // TEMPORARY diagnostic (Banjo-Tooie port). This hook sits at the sky draw
    // loop head, immediately before the test that skips a layer whose model bin
    // is null, so it can report both the layer index and whether that layer will
    // actually be drawn. A frame where every layer is skipped leaves the sky
    // draw's own black fill on screen, which is exactly the reported symptom.
    static const bool trace_sky = [] {
        const char* value = std::getenv("TOOIE_TRACE_SKY");
        return (value != nullptr) && (value[0] == '1');
    }();
    if (trace_sky) {
        const uint32_t bin = static_cast<uint32_t>(MEM_W(0x10U, ctx->r17));
        std::fprintf(stderr, "[sky-layer] layer=%u bin=0x%08X %s\n",
                     g_sky_layer, bin, (bin == 0U) ? "SKIPPED" : "drawn");
        std::fflush(stderr);
    }
}

// Tag a projection at the point the game is about to load it.
//
// The hook must run *before* the instruction that loads the display-list cursor.
// Both of Tooie's projection builders read the cursor, write the DA38 matrix
// command at that value, then store back `value + 8`; appending at the write
// itself would emit past the game's command, which the game then overwrites --
// the append reports success and nothing survives. Verified failure mode, not a
// theoretical one: see "Skybox flicker" in AGENTS.md.
//
// `cursor_address` is the guest address of the cursor word: `$s0` for
// func_800E44FC, the stack slot `0x34($sp)` for func_800E42F0.
// Video > Interpolation Test (0.9.48): 0 normal, 1 camera not blended (projections tagged
// G_EX_ID_IGNORE), 2 camera blended rotation-aware (decomposed), 3 only tagged objects (camera
// as normal; untagged pieces not blended, set in RT64). Found with the Rare and Nintendo logos,
// which flick up and down at 60 (25 Nov).
extern "C" void bt_set_interp_mode(int mode) { g_bt_interp_mode.store(mode); }

extern "C" void tooie_rt64_tag_projection(uint8_t* rdram, recomp_context* ctx,
                                          uint32_t kind,
                                          uint32_t cursor_address) {
    (void)ctx;
    if (rt64_disabled() || rt64_proj_off()) {
        return;
    }
    const int interpMode = g_bt_interp_mode.load(std::memory_order_relaxed);

    uint32_t transform_id = kOrthoProjectionId;
    uint32_t flags = kProjectionGroupFlags;
    if (kind == 0U) {
        if (g_sky_draw_depth != 0U) {
            transform_id = kSkyboxProjectionId;
            // Off by default: the stretch makes the dome cover the widened frame,
            // but it does so by zooming the sky 1.333x horizontally relative to
            // the world, which makes the sky slide when the camera turns. See
            // rt64_sky_stretch.
            if (rt64_sky_stretch()) {
                flags = kSkyProjectionStretchFlags;
            }
            // Also off by default; see rt64_sky_view_nointerp.
            if (rt64_sky_view_nointerp()) {
                flags = (flags & ~0x78U) | (kSkyProjectionGroupFlags & 0x78U);
            }
        }
        else {
            transform_id = kGameplayProjectionId;
        }
    }

    if (interpMode == 1) {
        transform_id = G_EX_ID_IGNORE;
    }
    else if (interpMode == 2) {
        flags |= (G_EX_INTERPOLATE_DECOMPOSE << 2);
    }
    if (append_matrix_group(rdram, cursor_address, transform_id, flags)) {
        ++g_frame_projections;
        if (g_frame_proj_count < kProjectionIdLogCount) {
            g_frame_proj_ids[g_frame_proj_count] = transform_id;
        }
        ++g_frame_proj_count;
    }
    else {
        // The site mask distinguishes the two builders; both append the same
        // shape, so a plain count could not tell which one refused.
        note_append_failure(kind == 0U ? 7U : 8U);
    }
}

// The original boot inflater places core1 in its final RDRAM range without an
// ordinary PI DMA the runtime can observe, so register the section explicitly
// once the boot loader has finished. The NUS-CIC-6105 IPL3 leaves two
// instruction words in RDRAM that Tooie's CIC thread checks before its first
// challenge; N64ModernRuntime starts after IPL3, so reproduce that state.
extern "C" void tooie_boot_register_core1(uint8_t* rdram,
                                          recomp_context* ctx) {
    (void)ctx;
    MEM_W(0, kCicBootWord1) = static_cast<int32_t>(kCicBootValue1);
    MEM_W(0, kCicBootWord2) = static_cast<int32_t>(kCicBootValue2);

    load_overlays(kCore1RomStart, kCore1Vram, kCore1Size);

    // TEMPORARY diagnostic: start the frame-pipeline heartbeat (see above).
    static std::atomic_bool watchdog_started{false};
    bool expected = false;
    if (watchdog_started.compare_exchange_strong(expected, true)) {
        g_watchdog_rdram = rdram;
        std::fprintf(stderr, "[watchdog] starting heartbeat\n");
        std::fflush(stderr);
        std::thread{watchdog_thread_func}.detach();
    }
}

// Tooie's generic decompressor (`func_80019EC0`, called from `func_80012214`
// at 0x800122BC with 0x1E5AEB0/0x800815C0 in its argument list) expands core2
// straight into its final RDRAM range. No PI DMA for that mapping reaches the
// runtime, so register the section once the decompression has returned —
// otherwise core2 function pointers resolved through `LOOKUP_FUNC` abort in
// `get_function`.
extern "C" void tooie_boot_register_core2(uint8_t* rdram,
                                         recomp_context* ctx) {
    (void)rdram;
    (void)ctx;

    load_overlays(kCore2RomStart, kCore2Vram, kCore2Size);
}

extern "C" void tooie_overlay_read_relocation_key(uint8_t* rdram,
                                                  recomp_context* ctx) {
    const uint32_t cartridge_address = static_cast<uint32_t>(ctx->r21);
    const uint32_t rom_offset =
        (cartridge_address & kCartridgeRomAddressMask) +
        kOverlayRomRelocationKeyTableOffset;
    const std::span<const uint8_t> rom = recomp::get_rom();

    if (rom_offset > rom.size() ||
        sizeof(uint32_t) > rom.size() - rom_offset) {
        std::fprintf(stderr,
            "[Tooie] Overlay relocation-key PIO exceeds ROM: offset=0x%08X "
            "ROM=0x%zX\n",
            rom_offset, rom.size());
        ctx->r21 = 0;
        return;
    }

    ctx->r21 =
        (static_cast<uint32_t>(rom[rom_offset + 0U]) << 24U) |
        (static_cast<uint32_t>(rom[rom_offset + 1U]) << 16U) |
        (static_cast<uint32_t>(rom[rom_offset + 2U]) << 8U) |
        static_cast<uint32_t>(rom[rom_offset + 3U]);
}

extern "C" void tooie_register_loaded_overlay(uint8_t* rdram,
                                              recomp_context* ctx) {
    const gpr overlay_address = ctx->r4;
    const uint32_t overlay_index =
        MEM_HU(kOverlayIndexOffset, overlay_address);
    const uint32_t code_base = get_overlay_code_base(rdram, overlay_address);

    static uint32_t register_trace_count = 0;
    if (should_trace(register_trace_count)) {
        std::fprintf(stderr,
            "[sys-reg] overlay_addr=0x%08X index=%u code_base=0x%08X\n",
            static_cast<uint32_t>(overlay_address), overlay_index, code_base);
        std::fflush(stderr);
    }

    if (code_base < kRdramStart || code_base >= kRdramEnd ||
        !tooie::load_overlay(overlay_index, code_base)) {
        std::fprintf(stderr,
            "[Tooie] Cannot load overlay %u at 0x%08X\n",
            overlay_index, code_base);
        std::abort();
    }
}

extern "C" void tooie_unregister_loaded_overlay(uint8_t* rdram,
                                                recomp_context* ctx) {
    (void)rdram;
    const gpr overlay_address = ctx->r4;
    const uint32_t overlay_index =
        MEM_HU(kOverlayIndexOffset, overlay_address);

    if (!tooie::unload_overlay(overlay_index)) {
        std::fprintf(stderr,
            "[Tooie] Cannot unload overlay %u at 0x%08X\n",
            overlay_index, static_cast<uint32_t>(overlay_address));
        std::abort();
    }
}

extern "C" void tooie_reregister_shifted_overlay(uint8_t* rdram,
                                                 recomp_context* ctx) {
    (void)rdram;
    const gpr overlay_address = ctx->r4;
    const uint32_t overlay_index =
        MEM_HU(kOverlayIndexOffset, overlay_address);
    // `ovl_shift(a0 = overlay, a1 = delta)` passes a **byte delta**, not a
    // destination address: it does `sra $t3, $a1, 2` to convert bytes to words
    // before adding the delta to each entry of the pointer table at 0x80082540.
    // `load_overlay_by_id` expects exactly that -- when the section is not at
    // its default address it computes `new_address = prev_address + ram_addr`
    // -- so the delta is forwarded unchanged.
    const uint32_t shift = MEM_W(0x18, ctx->r29);

    if (!tooie::load_overlay(overlay_index, shift)) {
        std::fprintf(stderr,
            "[Tooie] Cannot shift overlay %u by 0x%08X\n",
            overlay_index, shift);
        std::abort();
    }
}

extern "C" void tooie_trace_overlay_loader(uint8_t* rdram,
                                           recomp_context* ctx,
                                           uint32_t stage) {
    (void)rdram;
    (void)ctx;
    (void)stage;
}

// N64Recomp's built-in symbol list renames `boot___osDispatchThread` to this.
// Thread scheduling is owned by N64ModernRuntime, so the recompiled boot
// dispatcher is a no-op (matching other N64 recompilation ports).
extern "C" void __osDispatchThread_recomp(uint8_t* rdram, recomp_context* ctx) {
    (void)rdram;
    (void)ctx;
}

// `mfc0 $x, Count` (cop0 register 9) has no host register to read, so N64Recomp
// emits a call to cop0_count_read instead of a raw register access.
//
// ultramodern already models Count at the real 46.875 MHz rate
// (ultramodern/src/timer.cpp: counter_per_ms = 46'875, i.e. the VR4300's 93.75
// MHz clock divided by two) and exposes it as osGetCount(), which is also what
// the runtime's own osGetCount_recomp returns. Reusing it keeps `mfc0 Count`
// and `osGetCount()` on the same clock, so callers that mix the two see
// consistent deltas.
//
// Tooie's only Count reader is func_8001DDC0, which adds and subtracts two
// game-maintained offsets around the read. Those stay in the recompiled body;
// only the counter itself comes from the host.
extern "C" uint32_t osGetCount();
extern "C" gpr cop0_count_read(recomp_context* ctx) {
    (void)ctx;
    return static_cast<gpr>(static_cast<int32_t>(osGetCount()));
}

// --- Core libultra functions with built-in recompiler handling that
//     N64ModernRuntime does not provide. -------------------------------------
//
// Naming core1/core2's copies of these (which is what stops them recompiling
// verbatim and executing raw SI/PI/SP/AI/VI MMIO on the host) makes N64Recomp
// emit calls to `<name>_recomp`. The runtime defines most of them, but these
// are missing from this checkout. They are hardware or OS internals that
// cannot execute natively, so they are no-ops or return benign values.
// (The shipping Banjo-Tooie recompilation supplies the same handful it needs
// in its own recomp_api.cpp and relies on a newer runtime for the rest.)

#define TOOIE_NOOP_RECOMP(name) \
    extern "C" void name##_recomp(uint8_t*, recomp_context*) {}

#define TOOIE_ZERO_RECOMP(name) \
    extern "C" void name##_recomp(uint8_t*, recomp_context* ctx) { ctx->r2 = 0; }

#define TOOIE_MINUS1_RECOMP(name) \
    extern "C" void name##_recomp(uint8_t*, recomp_context* ctx) { \
        ctx->r2 = static_cast<gpr>(-1); \
    }

// Thread/exception internals: the runtime owns scheduling and exceptions.
TOOIE_NOOP_RECOMP(__osExceptionPreamble)
TOOIE_NOOP_RECOMP(__osException)
TOOIE_NOOP_RECOMP(__osDequeueThread)
TOOIE_NOOP_RECOMP(__osEnqueueAndYield)
TOOIE_NOOP_RECOMP(__osEnqueueThread)
TOOIE_NOOP_RECOMP(__osPopThread)
TOOIE_NOOP_RECOMP(__osCleanupThread)
TOOIE_NOOP_RECOMP(osMapTLBRdb)
TOOIE_NOOP_RECOMP(__osDevMgrMain)

// Device-busy probes and access queues.
TOOIE_ZERO_RECOMP(__osSiDeviceBusy)
TOOIE_ZERO_RECOMP(__osAiDeviceBusy)
TOOIE_ZERO_RECOMP(__osSpDeviceBusy)
TOOIE_ZERO_RECOMP(__osSiCreateAccessQueue)
TOOIE_ZERO_RECOMP(__osPiCreateAccessQueue)
TOOIE_NOOP_RECOMP(__osSiGetAccess)
TOOIE_NOOP_RECOMP(__osSiRelAccess)
TOOIE_ZERO_RECOMP(osPiGetCmdQueue)

// Raw DMA/IO entry points; games should reach hardware through the runtime.
//
// `__osSiRawStartDma` is the exception: it must not be a silent no-op. Tooie
// submits a PIF request block (0x8007D850) and then blocks in `osRecvMesg` on
// its SI queue (0x80079B78) waiting for the transfer-complete message. The
// runtime's SI message is only queued by `ultramodern::send_si_message()`, so
// returning 0 without sending it leaves the caller blocked forever -- observed
// as the game stalling inside gldbDll during section load with no frames
// rendered.
//
// Tooie is a CIC-NUS-6105 cartridge, so the PIF block may carry a challenge
// request in its status byte. Answer it with the same algorithm RT64's
// vendored mupen64plus-core uses (it encodes the 267 challenge/response pairs
// specific to Banjo-Tooie), then let the runtime deliver the completion.
extern "C" void __osSiRawStartDma_recomp(uint8_t* rdram, recomp_context* ctx) {
    (void)rdram;
    const gpr direction = ctx->r4;
    const gpr pif_ram = ctx->r5;

    if (direction == kOsWrite &&
        (MEM_BU(kPifStatusOffset, pif_ram) & kPifCicChallenge) != 0) {
        char challenge[kCicChallengeNibbles]{};
        char response[kCicChallengeNibbles]{};

        for (uint32_t i = 0; i < kCicChallengeBytes; ++i) {
            const uint8_t byte = MEM_BU(kCicChallengeOffset + i, pif_ram);
            challenge[i * 2U] = static_cast<char>((byte >> 4U) & 0x0FU);
            challenge[i * 2U + 1U] = static_cast<char>(byte & 0x0FU);
        }

        n64_cic_nus_6105(challenge, response,
                         static_cast<int>(kCicChallengeNibbles));

        MEM_B(0x2E, pif_ram) = 0;
        MEM_B(0x2F, pif_ram) = 0;
        for (uint32_t i = 0; i < kCicChallengeBytes; ++i) {
            MEM_B(kCicChallengeOffset + i, pif_ram) = static_cast<uint8_t>(
                (static_cast<uint8_t>(response[i * 2U]) << 4U) |
                static_cast<uint8_t>(response[i * 2U + 1U]));
        }

        MEM_B(kPifStatusOffset, pif_ram) =
            static_cast<uint8_t>(MEM_BU(kPifStatusOffset, pif_ram) &
                                 ~kPifCicChallenge);
    }

    ultramodern::send_si_message();
    ctx->r2 = 0;
}

TOOIE_ZERO_RECOMP(__osPiRawStartDma)
TOOIE_ZERO_RECOMP(__osEPiRawStartDma)
TOOIE_ZERO_RECOMP(__osSpRawStartDma)
TOOIE_ZERO_RECOMP(__osSiRawReadIo)
TOOIE_ZERO_RECOMP(__osSiRawWriteIo)
TOOIE_ZERO_RECOMP(__osEPiRawReadIo)
TOOIE_ZERO_RECOMP(__osEPiRawWriteIo)
TOOIE_ZERO_RECOMP(__osSpGetStatus)
TOOIE_NOOP_RECOMP(__osSpSetStatus)

// Interrupt-mask and timer state; owned by the runtime.
TOOIE_NOOP_RECOMP(__osResetGlobalIntMask)
TOOIE_NOOP_RECOMP(__osSetGlobalIntMask)
TOOIE_NOOP_RECOMP(__osTimerServicesInit)
TOOIE_NOOP_RECOMP(__osTimerInterrupt)
TOOIE_NOOP_RECOMP(__osSetTimerIntr)
TOOIE_NOOP_RECOMP(__osInsertTimer)
TOOIE_NOOP_RECOMP(__osSetCompare)

// CP0 / TLB.
TOOIE_ZERO_RECOMP(__osGetCause)
TOOIE_MINUS1_RECOMP(__osProbeTLB)

// VI internals; the runtime owns VI.
TOOIE_NOOP_RECOMP(__osViInit)
TOOIE_NOOP_RECOMP(__osViSwapContext)

// The ROM's `__osViGetCurrentContext` (0x800340A0) is three instructions --
// `lui $v0, 0x8004; jr $ra; lw $v0, 0x1540($v0)` -- i.e. `return __osViCurr;`.
// The runtime owns the VI hardware, but this is a guest global, so read it
// straight out of RDRAM rather than substituting a host value.
extern "C" void __osViGetCurrentContext_recomp(uint8_t* rdram, recomp_context* ctx) {
    ctx->r2 = MEM_W(0, kOsViCurrAddress);
}

TOOIE_ZERO_RECOMP(osViGetCurrentLine)

// Controller / Controller Pak. The runtime reimplements the high-level
// controller interface and the game's save type is EEPROM, so the low-level
// PIF and pak routines are inert.
TOOIE_NOOP_RECOMP(__osContGetInitData)
TOOIE_NOOP_RECOMP(__osPackRequestData)
TOOIE_NOOP_RECOMP(__osContAddressCrc)
TOOIE_NOOP_RECOMP(__osContDataCrc)
TOOIE_NOOP_RECOMP(__osContRamRead)
TOOIE_NOOP_RECOMP(__osContRamWrite)
TOOIE_NOOP_RECOMP(__osEepStatus)
TOOIE_NOOP_RECOMP(__osPfsSelectBank)
TOOIE_NOOP_RECOMP(__osPfsGetStatus)
TOOIE_NOOP_RECOMP(__osPfsRequestOneChannel)
TOOIE_NOOP_RECOMP(__osPfsGetOneChannelData)
TOOIE_NOOP_RECOMP(__osPfsRequestData)
TOOIE_NOOP_RECOMP(__osPfsGetInitData)
TOOIE_NOOP_RECOMP(__osPfsRWInode)
TOOIE_NOOP_RECOMP(__osRepairPackId)
TOOIE_NOOP_RECOMP(__osCheckPackId)
TOOIE_NOOP_RECOMP(__osGetId)
TOOIE_NOOP_RECOMP(__osCheckId)
TOOIE_NOOP_RECOMP(corrupted_init)
TOOIE_NOOP_RECOMP(corrupted)
// PFS_ERR_DEVICE: no Controller Pak present.
TOOIE_ZERO_RECOMP(osPfsInit)
TOOIE_ZERO_RECOMP(osPfsIsPlug)

// CP0 Status access, mirroring cop0_status_read/write.
extern "C" void __osGetSR_recomp(uint8_t*, recomp_context* ctx) {
    ctx->r2 = cop0_status_read(ctx);
}

extern "C" void __osSetSR_recomp(uint8_t*, recomp_context* ctx) {
    cop0_status_write(ctx, ctx->r4);
}

// 64-bit integer helpers. N64Recomp normally inlines these, but if a call is
// emitted it must be correct rather than a no-op.
extern "C" void __ll_rshift_recomp(uint8_t*, recomp_context* ctx) {
    const int64_t value = static_cast<int64_t>(
        (static_cast<uint64_t>(ctx->r5) << 32) | (uint32_t)ctx->r4);
    const int64_t shift = static_cast<int64_t>(
        (static_cast<uint64_t>(ctx->r7) << 32) | (uint32_t)ctx->r6);
    ctx->r2 = static_cast<gpr>(value >> (shift & 63));
}

extern "C" void __ll_rem_recomp(uint8_t*, recomp_context* ctx) {
    const int64_t lhs = static_cast<int64_t>(
        (static_cast<uint64_t>(ctx->r5) << 32) | (uint32_t)ctx->r4);
    const int64_t rhs = static_cast<int64_t>(
        (static_cast<uint64_t>(ctx->r7) << 32) | (uint32_t)ctx->r6);
    const int64_t result = (rhs == 0) ? 0 : (lhs % rhs);
    ctx->r2 = static_cast<gpr>(static_cast<uint64_t>(result));
    ctx->r3 = static_cast<gpr>(static_cast<uint64_t>(result) >> 32);
}

extern "C" void __ll_mod_recomp(uint8_t*, recomp_context* ctx) {
    __ll_rem_recomp(nullptr, ctx);
}

extern "C" void __ull_divremi_recomp(uint8_t*, recomp_context* ctx) {
    // Not emitted by any observed call path; leave a benign zero result.
    ctx->r2 = 0;
    ctx->r3 = 0;
}

extern "C" void recomp_syscall_handler(uint8_t* rdram, recomp_context* ctx,
                                       int32_t instruction_vram) {
    const uint32_t instruction = MEM_W(instruction_vram, 0);

    // First entry: the thunk still holds the raw `syscall`. Restore the
    // exception path's `$t0` (the faulting thunk address) and let the game's own
    // handler load and relocate the overlay. It rewrites the thunk into
    // `j overlay+0x10` and tail-jumps; the 0x80081F5C hook feeds that rewritten
    // instruction back here.
    if ((instruction & kSyscallInstructionMask) == kSyscallInstruction) {
        static uint32_t first_trace_count = 0;
        if (should_trace(first_trace_count)) {
            std::fprintf(stderr,
                "[sys-first] thunk=0x%08X code=%u a0=0x%08X a1=0x%08X "
                "a2=0x%08X a3=0x%08X sp=0x%08X\n",
                static_cast<uint32_t>(instruction_vram),
                (instruction >> 6) & 0xFFFFFU, static_cast<uint32_t>(ctx->r4),
                static_cast<uint32_t>(ctx->r5), static_cast<uint32_t>(ctx->r6),
                static_cast<uint32_t>(ctx->r7), static_cast<uint32_t>(ctx->r29));
            std::fflush(stderr);
        }
        ctx->r8 = static_cast<gpr>(instruction_vram);
        syscall_handler(rdram, ctx);
        return;
    }

    if ((instruction & kJumpInstructionMask) != kJumpInstruction) {
        std::fprintf(stderr,
            "[Tooie] Overlay entry 0x%08X has unsupported instruction "
            "0x%08X\n",
            static_cast<uint32_t>(instruction_vram), instruction);
        std::abort();
    }

    const uint32_t trampoline_address =
        ((static_cast<uint32_t>(instruction_vram) + 4U) & 0xF0000000U) |
        ((instruction & kJumpTargetMask) << 2U);
    if (trampoline_address < kRdramStart + kOverlayTrampolineOffset ||
        trampoline_address >= kRdramEnd) {
        std::fprintf(stderr,
            "[Tooie] Overlay entry 0x%08X jumps outside RDRAM: 0x%08X\n",
            static_cast<uint32_t>(instruction_vram), trampoline_address);
        std::abort();
    }

    // MIPS KSEG0 pointers are sign-extended in 64-bit GPRs. Preserve that
    // representation before using the MEM_* macros; a zero-extended 0x80xxxxxx
    // address would index 4 GiB beyond the host RDRAM allocation.
    const gpr overlay_address = static_cast<gpr>(static_cast<int32_t>(
        trampoline_address - kOverlayTrampolineOffset));
    const uint32_t entrypoint_count =
        MEM_HU(kOverlayEntrypointCountOffset, overlay_address);
    const uint32_t syscall_entry_offset =
        MEM_HU(6, static_cast<gpr>(instruction_vram));
    const bool auto_unload =
        (MEM_HU(4, static_cast<gpr>(instruction_vram)) &
            kOverlayAutoUnloadInstructionBit) != 0;

    if ((syscall_entry_offset & 3U) != 0U ||
        syscall_entry_offset >= entrypoint_count * sizeof(uint32_t)) {
        std::fprintf(stderr,
            "[Tooie] Invalid overlay entry offset 0x%X (count %u, table "
            "0x%08X)\n",
            syscall_entry_offset, entrypoint_count,
            static_cast<uint32_t>(instruction_vram));
        std::abort();
    }

    const gpr entrypoint_table =
        overlay_address + kOverlayEntrypointTableOffset;
    const uint32_t target_address =
        MEM_W(syscall_entry_offset, entrypoint_table);

    static uint32_t dispatch_trace_count = 0;
    if (should_trace(dispatch_trace_count)) {
        std::fprintf(stderr,
            "[sys-disp] thunk=0x%08X overlay=0x%08X entry_off=0x%X target=0x%08X "
            "count=%u a0=0x%08X sp=0x%08X\n",
            static_cast<uint32_t>(instruction_vram),
            static_cast<uint32_t>(overlay_address), syscall_entry_offset,
            target_address, entrypoint_count, static_cast<uint32_t>(ctx->r4),
            static_cast<uint32_t>(ctx->r29));
        std::fflush(stderr);
    }

    // TEMPORARY diagnostic: an entrypoint entered with a KSEG1 (`0xA0000000`-
    // `0xBFFFFFFF`) argument. N64ModernRuntime's MEM_* macros map KSEG0 only, so
    // such a pointer faults when the callee dereferences it.
    {
        const uint32_t a0 = static_cast<uint32_t>(ctx->r4);
        if (a0 >= 0xA0000000U && a0 < 0xC0000000U) {
            std::fprintf(stderr,
                "[kseg1-arg] thunk=0x%08X target=0x%08X entry_off=0x%X "
                "a0=0x%08X a1=0x%08X a2=0x%08X a3=0x%08X sp=0x%08X\n",
                static_cast<uint32_t>(instruction_vram), target_address,
                syscall_entry_offset, a0, static_cast<uint32_t>(ctx->r5),
                static_cast<uint32_t>(ctx->r6), static_cast<uint32_t>(ctx->r7),
                static_cast<uint32_t>(ctx->r29));
            std::fflush(stderr);
        }
    }

    ctx->r8 = syscall_entry_offset;
    if (!auto_unload) {
        ctx->r9 = entrypoint_table;
        ctx->r10 = entrypoint_table + syscall_entry_offset;
        ctx->r11 = static_cast<gpr>(static_cast<int32_t>(target_address));
        MEM_H(kOverlayRuntimeStateOffset, overlay_address) = 0;
    }

    LOOKUP_FUNC(target_address)(rdram, ctx);

    if (auto_unload) {
        const gpr return_v0 = ctx->r2;
        const gpr return_v1 = ctx->r3;
        const uint64_t return_f0 = ctx->f0.u64;
        const uint64_t return_f2 = ctx->f2.u64;
        const gpr return_ra = ctx->r31;

        ctx->r4 = overlay_address;
        ctx->r5 = 1;
        ovl_unload(rdram, ctx);

        ctx->r2 = return_v0;
        ctx->r3 = return_v1;
        ctx->f0.u64 = return_f0;
        ctx->f2.u64 = return_f2;
        ctx->r31 = return_ra;
    }
}
