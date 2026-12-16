// ScriptHook VI PS5 runtime (see runtime.h). Builds for PS5 (prospero-clang) and, for tests, for the
// desktop: the PS5-only parts are behind SHVI_PLATFORM_PS5.
#include "runtime.h"

#include "draw.h"
#include "engine/host.h"
#include "flip.h"
#include "game_profile.h"
#include "native_call.h"
#include "natives_ps5.h"
#include "script_ps5.h"
#include "gpu_overlay.h"
#include "pad_map.h"

#include <atomic>
#include <cstdio>
#include <memory>
#include <mutex>
#include <string>

#if defined(SHVI_PLATFORM_PS5)
#  include <ps5/klog.h>
#  include <sys/stat.h>
#endif

// The shared control page. The loader allocates it in the game. It fills the resolved profile and the
// hook-saved originals. It writes the page's game address into this pointer before it calls runtime_start.
// The thunks (hooks.cpp) and the Scaleform backend read the profile from here. The pointer is null in the
// dry run and on any path with no loader. So every consumer null-checks it and stays inert. Exported
// (shvi_ps5_*).
extern "C" shvi_ps5_control_page* shvi_ps5_runtime_ctrl = nullptr;

// The control-action ids the menu blocks each frame while it owns input (DISABLE_CONTROL_ACTION). The pad
// hook already masks the raw pad buttons (PadClaim -> runtime_pad). This also suppresses actions the game
// reads through the control manager (aim, attack, mapped menu nav). The id list is build-specific.
// Resolve it against the PS5 build. Set it with shvi_ps5_runtime_set_block_controls. The list is empty by
// default, so the path is inert until then.
namespace {
const std::int32_t* g_blockIds = nullptr;
int g_blockCount = 0;

// The default control-action ids the menu blocks each frame while it owns input. These are the RAGE
// control-manager indices for the overlapping actions. They cover the frontend nav/accept/cancel the menu
// drives. They also cover aim/attack, so the player does not shoot or aim while navigating. The values are
// the long-stable GTA control enum (GTA V / RDR2 / GTA Online). GTA VI is expected to inherit it for these
// core actions. CONFIRM the numbering against the PS5 build before you trust it on console. A wrong id
// disables the wrong action. That is harmless and reversible in story mode, but visible. The pad hook
// already masks the raw pad buttons (SHVI_PAD_MENU_MASK). This is the control-manager backup. A mod can
// override the set with shvi_ps5_runtime_set_block_controls.
const std::int32_t kDefaultBlockControls[] = {
    24,   // INPUT_ATTACK
    25,   // INPUT_AIM
    140,  // INPUT_MELEE_ATTACK_LIGHT (so a Square/press doesn't swing)
    188,  // INPUT_FRONTEND_UP
    189,  // INPUT_FRONTEND_DOWN
    190,  // INPUT_FRONTEND_LEFT
    191,  // INPUT_FRONTEND_RIGHT
    201,  // INPUT_FRONTEND_ACCEPT
    202,  // INPUT_FRONTEND_CANCEL
    203,  // INPUT_FRONTEND_X
    204,  // INPUT_FRONTEND_Y
};
}  // namespace
extern "C" void shvi_ps5_runtime_set_block_controls(const std::int32_t* ids, int n) {
    g_blockIds = (ids && n > 0) ? ids : nullptr;
    g_blockCount = g_blockIds ? n : 0;
}

// The one mod linked into this image (shvi.h entry points, built with the mod's sources).
extern "C" int shvi_plugin_load(const shvi_api* api);
#if defined(_MSC_VER)  // host tests built with MSVC: no weak symbols, use a linker alias
extern "C" void shvi_plugin_unload(void);
extern "C" void shvi_ps5_no_unload(void) {}
#  pragma comment(linker, "/alternatename:shvi_plugin_unload=shvi_ps5_no_unload")
#  define SHVI_HAS_UNLOAD() (&shvi_plugin_unload != &shvi_ps5_no_unload)
#else
extern "C" __attribute__((weak)) void shvi_plugin_unload(void);
#  define SHVI_HAS_UNLOAD() (&shvi_plugin_unload != nullptr)
#endif

