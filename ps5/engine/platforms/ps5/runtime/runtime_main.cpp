// Standalone entry of a PS5 mod image (<mod>.elf): the "dry run".
//
// You send the image to the console's ELF loader on its own. The image runs the runtime and the mod in
// its OWN process. It runs for a few seconds at 60 frames per second, with no game attached (natives
// return zeros). Then it reports by notification and in /data/shvi/shvi.log. It proves the mod and runtime
// build, load, and schedule on the console. This happens before the injector maps the image into the game
// (platforms/ps5/README.md, "Status").
//
// It also builds for the desktop (ctest ps5_runtime_dryrun), where it prints to stdout instead.
//
//   argv[1]  seconds to run (default 10)
//   argv[2]  "menu" = press the menu combo after one second and walk the menu (this exercises key input).
//            It also draws the open menu once into a 1920x1080 frame saved as a BMP (this exercises the
//            PS5 renderer): /data/shvi/menu_dryrun.bmp on the console, shvi_ps5_dryrun_menu.bmp on the
//            desktop
#include "runtime.h"

#include <shvi/shvi.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <vector>

#include "pad_map.h"

#if defined(SHVI_PLATFORM_PS5)
typedef struct notify_request {
    char useless1[45];
    char message[3075];
} notify_request_t;
extern "C" int sceKernelSendNotificationRequest(int, notify_request_t*, std::size_t, int);
static void Notify(const char* msg) {
    notify_request_t req;
    std::memset(&req, 0, sizeof(req));
    std::snprintf(req.message, sizeof(req.message), "%s", msg);
    sceKernelSendNotificationRequest(0, &req, sizeof(req), 0);
}
#else
static void Notify(const char* msg) { std::printf("[notify] %s\n", msg); }
#endif

// A stand-in for the game frame: a dusk gradient over a dark ground, so blending shows in the shot.
static void Backdrop(std::vector<std::uint32_t>& px, std::uint32_t w, std::uint32_t h) {
    for (std::uint32_t y = 0; y < h; ++y) {
        float t = float(y) / float(h);
        bool sky = t < 0.62f;
        std::uint32_t r = sky ? std::uint32_t(40 + 180 * t) : 30, g = sky ? std::uint32_t(60 + 90 * t) : 38,
                      b = sky ? std::uint32_t(120 + 40 * t) : 44;
        for (std::uint32_t x = 0; x < w; ++x) px[std::size_t(y) * w + x] = 0xFF000000u | r << 16 | g << 8 | b;
    }
}

// 32-bit top-down BMP of a B8G8R8A8 frame.
static bool WriteBmp(const char* path, const std::vector<std::uint32_t>& px, std::uint32_t w, std::uint32_t h) {
    std::FILE* f = std::fopen(path, "wb");
    if (!f) return false;
    const std::uint32_t data = w * h * 4;
    unsigned char hd[54] = {'B', 'M'};
    auto put = [&](int at, std::uint32_t v) {
        for (int i = 0; i < 4; ++i) hd[at + i] = static_cast<unsigned char>(v >> (8 * i));
    };
    put(2, 54 + data);
    put(10, 54);
    put(14, 40);
    put(18, w);
    put(22, static_cast<std::uint32_t>(-static_cast<std::int32_t>(h)));  // negative height: rows top to bottom
    hd[26] = 1;
    hd[28] = 32;
    put(34, data);
    bool ok = std::fwrite(hd, 1, sizeof(hd), f) == sizeof(hd) && std::fwrite(px.data(), 4, px.size(), f) == px.size();
    return std::fclose(f) == 0 && ok;
}

