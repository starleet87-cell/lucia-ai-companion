// ScriptHook VI PS5: the game's native handlers behind the engine's NativeBackend.
//
// natives_ps5.inc (tools/ps5_natives/gen_natives_ps5.js) lists every named native as
// {EngineHash(name) low 32 bits, PS5 handler RVA hint, handler id}, exported as shvi_ps5_native_rows. A
// plugin call arrives as EngineHash(name). This backend finds the row and calls the handler the LOADER
// bound for it (game_base + shvi_ps5_native_off[row]) with the VM's 24-byte context {args*, ret*, argc, retc}.
//
// Bound by id, not by address. The handler id is what identifies a native across builds; the RVA in the
// table is only a hint for the build it was generated from. Game code is execute-only for us, so the
// LOADER does the binding over kernel reads: it first checks the hint (does the handler there embed the
// row's id? shvi_vi_handler_id's two steps), and for every row whose hint misses it sweeps .text once for
// the id (shvi_vi_sweep). It writes the handler's text offset into shvi_ps5_native_off and SHVI_NATIVE_BOUND
// / _REFUSED into shvi_ps5_native_state before it activates the hooks. Fail closed, like the Windows binder
// (src/core/native_table.h): a row the loader did not mark bound is never called; Exists() says false and
// Call() returns zeros.
//
// Handlers must run on a game script thread (they read the engine's per-thread state and take the native
// lock). The runtime opens the gate (SetCallable) only while the frame runs on the tick thread. Outside
// it, Call() returns zeros and logs once.
#pragma once
#include "engine/host.h"
#include "native_call.h"

#include <cstddef>
#include <cstdint>

extern "C" {
extern const shvi_ps5_native_row shvi_ps5_native_rows[];  // sorted by hash
extern const std::uint32_t shvi_ps5_native_count;
extern std::uint8_t shvi_ps5_native_state[];               // per row, written by the loader
extern std::uint32_t shvi_ps5_native_off[];                // per row: bound handler's text offset (loader)
}

namespace shvi::ps5 {

class GameNatives final : public engine::NativeBackend {
public:
    static constexpr std::uint32_t kMaxArgs = 32;  // VM cells; the widest generated wrapper pushes fewer

    using BaseFn = std::uintptr_t (*)();  // the game's load address, 0 until the loader published it
    using LogFn = void (*)(const char*);
    GameNatives(BaseFn gameBase, LogFn log) : base_(gameBase), log_(log) {}

    void Begin(std::uint64_t hash) override;
    void Push(std::uint64_t value) override;
    std::uint64_t* Call() override;
    bool Exists(std::uint64_t hash) override;

    // Opens the gate for the current frame (true only on the tick thread, while the frame runs).
    void SetCallable(bool on) { callable_ = on; }
    bool Callable() const { return callable_; }
    std::uint64_t Calls() const { return calls_; }

    // Row index for an EngineHash, or -1. Public for tests.
    static int Find(std::uint64_t hash);

    // Test seam: call this function for every bound row instead of game_base + RVA.
    void SetHandlerForTest(void (*fn)(void*)) { testFn_ = fn; }

private:
    std::uintptr_t Resolve(int row) const;  // handler address when the loader bound it, else 0

    BaseFn base_;
    LogFn log_;
    bool callable_ = false;
    int cur_ = -1;
    std::uint32_t argc_ = 0;
    std::uint64_t args_[kMaxArgs] = {};
    std::uint64_t ret_[4] = {};
    std::uint64_t calls_ = 0;
    bool warnedGate_ = false, warnedArgs_ = false;
    void (*testFn_)(void*) = nullptr;
};

}  // namespace shvi::ps5