namespace {

using shvi::engine::Host;
using shvi::engine::HostConfig;

char g_owner;  // the image has one module: everything the mod registers belongs to it
std::unique_ptr<Host> g_host;
std::FILE* g_logFile = nullptr;
bool g_stdout = false;
std::mutex g_logMutex;
std::uint32_t g_pad = 0;
std::uint64_t g_lastFrameId = ~0ull;

// Frame decoupling (PS5): the tick hook fires on the game's hot PLAYER_PED_ID thread, mid-native-dispatch.
// The engine frame runs the stack-switching script scheduler. Running it there destabilizes the game
// (proven on hardware). So the tick only PUBLISHES the current frame id here. A dedicated runtime thread
// picks up each new id and runs the engine frame off the hot path. The loader creates this thread in the
// game (see shvi_ps5_runtime_thread). The tick thread writes g_frameRequest. The runtime thread reads it.
// Only the runtime thread touches g_frameDone (the single pump caller).
std::atomic<std::uint64_t> g_frameRequest{0};
std::uint64_t g_frameDone = 0;
std::atomic<bool> g_runtimeThreadRun{false};

shvi::ps5::PadClaim g_claim;                // UI_DISABLE_MENU_CONTROLS -> the pad hook
void LogLine(const char* line);
std::uintptr_t GameBase() {
    shvi_ps5_control_page* ctrl = shvi_ps5_runtime_ctrl;
    return ctrl ? static_cast<std::uintptr_t>(ctrl->game_base) : 0;
}
// The game's native handlers (natives_ps5.h). The loader verifies each one before it activates the hooks.
shvi::ps5::GameNatives g_gameNatives(&GameBase, &LogLine);
shvi::ps5::DrawNatives g_natives(g_gameNatives);  // the menu goes to the shared draw::List()
// The async-spawn backend (script_ps5.h): the game's ped/object/vehicle wrappers + Task pinning.
shvi::ps5::GameScripts g_gameScripts(&LogLine);
// The GPU overlay (gpu_overlay.h): the menu through the game's own renderer. While it is active the flip-buffer
// overlay (shvi_ps5_overlay, another thread) stands down.
shvi::ps5::gpu::Overlay g_gpuOverlay;
std::atomic<bool> g_gpuOverlayActive{false};
std::uint64_t g_gpuOverlayNextTry = 0;

#if defined(SHVI_PLATFORM_PS5)
// Make a syscall through a libkernel gate (a `syscall; ret`, e.g. getpid + 0xa), passing num in rax and
// the args in the syscall ABI registers. The image's own `syscall` instruction is blocked under W^X, so
// every syscall from here goes through a gate the game already has. This stub touches no libc and no GOT.
extern "C" long shvi_ps5_gate_syscall(unsigned long gate, long num, long a0, long a1, long a2);
__asm__(
    ".text\n"
    ".p2align 4\n"
    ".globl shvi_ps5_gate_syscall\n"
    ".type shvi_ps5_gate_syscall,@function\n"
    "shvi_ps5_gate_syscall:\n"       // rdi gate, rsi num, rdx a0, rcx a1, r8 a2
    "    mov %rdi, %r11\n"            // gate
    "    mov %rsi, %rax\n"            // syscall number
    "    mov %rdx, %rdi\n"            // a0
    "    mov %rcx, %rsi\n"            // a1
    "    mov %r8,  %rdx\n"            // a2
    "    call *%r11\n"                // `syscall; ret` inside libkernel
    "    ret\n"
    ".size shvi_ps5_gate_syscall, .-shvi_ps5_gate_syscall\n");

// Write a line to the kernel log without the SDK's klog (which dereferences the image's libc dispatch
// pointers -- vsnprintf/snprintf -- that the frame work has been observed to clobber, crashing on a call
// to 0). The line is already formatted; this only adds the "[shvi] " prefix and a newline with a plain
// byte copy (no libc), then issues the klog-write syscall (0x259, channel 7, str) through the gate.
void KlogRaw(unsigned long gate, const char* line) {
    char buf[600];
    std::size_t i = 0;
    const char* pfx = "[shvi] ";
    for (const char* p = pfx; *p && i < sizeof(buf) - 2; ++p) buf[i++] = *p;
    for (const char* p = line; *p && i < sizeof(buf) - 2; ++p) buf[i++] = *p;
    buf[i++] = '\n';
    buf[i] = '\0';
    shvi_ps5_gate_syscall(gate, 0x259, 7, reinterpret_cast<long>(buf), 0);
}
#endif

void LogLine(const char* line) {
    std::lock_guard lock(g_logMutex);
    if (g_logFile) {
        std::fprintf(g_logFile, "%s\n", line);
        std::fflush(g_logFile);
    }
    if (g_stdout) std::printf("%s\n", line);
#if defined(SHVI_PLATFORM_PS5)
    // Prefer the gate (set once the loader installs the control page): it is immune to the dispatch-pointer
    // clobber. Before that (the start-up banner), the dispatch pointers are still intact, so the SDK klog
    // is safe as the fallback.
    shvi_ps5_control_page* ctrl = shvi_ps5_runtime_ctrl;
    if (ctrl && ctrl->syscall_gate) {
        KlogRaw(ctrl->syscall_gate, line);
    } else {
        klog_printf("[shvi] %s\n", line);
    }
#endif
}

void EmitKey(std::uint32_t vk, int down, void*) {
    if (g_host) g_host->Key(vk, down != 0);
}

}  // namespace

