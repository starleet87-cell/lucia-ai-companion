// The PS5 native backend. See natives_ps5.h.
#include "natives_ps5.h"

#include "game_profile.h"

#include <shvi/shvi.h>

// The table and its verdicts are exported (shvi_ps5_*): the loader reads the rows and writes the bound
// handler offsets (off), then the verdicts (state). Resolve() needs both.
extern "C" {
const shvi_ps5_native_row shvi_ps5_native_rows[] = {
#include "natives_ps5.inc"
};
const std::uint32_t shvi_ps5_native_count = sizeof(shvi_ps5_native_rows) / sizeof(shvi_ps5_native_rows[0]);
std::uint8_t shvi_ps5_native_state[sizeof(shvi_ps5_native_rows) / sizeof(shvi_ps5_native_rows[0])] = {};
std::uint32_t shvi_ps5_native_off[sizeof(shvi_ps5_native_rows) / sizeof(shvi_ps5_native_rows[0])] = {};
}

namespace shvi::ps5 {
namespace {

// The VM's native context (src/core/native_context.h ViNativeContext): {args*, ret*, argc, retc}.
struct ViContext {
    std::uint64_t* args;
    std::uint64_t* ret;
    std::uint32_t argc;
    std::uint32_t retc;
};
static_assert(sizeof(ViContext) == 0x18);

}  // namespace

int GameNatives::Find(std::uint64_t hash) {
    if ((hash & 0xFFFFFFFF00000000ull) != SHVI_ENGINE_HASH_TAG) return -1;
    const std::uint32_t h = static_cast<std::uint32_t>(hash);
    std::uint32_t lo = 0, hi = shvi_ps5_native_count;
    while (lo < hi) {
        std::uint32_t mid = lo + (hi - lo) / 2;
        if (shvi_ps5_native_rows[mid].hash < h) lo = mid + 1;
        else hi = mid;
    }
    return lo < shvi_ps5_native_count && shvi_ps5_native_rows[lo].hash == h ? static_cast<int>(lo) : -1;
}

std::uintptr_t GameNatives::Resolve(int row) const {
    if (row < 0 || shvi_ps5_native_state[row] != SHVI_NATIVE_BOUND) return 0;
    if (testFn_) return reinterpret_cast<std::uintptr_t>(testFn_);
    const std::uint32_t off = shvi_ps5_native_off[row];  // what the loader bound (hint or sweep), never the table
    std::uintptr_t base = base_ ? base_() : 0;
    if (!base || !off) return 0;
    return base + off;
}

void GameNatives::Begin(std::uint64_t hash) {
    cur_ = Find(hash);
    argc_ = 0;
    ret_[0] = ret_[1] = ret_[2] = ret_[3] = 0;
}

void GameNatives::Push(std::uint64_t value) {
    if (argc_ < kMaxArgs) {
        args_[argc_++] = value;
    } else if (!warnedArgs_ && log_) {
        warnedArgs_ = true;
        log_("natives: more than 32 argument cells pushed; extra cells dropped");
    }
}

std::uint64_t* GameNatives::Call() {
    std::uintptr_t fn = Resolve(cur_);
    if (!fn) return ret_;
    if (!callable_) {
        if (!warnedGate_ && log_) {
            warnedGate_ = true;
            log_("natives: a native was called outside the game-thread tick; it returned zeros");
        }
        return ret_;
    }
    ViContext c{args_, ret_, argc_, 3};  // retc 3, as the Windows invoker (enough for a vector)
    reinterpret_cast<void (*)(ViContext*)>(fn)(&c);
    ++calls_;
    return ret_;
}

bool GameNatives::Exists(std::uint64_t hash) {
    return Resolve(Find(hash)) != 0;
}

}  // namespace shvi::ps5
