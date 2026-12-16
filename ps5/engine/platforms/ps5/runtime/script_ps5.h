// ScriptHook VI PS5: the async "script function" / object-pin ABI (spawn support) behind the engine's
// ScriptBackend. It calls the game's own script-VM wrappers (ped/object/vehicle creation, which return a
// Task) and pins the returned Task so the script runtime does not reclaim it.
//
// Everything runs on a genuine game script thread -- the frame ticks from a script_call entry detour, and
// the thunk captures that script_call's thread (shvi_ps5_tick_thread). Addresses come from the control
// page's profile (game_profile.h), resolved by the loader. This mirrors the Windows gta6_profile.cpp path
// (CallScriptFunction / PinScriptObject / UnpinScriptObject), minus SEH (PS5 has none): every address is
// null-checked, but a bad game pointer faults, as elsewhere in the runtime.
//
// Program lookup: the game patcher is detoured (loader) so shvi_ps5_record_program notes each linked
// program's name hash -> pointer; CallFunction finds the wrapper's program (0x48391B87) there.
#pragma once
#include "engine/host.h"

#include <cstdint>
#include <mutex>

namespace shvi::ps5 {

class GameScripts final : public engine::ScriptBackend {
public:
    using LogFn = void (*)(const char*);
    explicit GameScripts(LogFn log) : log_(log) {}

    int CallFunction(std::uint32_t programHash, std::uint32_t codeOffset, const std::uint64_t* args,
                     std::uint32_t argc, std::uint64_t* ret, std::uint32_t retc) override;
    int PinObject(std::uint64_t object, std::uint64_t* pin) override;
    int UnpinObject(std::uint64_t pin) override;

    // Called (via the extern "C" shvi_ps5_record_program) from the loader-installed link detour, on a game
    // thread, for every program the patcher finishes. Records the program's name hash -> pointer.
    void RecordProgram(std::uint64_t program);

    // Walk the whole ScriptStore and record every loaded program. The link detour only catches programs
    // that (re)link after injection; this picks up the ones that linked earlier (e.g. the "native" module
    // that holds the spawn wrappers). Must run on a game thread. Returns the number of programs recorded.
    std::uint32_t RecordAllPrograms();

    std::uint64_t ProgramFor(std::uint32_t hash) const;  // 0 if not recorded
    std::uint32_t ProgramCount() const;

private:
    static constexpr std::uint32_t kMaxPrograms = 512;
    static constexpr std::uint32_t kMaxPins = 128;

    struct Program { std::uint32_t hash; std::uint64_t ptr; };
    struct Holder { std::uint32_t w[4]; bool used; };

    LogFn log_;
    mutable std::mutex progMu_;
    Program programs_[kMaxPrograms] = {};
    std::uint32_t programCount_ = 0;

    std::mutex pinMu_;
    Holder pins_[kMaxPins] = {};
};

}  // namespace shvi::ps5