extern "C" int shvi_ps5_runtime_start(const shvi_ps5_runtime_config* cfg) {
    if (g_host) return SHVI_E_INVALID_ARG;
    shvi_ps5_runtime_config c{};
    if (cfg) c = *cfg;
    std::string logPath = c.log_path ? c.log_path : "/data/shvi/shvi.log";
#if defined(SHVI_PLATFORM_PS5)
    mkdir("/data", 0777);
    mkdir("/data/shvi", 0777);
#endif
    g_logFile = std::fopen(logPath.c_str(), "a");
    g_stdout = c.to_stdout != 0;

    HostConfig hc;
    hc.gameName = c.game_name ? c.game_name : "GTA VI (PS5)";
    hc.gameBuild = c.game_build;
    hc.platform = "ps5";
    hc.log = &LogLine;
    hc.ownerOf = [](void*) -> void* { return &g_owner; };
    // natives: the UI_* draw names are answered here (draw.h). Every other name goes to the game's own
    // handler (natives_ps5.h), once the loader has verified it.
    hc.natives = &g_natives;
    hc.scripts = &g_gameScripts;  // async spawn (script_function_call + object pin/unpin)
    shvi::draw::SetPlatform(&g_claim);
    g_host = std::make_unique<Host>(hc);
    g_host->Log("ScriptHook VI PS5 runtime: ABI %d.%d, platform %s", SHVI_ABI_MAJOR, SHVI_ABI_MINOR,
                SHVI_PLATFORM_NAME);
#if defined(SHVI_PLATFORM_PS5)
    // Install the default control-block set (the mod may replace it). It is inert off-console or with no
    // tick hook. shvi_ps5_runtime_frame issues the block only while the menu owns input and the handler is
    // resolved.
    shvi_ps5_runtime_set_block_controls(kDefaultBlockControls,
                                        static_cast<int>(sizeof(kDefaultBlockControls) /
                                                         sizeof(kDefaultBlockControls[0])));
#endif
    int rc = shvi_plugin_load(g_host->Api());
    g_host->Log("mod: shvi_plugin_load -> %d", rc);
    if (rc != SHVI_OK) g_host->RemoveOwner(&g_owner);
    return rc;
}

extern "C" void shvi_ps5_runtime_frame(void) {
    if (!g_host) return;
#if defined(SHVI_PLATFORM_PS5) && defined(SHVI_RT_DIAG)
    // First-frame-only breadcrumbs. The last one printed before a SIGSEGV identifies the faulting sub-call
    // when runtime_frame runs on the decoupled shvi_rt thread. Only the first pump logs, because the fault
    // is immediate. So klog is not spammed. Remove this once the 0x70 fault is localized.
    static bool diag_once = true;
    const bool diag = diag_once;
    diag_once = false;
    if (diag) klog_printf("[shvi] rt-diag: frame begin (thread-local context test)\n");
#endif
    g_host->Frame();
#if defined(SHVI_PLATFORM_PS5) && defined(SHVI_RT_DIAG)
    if (diag) klog_printf("[shvi] rt-diag: after g_host->Frame()\n");
#endif
    // What the scripts drew this frame goes to the flip thread. After the online guard latches, the menu
    // disappears instead of staying frozen on screen.
    shvi::draw::FinishTick(!g_host->Blocked());
#if defined(SHVI_PLATFORM_PS5) && defined(SHVI_RT_DIAG)
    if (diag) klog_printf("[shvi] rt-diag: after draw::FinishTick()\n");
#endif
    // While the menu owns input this frame, call DISABLE_CONTROL_ACTION for the overlapping actions. Then
    // the game's control manager ignores them, not just the raw pad. We are on the tick thread. It carries
    // the game's GtaThread in TLS, so the native handler can run. This runs only on PS5 with a resolved
    // handler and a non-empty id list. It is inert everywhere else.
#if defined(SHVI_PLATFORM_PS5)
    if (shvi_ps5_runtime_ctrl && g_claim.Claimed() && g_blockCount) {
        auto fn = reinterpret_cast<shvi_vi_handler>(shvi_ps5_runtime_ctrl->profile.native_disable_control);
        shvi_vi_disable_controls(fn, g_blockIds, g_blockCount);
    }
#endif
#if defined(SHVI_PLATFORM_PS5) && defined(SHVI_RT_DIAG)
    if (diag) klog_printf("[shvi] rt-diag: after disable_controls gate\n");
#endif
    g_claim.EndFrame();
#if defined(SHVI_PLATFORM_PS5) && defined(SHVI_RT_DIAG)
    if (diag) klog_printf("[shvi] rt-diag: frame end OK (survived a full frame on shvi_rt)\n");
#endif
}

#if defined(SHVI_PLATFORM_PS5) && defined(SHVI_GFX_PROBE)
#include <cstring>