int main(int argc, char** argv) {
    int seconds = argc >= 2 ? std::atoi(argv[1]) : 10;
#if defined(SHVI_PLATFORM_PS5)
    // The console's ELF loader passes no argv, so with no arguments the PS5 dry run always does the menu run.
    bool menu = argc < 3 || std::strcmp(argv[2], "menu") == 0;
#else
    bool menu = argc >= 3 && std::strcmp(argv[2], "menu") == 0;
#endif
    if (seconds <= 0) seconds = 10;

    shvi_ps5_runtime_config cfg{};
#if !defined(SHVI_PLATFORM_PS5)
    cfg.log_path = "shvi_ps5_dryrun.log";
#endif
    cfg.to_stdout = 1;
    cfg.game_name = "GTA VI (PS5 dry run, no game)";
    int rc = shvi_ps5_runtime_start(&cfg);
    if (rc != SHVI_OK) {
        char m[96];
        std::snprintf(m, sizeof(m), "shvi: mod refused to load (%d)", rc);
        Notify(m);
        shvi_ps5_runtime_stop();
        return 1;
    }

    // A scripted pad sequence for "menu": L1+R3 (open), down, down, cross, circle, L1+R3 (close).
    const struct { int frame; std::uint32_t buttons; } pad[] = {
        {60, SHVI_PAD_L1}, {61, SHVI_PAD_L1 | SHVI_PAD_R3}, {62, 0}, {80, SHVI_PAD_DOWN}, {81, 0},
        {90, SHVI_PAD_DOWN}, {91, 0}, {100, SHVI_PAD_CROSS}, {101, 0}, {120, SHVI_PAD_CIRCLE}, {121, 0},
        {140, SHVI_PAD_L1}, {141, SHVI_PAD_L1 | SHVI_PAD_R3}, {142, 0},
    };
    const int frames = seconds * 60;
    // The shot: menu open, cursor moved down twice (see the pad sequence).
    constexpr int kShotFrame = 95;
    constexpr std::uint32_t kShotW = 1920, kShotH = 1080;
#if defined(SHVI_PLATFORM_PS5)
    const char* const kShotPath = "/data/shvi/menu_dryrun.bmp";
#else
    const char* const kShotPath = "shvi_ps5_dryrun_menu.bmp";
#endif
    int shotItems = -1;
    bool shotSaved = false;
    std::size_t next = 0;
    auto t0 = std::chrono::steady_clock::now();
    for (int f = 0; f < frames; ++f) {
        if (menu)
            while (next < sizeof(pad) / sizeof(pad[0]) && pad[next].frame == f) shvi_ps5_runtime_pad(pad[next++].buttons);
        shvi_ps5_runtime_frame();
        if (menu && f == kShotFrame) {
            // What the flip hook will do with the game's frame: draw the newest menu frame onto it.
            std::vector<std::uint32_t> px(std::size_t(kShotW) * kShotH);
            Backdrop(px, kShotW, kShotH);
            shvi_ps5_surface surf{px.data(), kShotW, kShotH, kShotW, SHVI_PS5_FMT_B8G8R8A8};
            shotItems = shvi_ps5_runtime_draw(&surf);
            shotSaved = WriteBmp(kShotPath, px, kShotW, kShotH);
            std::printf("menu frame: %d item(s) drawn, %s %s\n", shotItems, shotSaved ? "saved to" : "could not write", kShotPath);
        }
        std::this_thread::sleep_until(t0 + std::chrono::microseconds(16667LL * (f + 1)));
    }

    unsigned live = shvi_ps5_runtime_live(), crashed = shvi_ps5_runtime_crashed();
    char m[256];
    int k = std::snprintf(m, sizeof(m), "shvi: dry run done, %d frames, %u script(s) live, %u crashed", frames, live, crashed);
    if (shotItems >= 0 && k > 0 && std::size_t(k) < sizeof(m))
        std::snprintf(m + k, sizeof(m) - std::size_t(k), "; menu drawn (%d items)%s%s", shotItems,
                      shotSaved ? " -> " : ", not saved", shotSaved ? kShotPath : "");
    Notify(m);
    shvi_ps5_runtime_stop();
    return crashed ? 2 : 0;
}
