// The PS5 async-spawn backend. See script_ps5.h.
#include "script_ps5.h"

#include "game_profile.h"

#include <shvi/shvi.h>

#include <cstdio>

// The shared control page (runtime.cpp) and the script thread the tick is riding (hooks.cpp).
extern "C" shvi_ps5_control_page* shvi_ps5_runtime_ctrl;
extern "C" std::uint64_t shvi_ps5_tick_thread;

namespace shvi::ps5 {
namespace {

// The current thread's TLS block base (its self-pointer). On PS5 fs:0 holds it; the engine's per-thread
// fields sit at negative offsets from it (task_port_rvas.md). Valid on any libc/libkernel-created thread,
// which every game thread is.
#if defined(SHVI_PLATFORM_PS5)
inline std::uintptr_t ThreadPointer() {
    std::uintptr_t tp;
    __asm__ volatile("movq %%fs:0, %0" : "=r"(tp));
    return tp;
}
#else
inline std::uintptr_t ThreadPointer() { return 0; }  // host build: the pin path is never reached
#endif

// script_call(thread, fnRef*, argc, args*, ret*, retc) -> int64 (SysV, all six args in registers).
using ScriptCallFn = std::int64_t (*)(void*, void*, std::uint32_t, const std::uint64_t*, std::uint64_t*,
                                      std::uint32_t);
using HeapEnterFn = void (*)(std::uint32_t*, std::uint32_t);  // (saved[2], index)
using HeapLeaveFn = void (*)(std::uint32_t*);                 // (saved[2])
using PinFn = void (*)(std::uint32_t*, std::uint64_t);        // (holder[4], object)
using UnpinFn = void (*)(std::uint32_t*);                     // (holder[4])

// script_call's function reference: {u32 code offset, pad, program*} (script_call reads [rsi] and [rsi+8]).
struct ScriptFnRef {
    std::uint32_t offset;
    std::uint32_t pad;
    std::uint64_t program;
};

}  // namespace

void GameScripts::RecordProgram(std::uint64_t program) {
    if (!program) return;
    // The program's name hash is at +0x10 (ProgramView, same on PS5). Game-thread deref; the patcher only
    // ever hands a valid program.
    std::uint32_t hash = *reinterpret_cast<const volatile std::uint32_t*>(
        static_cast<std::uintptr_t>(program + 0x10));
    if (!hash) return;
    std::lock_guard lock(progMu_);
    for (std::uint32_t i = 0; i < programCount_; ++i) {
        if (programs_[i].hash == hash) {
            programs_[i].ptr = program;  // a relink replaces the pointer
            return;
        }
    }
    if (programCount_ < kMaxPrograms) {
        programs_[programCount_++] = {hash, program};
        if (log_ && programCount_ <= 8) {
            char line[96];
            std::snprintf(line, sizeof line, "scripts: recorded program 0x%08X (%u total)", hash, programCount_);
            log_(line);
        }
    }
}

std::uint32_t GameScripts::RecordAllPrograms() {
    shvi_ps5_control_page* ctrl = shvi_ps5_runtime_ctrl;
    if (!ctrl || !ctrl->profile.script_store) return 0;
    std::uintptr_t store = static_cast<std::uintptr_t>(ctrl->profile.script_store);
    auto rd32 = [](std::uintptr_t a) { return *reinterpret_cast<const volatile std::uint32_t*>(a); };
    auto rdptr = [](std::uintptr_t a) {
        return static_cast<std::uintptr_t>(*reinterpret_cast<const volatile std::uint64_t*>(a));
    };
    std::uint32_t count = rd32(store + SHVI_PS5_STORE_COUNT_OFF);
    std::uintptr_t slots = rdptr(store + SHVI_PS5_STORE_SLOTS_OFF);
    std::uint32_t stride = rd32(store + SHVI_PS5_STORE_STRIDE_OFF);
    std::uintptr_t bitmap = rdptr(store + SHVI_PS5_STORE_BITMAP_OFF);
    if (!slots || !bitmap || !stride || count > 1u << 20) return 0;

    std::uint32_t before = ProgramCount();
    for (std::uint32_t idx = 0; idx < count; ++idx) {
        if (idx == 0x3FFFFFu) continue;
        std::uint8_t byte = *reinterpret_cast<const volatile std::uint8_t*>(bitmap + (idx >> 3));
        if (!(byte & (1u << (idx & 7)))) continue;  // slot not occupied
        std::uintptr_t program = rdptr(slots + static_cast<std::uintptr_t>(stride) * idx);
        if (!program) continue;
        // A valid script program carries resource version 111 at +0x18; this also skips a slot mid-realloc.
        if (*reinterpret_cast<const volatile std::uint16_t*>(program + 0x18) != SHVI_PS5_PROGRAM_VERSION)
            continue;
        RecordProgram(program);
    }
    std::uint32_t added = ProgramCount() - before;
    if (log_) {
        char line[96];
        std::snprintf(line, sizeof line, "scripts: scanned ScriptStore (%u slots), %u programs now known",
                      count, ProgramCount());
        log_(line);
    }
    return added;
}

std::uint64_t GameScripts::ProgramFor(std::uint32_t hash) const {
    std::lock_guard lock(progMu_);
    for (std::uint32_t i = 0; i < programCount_; ++i)
        if (programs_[i].hash == hash) return programs_[i].ptr;
    return 0;
}

std::uint32_t GameScripts::ProgramCount() const {
    std::lock_guard lock(progMu_);
    return programCount_;
}

int GameScripts::CallFunction(std::uint32_t programHash, std::uint32_t codeOffset, const std::uint64_t* args,
                              std::uint32_t argc, std::uint64_t* ret, std::uint32_t retc) {
    shvi_ps5_control_page* ctrl = shvi_ps5_runtime_ctrl;
    if (!ctrl) return SHVI_E_UNSUPPORTED;
    const shvi_ps5_game_profile& p = ctrl->profile;
    if (!p.script_call || !p.script_heap_enter || !p.script_heap_leave) return SHVI_E_UNSUPPORTED;

    void* thread = reinterpret_cast<void*>(static_cast<std::uintptr_t>(shvi_ps5_tick_thread));
    if (!thread) return SHVI_E_NOT_READY;  // not inside a ticked script_call
    std::uint64_t prog = ProgramFor(programHash);
    if (!prog) {
        // The program may have linked before injection (the link detour missed it). Scan the whole store
        // once and retry; we are on a game thread, so the walk is safe.
        RecordAllPrograms();
        prog = ProgramFor(programHash);
    }
    if (!prog) {
        static int warned = 0;
        if (log_ && warned++ < 4) {
            char line[96];
            std::snprintf(line, sizeof line, "scripts: program 0x%08X not in the ScriptStore; call refused",
                          programHash);
            log_(line);
        }
        return SHVI_E_NOT_READY;
    }
    if (argc > 64) return SHVI_E_INVALID_ARG;

    ScriptFnRef fnRef{codeOffset, 0, prog};
    std::uint32_t saved[4] = {};  // the enter/leave save buffer (PS5 uses 8 bytes; 16 is ample)
    auto enter = reinterpret_cast<HeapEnterFn>(static_cast<std::uintptr_t>(p.script_heap_enter));
    auto leave = reinterpret_cast<HeapLeaveFn>(static_cast<std::uintptr_t>(p.script_heap_leave));
    auto call = reinterpret_cast<ScriptCallFn>(static_cast<std::uintptr_t>(p.script_call));

    enter(saved, SHVI_PS5_SPAWN_HEAP);
    // The VM runs only while the thread's state byte is 1 (running); after the game's own call it is 2
    // (returned), and a call made then does nothing and hands the arguments straight back.
    *reinterpret_cast<volatile std::uint8_t*>(static_cast<std::uintptr_t>(shvi_ps5_tick_thread) +
                                              SHVI_PS5_THREAD_STATE_OFF) = 1;
    call(thread, &fnRef, argc, args, ret, retc);
    leave(saved);
    return SHVI_OK;
}

int GameScripts::PinObject(std::uint64_t object, std::uint64_t* pin) {
    shvi_ps5_control_page* ctrl = shvi_ps5_runtime_ctrl;
    if (!ctrl) return SHVI_E_UNSUPPORTED;
    const shvi_ps5_game_profile& p = ctrl->profile;
    if (!p.script_pin || !p.script_unpin || !p.tls_cur_thread) return SHVI_E_UNSUPPORTED;

    std::uint64_t thread = shvi_ps5_tick_thread;
    if (!thread) return SHVI_E_NOT_READY;
    std::uint64_t instance = *reinterpret_cast<const volatile std::uint64_t*>(
        static_cast<std::uintptr_t>(thread + SHVI_PS5_SCRIPT_INSTANCE_OFF));
    if (!instance) return SHVI_E_NOT_READY;

    std::lock_guard lock(pinMu_);
    std::uint32_t slot = 0;
    while (slot < kMaxPins && pins_[slot].used) ++slot;
    if (slot == kMaxPins) return SHVI_E_INVALID_ARG;
    Holder& h = pins_[slot];
    h = {};

    // The pin helper reads the current script thread from TLS (fs:0 + p.tls_cur_thread, -0x180). After the
    // ticked script_call returned it restored that field, so set it to our captured thread across the call
    // and restore it after, so the helper registers the handle with the right instance.
    auto** tls = reinterpret_cast<void**>(ThreadPointer() + p.tls_cur_thread);
    void* prev = *tls;
    *tls = reinterpret_cast<void*>(static_cast<std::uintptr_t>(thread));
    reinterpret_cast<PinFn>(static_cast<std::uintptr_t>(p.script_pin))(h.w, object);
    *tls = prev;

    // A valid strong handle is `0x80000000 | heap<<28 | slot<<4 | table`, table 2. Anything else is a miss.
    if (!h.w[0] || (h.w[0] & 0xF) != 2) {
        if (h.w[0]) reinterpret_cast<UnpinFn>(static_cast<std::uintptr_t>(p.script_unpin))(h.w);
        return SHVI_E_INVALID_ARG;
    }
    h.used = true;
    *pin = slot + 1;
    return SHVI_OK;
}

int GameScripts::UnpinObject(std::uint64_t pin) {
    shvi_ps5_control_page* ctrl = shvi_ps5_runtime_ctrl;
    if (!ctrl) return SHVI_E_UNSUPPORTED;
    const shvi_ps5_game_profile& p = ctrl->profile;
    if (!p.script_unpin || !p.tls_cur_thread) return SHVI_E_UNSUPPORTED;
    if (pin == 0 || pin > kMaxPins) return SHVI_E_INVALID_ARG;

    std::lock_guard lock(pinMu_);
    std::uint32_t slot = static_cast<std::uint32_t>(pin - 1);
    if (!pins_[slot].used) return SHVI_E_INVALID_ARG;
    auto** tls = reinterpret_cast<void**>(ThreadPointer() + p.tls_cur_thread);
    void* prev = *tls;
    if (shvi_ps5_tick_thread) *tls = reinterpret_cast<void*>(static_cast<std::uintptr_t>(shvi_ps5_tick_thread));
    reinterpret_cast<UnpinFn>(static_cast<std::uintptr_t>(p.script_unpin))(pins_[slot].w);
    *tls = prev;
    pins_[slot] = {};
    return SHVI_OK;
}

}  // namespace shvi::ps5