#include <shvi/shvi.hpp>
// EXPERIMENT (build with -DSHVI_GFX_PROBE): does the game's script-gfx list draw what we queue from the tick?
// 1) the sprite native _0x9F47B86CD5A28148(txd, name, x, y, w, h, rot, r, g, b, a, u1, v1, u2, v2) with a
//    texture from the always-loaded global dictionary (txd fee7dfda875924c4, texture 82079169), magenta.
// 2) a direct push: the item the native queued, cloned with texture 0 (the solid path?), moved, green.
// Analysed-build RVAs: list 0xC342EE0 (2 x 32008 B, count at +32000), buffer index 0xE6B6FE8 (low = update).
namespace {
std::uint64_t ProbeF(float v) {
    std::uint32_t u;
    std::memcpy(&u, &v, 4);
    return u;
}
void GfxProbe() {
    static std::uint64_t frames = 0;
    ++frames;
    const std::uintptr_t base = GameBase();
    if (!base) return;
    auto* idxp = reinterpret_cast<volatile std::int32_t*>(base + 0xE6B6FE8);
    auto* list = reinterpret_cast<std::uint8_t*>(base + 0xC342EE0) + 32008 * static_cast<std::uint32_t>(*idxp & 1);
    auto* count = reinterpret_cast<volatile std::uint32_t*>(list + 32000);
    const std::uint32_t before = *count;

    const std::uint64_t probeHash = shvi::sdk::EngineHash("_0x9F47B86CD5A28148");
    const bool exists = g_gameNatives.Exists(probeHash);
    const std::uint64_t callsBefore = g_gameNatives.Calls();
    // the txd lookup the native uses, called directly: (txdHash64, nameHash32) -> texture*
    using LookupFn = std::uint64_t (*)(std::uint64_t, std::uint32_t);
    const std::uint64_t tex = reinterpret_cast<LookupFn>(base + 0x6BA2B50)(0xFEE7DFDA875924C4ull, 0x82079169u);
    g_gameNatives.Begin(probeHash);
    const std::uint64_t args[15] = {0xFEE7DFDA875924C4ull, 0x82079169u, ProbeF(0.25f), ProbeF(0.5f), ProbeF(0.2f),
                                    ProbeF(0.2f), ProbeF(0.0f), 255, 0, 255, 220, ProbeF(0.0f), ProbeF(0.0f),
                                    ProbeF(1.0f), ProbeF(1.0f)};
    for (std::uint64_t a : args) g_gameNatives.Push(a);
    g_gameNatives.Call();
    const std::uint32_t after = *count;

    std::uint8_t* queued = after > before && after <= 400 ? list + 80 * (after - 1) : nullptr;
    if (queued && after < 400) {
        std::uint8_t* item = list + 80 * after;
        std::memcpy(item, queued, 80);
        *reinterpret_cast<std::uint64_t*>(item) = 0;          // texture: none
        float* r = reinterpret_cast<float*>(item + 12);        // x1, y1, x2, y2
        for (int i = 0; i < 4; i += 2) r[i] += 0.5f;
        *reinterpret_cast<std::uint32_t*>(item + 44) = 0xDC00FF00u;  // a=220, b=0, g=255, r=0
        *count = after + 1;
    }
    // Log through LogLine (the syscall gate) with hand-made formatting: on this game thread the image's libc
    // dispatch pointers (snprintf/klog_printf) are not safe -- the first probe build faulted at rip 0 here.
    if (frames == 1 || frames % 600 == 0) {
        char line[400];
        std::size_t n = 0;
        auto put = [&](const char* s) { while (*s && n < sizeof line - 1) line[n++] = *s++; };
        auto hex = [&](std::uint64_t v, int digits) {
            for (int i = digits - 1; i >= 0; --i) {
                if (n < sizeof line - 1) line[n++] = "0123456789abcdef"[(v >> (4 * i)) & 0xF];
            }
        };
        put("gfx-probe: frame ");
        hex(frames, 8);
        put(" idx ");
        hex(static_cast<std::uint32_t>(*idxp), 8);
        put(" count ");
        hex(before, 4);
        put(" -> ");
        hex(after, 4);
        put(queued ? " (+1 direct)" : " (native queued nothing)");
        put(exists ? " exists" : " NOT-BOUND");
        put(" calls ");
        hex(callsBefore, 4);
        put("->");
        hex(g_gameNatives.Calls(), 4);
        put(" lookup ");
        hex(tex, 12);
        put(" hash ");
        hex(probeHash, 16);
        line[n] = '\0';
        LogLine(line);
        if (queued) {
            n = 0;
            put("gfx-probe: item ");
            for (int i = 0; i < 80; ++i) {
                hex(queued[i], 2);
                if ((i & 3) == 3) put(" ");
            }
            line[n] = '\0';
            LogLine(line);
        }
    }
}
}  // namespace
#endif

extern "C" void shvi_ps5_runtime_frame_at(std::uint64_t frame_id) {
    // A hook can sit inside a function the game calls several times per frame. It must not tick scripts
    // more than once. A PS4 menu patches IS_PLAYER_ONLINE and gates on GET_FRAME_COUNT the same way.
    if (frame_id == g_lastFrameId) return;
    g_lastFrameId = frame_id;
    shvi_ps5_runtime_frame();
}

// The tick thunk (hooks.cpp) calls this on a game script thread, at the PLAYER_PED_ID native's lock
// acquire (before the lock is taken). It runs the engine frame right there, once per game frame, so the
// mod's natives run on a thread that carries the game's script context, as on Windows. The frame was
// moved to a separate thread on 2026-11-30 because it crashed here, but that crash was the image's
// uninitialized emulated TLS (fixed), not the thread. Re-entry is refused: the mod's own PLAYER_PED_ID
// call comes back through this hook, and so does any other script thread that calls it meanwhile; they
// pass straight through to the game. Exported (shvi_ps5_*).
#if defined(SHVI_PLATFORM_PS5)
// The GPU overlay's bring-up stage (gpu::Overlay::Mode): exported so a debugger can step it live (ps5debug
// write). SHVI_GPU_MODE overrides the default at build time.
#ifndef SHVI_GPU_MODE
#define SHVI_GPU_MODE 4
#endif
extern "C" {
volatile std::uint32_t shvi_ps5_gpu_mode = SHVI_GPU_MODE;
}
// The GPU overlay, on the tick (a game script thread, during the script update): set it up once its inputs
// exist (the loader's GPU memory, the resolved list/lock/lookup, a loaded template texture; retried every
// ~5 s until then), then hand it each frame's published draw list.
namespace {
void GpuOverlayTick() {
    static std::uint64_t ticks = 0;
    ++ticks;
    if (!g_gpuOverlay.Ready()) {
        shvi_ps5_control_page* ctrl = shvi_ps5_runtime_ctrl;
        if (!ctrl || ticks < g_gpuOverlayNextTry) return;
        g_gpuOverlayNextTry = ticks + 300;
        const shvi_ps5_game_profile& p = ctrl->profile;
        shvi::ps5::gpu::Env env;
        env.gpuMem = static_cast<std::uintptr_t>(ctrl->gpu_mem);
        env.gpuMemSize = ctrl->gpu_mem_size;
        env.list = p.gfx_list;
        env.listIndex = p.gfx_list_index;
        env.lock = p.native_lock;
        env.acquire = reinterpret_cast<void (*)(void*)>(p.native_lock_acquire);
        env.release = reinterpret_cast<void (*)(void*)>(p.native_lock_release);
        env.lookup = reinterpret_cast<std::uint64_t (*)(std::uint64_t, std::uint32_t)>(p.txd_lookup);
        env.log = &LogLine;
        if (!g_gpuOverlay.Init(env)) {
            if (!env.gpuMem) g_gpuOverlayNextTry = ~0ull;  // no GPU memory: never available this session
            return;
        }
        g_gpuOverlayActive.store(true, std::memory_order_release);
    }
    g_gpuOverlay.mode = static_cast<int>(shvi_ps5_gpu_mode);
    std::shared_ptr<const shvi::draw::Frame> f = shvi::draw::List().Front();
    g_gpuOverlay.Tick(*f);
}
}  // namespace
#endif

extern "C" void shvi_ps5_runtime_tick(std::uint64_t frame_id) {
    static std::atomic<bool> busy{false};
    if (!g_host || busy.exchange(true, std::memory_order_acquire)) return;
    // Normally one engine frame per game frame id. While the game is paused (pause menu / map) its frame
    // counter stands still but script_call keeps coming (measured 2026-12-10: ~280/s with the map open, frame
    // counter +0), so also run a frame every ~33 ms of real time: the mod keeps talking over the pause map.
    std::uint32_t tlo, thi;
    __asm__ __volatile__("rdtsc" : "=a"(tlo), "=d"(thi));
    const std::uint64_t tsc = (std::uint64_t(thi) << 32) | tlo;
    static std::uint64_t lastRunTsc = 0;
    const bool stalled = tsc - lastRunTsc > 53000000ull;  // ~33 ms at the PS5's ~1.6 GHz TSC
    if (frame_id != g_lastFrameId || stalled) {
        g_lastFrameId = frame_id;
        lastRunTsc = tsc;
        g_gameNatives.SetCallable(true);
        shvi_ps5_runtime_frame();
#if defined(SHVI_PLATFORM_PS5) && defined(SHVI_GFX_PROBE)
        GfxProbe();
#endif
#if defined(SHVI_PLATFORM_PS5)
        GpuOverlayTick();
#endif
        g_gameNatives.SetCallable(false);
    }
    busy.store(false, std::memory_order_release);
}

// The decoupled mode (SHVI_PS5_TICK_DECOUPLED): the tick thunk only records the frame id here. It only records the current frame id. It
// must stay trivial. The runtime thread's pump does the heavy frame work, not this function. Exported
// (shvi_ps5_*).
extern "C" void shvi_ps5_runtime_signal(std::uint64_t frame_id) {
    g_frameRequest.store(frame_id, std::memory_order_relaxed);
}

// Runs the engine frame once if the tick has published a new frame id since the last pump. Only the
// runtime thread calls this, so g_frameDone needs no atomicity. Returns 1 if a frame ran, else 0.
// Exported, so a host test can drive it directly in place of the thread loop.
extern "C" int shvi_ps5_runtime_pump(void) {
    std::uint64_t id = g_frameRequest.load(std::memory_order_relaxed);
    if (id == g_frameDone) return 0;
    g_frameDone = id;
    shvi_ps5_runtime_frame();
    return 1;
}

// Composite the mod menu onto the game's live scan-out buffer. The runtime is in-process. So it reads the
// game's video-out globals directly. The loader resolves those addresses into the profile. The runtime
// hands each buffer to the tiled CPU rasterizer (shvi_ps5_runtime_draw). It degrades safely. It draws
// nothing unless the globals are resolved and pass shvi_ps5_flip_plan's validation. A closed menu draws
// zero items. It is TLS-free. M1 draws every registered buffer (front_only=0). M2 switches to the front
// buffer only.
#if defined(SHVI_PLATFORM_PS5)
// Overlay timing counters (TSC ticks; the reader calibrates the TSC itself). Exported so a read-only probe can
// see how long a paint and an engine-frame pump take without stopping the game.
extern "C" {
struct shvi_ps5_overlay_stats_t {
    std::uint64_t paints, swaps, loops, paint_last, paint_max, pump_max, swap_to_paint_max, refreshes;
};
volatile shvi_ps5_overlay_stats_t shvi_ps5_overlay_stats = {};
}
namespace {
inline std::uint64_t Tsc() {
    std::uint32_t lo, hi;
    __asm__ __volatile__("rdtsc" : "=a"(lo), "=d"(hi));
    return (std::uint64_t(hi) << 32) | lo;
}
std::uint32_t g_ovLastCur = ~0u;
std::uint64_t g_ovLastHash = 0, g_ovLastPaint = 0, g_ovSwapSeen = 0;
bool g_ovActive = false;  // the last frame had something to draw (the thread polls fast while true)
int g_ovBackPaints[8] = {};  // hidden-buffer repaints since the last swap, per buffer
bool g_ovProbeOk = false;    // probe pixels known (inside the panel, plain panel colour)
int g_ovProbeX[2] = {}, g_ovProbeY = 0;
std::uint32_t g_ovProbeVal[2] = {};
}  // namespace

// Composite the mod's draw list onto the game's live scan-out buffer (CPU, tiled). The game double-buffers:
// the GPU finishes a frame into the hidden buffer and swaps it on screen, and that new front buffer has no
// overlay until we paint it. So paint the instant the current-buffer index changes (the thread polls every
// ~0.25 ms while something is shown), once per swap, plus when the content changes and a slow periodic
// refresh. Painting once per swap (not every loop) keeps the paint path free to react to the next swap.
// It degrades safely: nothing unless the video-out globals resolve and pass shvi_ps5_flip_plan's checks.
static void shvi_ps5_overlay(void) {
    shvi_ps5_control_page* ctrl = shvi_ps5_runtime_ctrl;
    if (!ctrl) return;
    if (g_gpuOverlayActive.load(std::memory_order_acquire)) return;  // the game's renderer draws the menu
    const shvi_ps5_game_profile& pr = ctrl->profile;
    if (!pr.flip_buffer_table || !pr.flip_buffer_count || !pr.flip_dims) return;

    shvi_ps5_flip_raw raw{};
    raw.count = *reinterpret_cast<volatile std::uint32_t*>(static_cast<std::uintptr_t>(pr.flip_buffer_count));
    raw.current = pr.flip_current_index
                      ? *reinterpret_cast<volatile std::uint32_t*>(static_cast<std::uintptr_t>(pr.flip_current_index))
                      : 0;
    const std::uint64_t now = Tsc();
    const bool swapped = raw.current != g_ovLastCur;
    if (swapped) {
        g_ovSwapSeen = now;
        ++shvi_ps5_overlay_stats.swaps;
        for (int& c : g_ovBackPaints) c = 0;
    }
    std::shared_ptr<const shvi::draw::Frame> frame = shvi::draw::List().Front();  // kept alive while drawing
    g_ovActive = !frame->empty();
    if (!g_ovActive) {
        g_ovLastCur = raw.current, g_ovLastHash = 0, g_ovProbeOk = false;
        return;
    }
    const std::uint64_t h = shvi::ps5::gpu::FrameHash(*frame);
    const bool changed = h != g_ovLastHash;
    // Fast path between swaps: nothing new to paint unless the GPU just wiped the panel out of the HIDDEN buffer
    // (checked below with two probe pixels; reading 2 pixels costs ~1 us).
    if (!swapped && !changed && !g_ovProbeOk) return;

    std::uint64_t wh = *reinterpret_cast<volatile std::uint64_t*>(static_cast<std::uintptr_t>(pr.flip_dims));
    raw.width = static_cast<std::uint32_t>(wh);
    raw.height = static_cast<std::uint32_t>(wh >> 32);
    std::uint32_t n = raw.count < 8 ? raw.count : 8;
    for (std::uint32_t i = 0; i < n; ++i)
        raw.buffers[i] = *reinterpret_cast<volatile std::uint64_t*>(
            static_cast<std::uintptr_t>(pr.flip_buffer_table + i * SHVI_PS5_FLIP_TABLE_STRIDE));
    if (!pr.flip_current_index || raw.current >= n) return;
    shvi_ps5_surface all[8];
    const int m = shvi_ps5_flip_plan(&raw, 0, all, 8);
    // surface of buffer i (the plan lists the non-null buffers in order)
    auto surfOf = [&](std::uint32_t i) -> const shvi_ps5_surface* {
        for (int k = 0; k < m; ++k)
            if (reinterpret_cast<std::uint64_t>(all[k].pixels) == raw.buffers[i]) return &all[k];
        return nullptr;
    };
    auto paint = [&](const shvi_ps5_surface& sf) {
        const shvi::ps5::gpu::Box b = shvi::ps5::gpu::FrameBounds(*frame, sf.width, sf.height, 0);
        if (!b.Empty()) shvi::ps5::RasterizeTiledFast(*frame, sf, b.x0, b.y0, b.x1, b.y1);
    };
    auto probe = [&](const shvi_ps5_surface& sf, int k) -> std::uint32_t {
        const std::uint8_t* a = shvi::ps5::PixelAddr(sf, g_ovProbeX[k], g_ovProbeY);
        return a ? *reinterpret_cast<const volatile std::uint32_t*>(a) : 0;
    };

    if (!swapped && !changed) {
        // The GPU renders the next frame into the hidden buffer and wipes our panel there ~8 ms BEFORE that
        // buffer is swapped on screen (measured with flipwatch). Repaint it in that window, so the panel is
        // already in place the moment the buffer appears: no gap between the swap and our paint = no flicker.
        // A buffer is repainted at most 3 times per frame (a later GPU pass may wipe it again).
        for (std::uint32_t i = 0; i < n; ++i) {
            if (i == raw.current || g_ovBackPaints[i] >= 3) continue;
            const shvi_ps5_surface* sf = surfOf(i);
            if (!sf || (probe(*sf, 0) == g_ovProbeVal[0] && probe(*sf, 1) == g_ovProbeVal[1])) continue;
            paint(*sf);
            ++g_ovBackPaints[i];
            ++shvi_ps5_overlay_stats.refreshes;
        }
        return;
    }

    // A swap (paint the new front buffer now) or new content (paint every buffer, so the hidden one doesn't
    // flash the previous line when it's swapped in).
    for (std::uint32_t i = 0; i < n; ++i) {
        if (!changed && i != raw.current) continue;
        if (const shvi_ps5_surface* sf = surfOf(i)) paint(*sf);
    }
    // probe pixels: inside the panel (the largest opaque rect), just right of its left accent bar and just left
    // of its right edge, mid-height: plain panel colour there, never text
    if (changed || !g_ovProbeOk) {
        g_ovProbeOk = false;
        const shvi_ps5_surface* fs = surfOf(raw.current);
        float best = 0.f;
        const shvi::draw::Item* bg = nullptr;
        for (const shvi::draw::Item& it : *frame)
            if (it.kind == shvi::draw::Item::Kind::Rect && (it.rgba & 0xFF) == 0xFF && it.w * it.h > best)
                best = it.w * it.h, bg = &it;
        if (fs && bg && bg->w * fs->width > 80 && bg->h * fs->height > 24) {
            const float W = float(fs->width), H = float(fs->height);
            g_ovProbeX[0] = int((bg->x + 0.008f) * W);
            g_ovProbeX[1] = int((bg->x + bg->w - 0.004f) * W);
            g_ovProbeY = int((bg->y + bg->h * 0.5f) * H);
            g_ovProbeVal[0] = probe(*fs, 0), g_ovProbeVal[1] = probe(*fs, 1);
            g_ovProbeOk = g_ovProbeVal[0] != 0 && g_ovProbeVal[1] != 0;
        }
    }
    const std::uint64_t done = Tsc();
    const std::uint64_t dur = done - now, lat = done - g_ovSwapSeen;
    shvi_ps5_overlay_stats.paint_last = dur;
    if (dur > shvi_ps5_overlay_stats.paint_max) shvi_ps5_overlay_stats.paint_max = dur;
    if (swapped && lat > shvi_ps5_overlay_stats.swap_to_paint_max) shvi_ps5_overlay_stats.swap_to_paint_max = lat;
    ++shvi_ps5_overlay_stats.paints;
    g_ovLastCur = raw.current, g_ovLastHash = h, g_ovLastPaint = done;
}
#endif

// The decoupled runtime thread entry. The loader creates this as a real game thread (scePthreadCreate).
// Then the engine frame runs on a clean stack we own. It does not run on the borrowed PLAYER_PED_ID thread
// mid-native-dispatch, which crashes the game. The thread polls the tick's frame signal. It pumps one
// frame per new game frame. It sleeps through the game's sceKernelUsleep (from the control page) between
// polls: ~0.25 ms while the overlay shows something (to catch each buffer swap fast), ~2 ms otherwise.
// Exported (shvi_ps5_*).
extern "C" void* shvi_ps5_runtime_thread(void* arg) {
    (void)arg;
    g_runtimeThreadRun.store(true, std::memory_order_release);
    while (g_runtimeThreadRun.load(std::memory_order_acquire)) {
#if defined(SHVI_PLATFORM_PS5)
        ++shvi_ps5_overlay_stats.loops;
        shvi_ps5_overlay();  // a swap that happened while we slept is painted before the pump runs
        const std::uint64_t p0 = Tsc();
#endif
        const int pumped = shvi_ps5_runtime_pump();
#if defined(SHVI_PLATFORM_PS5)
        if (pumped) {
            const std::uint64_t pd = Tsc() - p0;
            if (pd > shvi_ps5_overlay_stats.pump_max) shvi_ps5_overlay_stats.pump_max = pd;
            shvi_ps5_overlay();  // the pump may have published new content, or a swap happened during it
        }
        const unsigned sleep_us = g_ovActive ? 250u : 2000u;
#else
        (void)pumped;
        const unsigned sleep_us = 2000u;
#endif
        shvi_ps5_control_page* ctrl = shvi_ps5_runtime_ctrl;
        if (ctrl && ctrl->usleep_fn) {
            reinterpret_cast<void (*)(unsigned)>(static_cast<std::uintptr_t>(ctrl->usleep_fn))(sleep_us);
        } else {
            for (volatile int i = 0; i < 200000; ++i) { /* no sleep fn: coarse spin, should not happen */ }
        }
    }
    return nullptr;
}

// The loader-installed program-patcher detour (hooks.cpp shvi_ps5_link_thunk) calls this on a game thread
// for every program the game links or re-patches, so the spawn path can find a wrapper's program by hash.
extern "C" void shvi_ps5_record_program(std::uint64_t program) { g_gameScripts.RecordProgram(program); }

extern "C" std::uint32_t shvi_ps5_runtime_pad(std::uint32_t buttons) {
    if (!g_host) return buttons;
    shvi_ps5_pad_edges(g_pad, buttons, &EmitKey, nullptr);
    g_pad = buttons;
    return g_claim.Claimed() ? buttons & ~SHVI_PAD_MENU_MASK : buttons;
}

extern "C" int shvi_ps5_runtime_draw(const shvi_ps5_surface* surface) {
    if (!surface) return 0;
    std::shared_ptr<const shvi::draw::Frame> frame = shvi::draw::List().Front();  // kept alive while drawing
    return frame->empty() ? 0 : shvi::ps5::Rasterize(*frame, *surface);
}

extern "C" void shvi_ps5_runtime_block(const char* why) {
    if (g_host) g_host->Block(why);
}

extern "C" unsigned shvi_ps5_runtime_live(void) {
    return g_host ? static_cast<unsigned>(g_host->Scripts().Live()) : 0;
}

extern "C" unsigned shvi_ps5_runtime_crashed(void) {
    return g_host ? static_cast<unsigned>(g_host->Scripts().Crashed()) : 0;
}

extern "C" void shvi_ps5_runtime_stop(void) {
    if (!g_host) return;
    g_runtimeThreadRun.store(false, std::memory_order_release);  // ask the runtime thread to exit its loop
    if (SHVI_HAS_UNLOAD()) shvi_plugin_unload();
    g_host->RemoveOwner(&g_owner);
    g_host->Scripts().Tick();  // reap the mod's scripts
    g_host->Log("runtime stopped");
    g_host.reset();
    shvi::draw::List().Clear();
    shvi::draw::SetPlatform(nullptr);
    g_lastFrameId = ~0ull;
    if (g_logFile) {
        std::fclose(g_logFile);
        g_logFile = nullptr;
    }
}
