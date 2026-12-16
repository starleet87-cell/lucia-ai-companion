// Lucia companion: the game-side half of the Lucia AI companion for GTA VI (PS5).
// Part of lucia-ai-companion, licensed GPL-3.0-or-later (see ps5/LICENSE). Built on the PS5 engine in ps5/engine.
//
// The mod
//   * writes a live state snapshot to /data/shvi/lucia/state.json about once a second (position, heading,
//     waypoint, wanted, vehicle, clock, health, follower, paused...),
//   * reads the bridge's commands from /data/shvi/lucia/in.txt (polled every 300 ms) and runs them on the
//     script tick: SAY / THINK / HIDE (dialogue box), VOICE (play a clip through the PS5 audio), BLIP / CLEARBLIP
//     (map marker), NATIVE (whitelisted natives, e.g. the GPS waypoint), MIC (controller-mic push-to-talk),
//     FOLLOW / STAY / COME / DISMISS,
//   * sends ASK lines from its in-game menu (preset questions) and EVT lines (events) back the same way.
// No sockets inside the game process (they froze the game in testing): files only. See docs/ARCHITECTURE.md.
//
// Menu: L1+R3. Nothing here writes game files or saves.
#include <shvi/natives_full.hpp>
#include <shvi/shvi.hpp>
#include <shvi/ui.hpp>
#include <shvi/vi_ui.hpp>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdarg>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <string>
#include <vector>

#include <pthread.h>
#include <sys/stat.h>
#include <unistd.h>

namespace {

namespace A = shvi::nativedb::all;
extern std::atomic<int> g_optPress, g_padPress;
using shvi::nativedb::Vec3;
using Ref = shvi_entity_ref;

constexpr int kVersion = 3;
// v1/v2 took over Lucia's own story character for the follower: twice the map and pause menu died until a
// restart. v3 makes a separate ped with her model instead and never touches the story character.
constexpr bool kFollowerEnabled = true;  // v3: separate ped, story character untouched
constexpr std::uint32_t kPlayerJason = 0x072B3FF4u;
constexpr std::uint32_t kPlayerLucia = 0xD058819Fu;
constexpr std::uint32_t kBlipStyleObjective = 0x1857A152u;  // blip_style_objective (BLIP_ADD_FOR_COORDS in scripts)
constexpr std::uint32_t kBlipModPulse = 0xD34253F0u;        // blip_modifier_pulse_forever

shvi::ui::InputQueue g_input;

bool Valid(const Ref& r) { return r.lo != 0 || r.hi != 0; }

void Log(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
void Log(const char* fmt, ...) {
    char b[512];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(b, sizeof(b), fmt, ap);
    va_end(ap);
    shvi::api()->log(b);
}

// One-time breadcrumb before the first call of a native whose name is only "guide" confidence: if the game
// dies right after, shvi.log says which call it was.
void Probe(bool& done, const char* what) {
    if (done) return;
    done = true;
    Log("lucia: first call of %s", what);
}

// ------------------------------------------------------------------ Lucia's voice through the PS5 speakers
// The bridge renders each line on the Mac (Zoe/Ava Premium, 48 kHz signed 16-bit mono raw PCM), copies it to
// /data/shvi/lucia/voice<k>.pcm and sends "VOICE <k>". A small thread of ours streams the file in 1024-frame
// (~21 ms) pieces into a system-user MAIN audio-out port, which the PS5 mixes with the game's own sound
// (proven 2026-12-10: GTA imports libSceAudioOut; a port opened as user 255 played through the TV). Streaming
// from disk keeps memory tiny (2 x 2 KiB buffers + a 64 KiB stack): GTA has almost none to spare.
extern "C" {
int sceAudioOutInit(void);
int sceAudioOutOpen(int userId, int type, int index, unsigned len, unsigned freq, unsigned param);
int sceAudioOutOutput(int handle, const void* ptr);
int sceAudioOutClose(int handle);
}
namespace voice {
constexpr int kSystemUser = 255, kPortMain = 0, kFrames = 1024, kFormatS16Mono = 0;
std::atomic<int> g_request{0};     // bumped per VOICE command; a newer value interrupts the clip playing
std::atomic<int> g_slot{0};        // which voice<k>.pcm to play
std::atomic<int> g_lastError{0};   // last sceAudioOutOpen failure (logged by the main thread)
std::atomic<int> g_played{0};      // clips finished
std::atomic<bool> g_started{false};
std::atomic<bool> g_speaking{false};  // a clip is playing right now (her text box stays up meanwhile)

void* Thread(void*) {
    static std::int16_t buf[2][kFrames];
    int done = 0;
    for (;;) {
        const int req = g_request.load(std::memory_order_acquire);
        if (req == done) {
            usleep(15000);
            continue;
        }
        done = req;
        const int slot = g_slot.load();
        if (slot < 0) continue;  // Stop(): just silence the clip that was playing
        char path[64];
        std::snprintf(path, sizeof path, "/data/shvi/lucia/voice%d.pcm", slot & 3);
        FILE* f = std::fopen(path, "rb");
        if (!f) continue;
        const int h = sceAudioOutOpen(kSystemUser, kPortMain, 0, kFrames, 48000, kFormatS16Mono);
        if (h < 0) {
            g_lastError.store(h);
            std::fclose(f);
            continue;
        }
        int b = 0;
        g_speaking.store(true);
        while (g_request.load(std::memory_order_acquire) == req) {
            const std::size_t n = std::fread(buf[b], sizeof(std::int16_t), kFrames, f);
            if (n == 0) break;
            if (n < static_cast<std::size_t>(kFrames)) std::memset(buf[b] + n, 0, (kFrames - n) * sizeof(std::int16_t));
            sceAudioOutOutput(h, buf[b]);  // blocks until the port takes it: this thread only, never the game
            b ^= 1;
            if (n < static_cast<std::size_t>(kFrames)) break;
        }
        sceAudioOutOutput(h, nullptr);  // drain
        g_speaking.store(false);
        sceAudioOutClose(h);
        std::fclose(f);
        g_played.fetch_add(1);
    }
    return nullptr;
}

// Starts the player thread on first use (so nothing is allocated unless Lucia actually speaks).
bool Start() {
    if (g_started.load()) return true;
    sceAudioOutInit();  // idempotent; GTA has already initialised audio out
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 64 * 1024);
    pthread_t t;
    const int rc = pthread_create(&t, &attr, &Thread, nullptr);
    pthread_attr_destroy(&attr);
    if (rc != 0) {
        Log("lucia: voice thread create failed rc=%d", rc);
        return false;
    }
    pthread_detach(t);
    g_started.store(true);
    Log("lucia: voice player started");
    return true;
}

void Play(int slot) {
    if (!Start()) return;
    if (const int e = g_lastError.exchange(0)) Log("lucia: voice: audio port open failed 0x%08x", static_cast<unsigned>(e));
    g_slot.store(slot);
    g_request.fetch_add(1, std::memory_order_release);
}

void Stop() {
    g_slot.store(-1);
    g_request.fetch_add(1, std::memory_order_release);
}
}  // namespace voice

// ------------------------------------------------------------------ talking to Lucia through the controller mic
// The DualSense mute button is the talk button: the mic stays open in a small thread of ours; while the player
// is muted the PS5 delivers silence (and sceAudioInGetSilentState says so), so nothing is kept. Unmute ->
// a clip starts ("listening..." on screen); mute again -> the clip (16 kHz s16 mono WAV) is saved as
// /data/shvi/lucia/ptt<k>.wav and the count goes into the state, the bridge transcribes it and asks Lucia.
// libSceAudioIn is loaded in GTA but the SDK has no stub to link against, so the bridge passes the function
// addresses (resolved by the loader payload) with "MIC ON <user-fn> <open> <input> <close> <silent>".
namespace mic {
using UserFn = int (*)(int*);
using OpenFn = int (*)(int, unsigned, unsigned, unsigned, unsigned, unsigned);
using InputFn = int (*)(int, void*);
using CloseFn = int (*)(int);
using SilentFn = int (*)(int);
UserFn fUser = nullptr;
OpenFn fOpen = nullptr;
InputFn fInput = nullptr;
CloseFn fClose = nullptr;
SilentFn fSilent = nullptr;
std::atomic<bool> g_on{false}, g_running{false}, g_listening{false};
std::atomic<int> g_seq{0}, g_err{0};
constexpr int kRate = 16000, kGrain = 256, kMaxSamples = kRate * 30, kMinSamples = kRate * 3 / 10;

void Header(FILE* f, std::uint32_t samples) {
    std::uint8_t h[44] = {'R', 'I', 'F', 'F'};
    const std::uint32_t data = samples * 2, riff = 36 + data, rate = kRate, bps = kRate * 2, fmtlen = 16;
    const std::uint16_t pcm = 1, ch = 1, align = 2, bits = 16;
    std::memcpy(h + 4, &riff, 4); std::memcpy(h + 8, "WAVEfmt ", 8); std::memcpy(h + 16, &fmtlen, 4);
    std::memcpy(h + 20, &pcm, 2); std::memcpy(h + 22, &ch, 2); std::memcpy(h + 24, &rate, 4); std::memcpy(h + 28, &bps, 4);
    std::memcpy(h + 32, &align, 2); std::memcpy(h + 34, &bits, 2); std::memcpy(h + 36, "data", 4); std::memcpy(h + 40, &data, 4);
    std::fseek(f, 0, SEEK_SET);
    std::fwrite(h, 1, sizeof h, f);
}

void* Thread(void*) {
    int uid = 0;
    fUser(&uid);
    const int h = fOpen(uid, 0 /* VOICE */, 0, kGrain, kRate, 0 /* S16 mono */);
    if (h < 0) { g_err.store(h); g_running.store(false); return nullptr; }
    static std::int16_t g[kGrain];
    FILE* f = nullptr;
    std::uint32_t samples = 0;
    int zeroRun = 0;
    while (g_on.load()) {
        if (fInput(h, g) < 0) { usleep(20000); continue; }  // blocks ~16 ms per grain
        bool allZero = true;
        for (int k = 0; k < kGrain && allZero; ++k) allZero = g[k] == 0;
        zeroRun = allZero ? zeroRun + 1 : 0;
        const int st = fSilent ? fSilent(h) : 0;
        const bool muted = st > 0 || zeroRun >= 20;  // muted / no device, or ~0.3 s of digital silence
        if (!f) {
            if (muted || allZero) continue;
            f = std::fopen("/data/shvi/lucia/ptt.tmp", "wb");
            if (!f) continue;
            Header(f, 0);
            samples = 0;
            g_listening.store(true);
        }
        if (!muted) {
            std::fwrite(g, 2, kGrain, f);
            samples += kGrain;
        }
        if (muted || samples >= kMaxSamples) {
            Header(f, samples);
            std::fclose(f);
            f = nullptr;
            g_listening.store(false);
            if (samples >= kMinSamples) {
                const int k = g_seq.load() + 1;
                char path[48];
                std::snprintf(path, sizeof path, "/data/shvi/lucia/ptt%d.wav", k & 3);
                std::rename("/data/shvi/lucia/ptt.tmp", path);
                g_seq.store(k);
            }
            if (samples >= kMaxSamples) while (g_on.load() && !(fSilent && fSilent(h) > 0)) usleep(50000);  // wait for mute
        }
    }
    if (f) std::fclose(f);
    g_listening.store(false);
    fClose(h);
    g_running.store(false);
    return nullptr;
}

void Start(const std::string& args) {
    unsigned long long a[5] = {0};
    if (std::sscanf(args.c_str(), "%llx %llx %llx %llx %llx", &a[0], &a[1], &a[2], &a[3], &a[4]) != 5) return;
    for (auto v : a)
        if (v < 0x800000000ull || v > 0x8000000000ull) { Log("lucia: mic: bad function address"); return; }
    if (g_running.load()) return;
    fUser = reinterpret_cast<UserFn>(a[0]);
    fOpen = reinterpret_cast<OpenFn>(a[1]);
    fInput = reinterpret_cast<InputFn>(a[2]);
    fClose = reinterpret_cast<CloseFn>(a[3]);
    fSilent = reinterpret_cast<SilentFn>(a[4]);
    g_on.store(true);
    g_running.store(true);
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 64 * 1024);
    pthread_t t;
    const int rc = pthread_create(&t, &attr, &Thread, nullptr);
    pthread_attr_destroy(&attr);
    if (rc != 0) { g_running.store(false); Log("lucia: mic thread create failed rc=%d", rc); return; }
    pthread_detach(t);
    Log("lucia: controller mic on (mute button = talk)");
}
}  // namespace mic

// ------------------------------------------------------------------ link to the bridge (files, no sockets)
// Sockets inside the game process hung its script thread (2026-12-08), so the link is two small files in
// /data/shvi/lucia, moved by the PS5Upload helper on the bridge's behalf:
//   state.json  written by the mod (atomically: .tmp then rename) about once a second:
//               {"boot":N,"state":{...},"out":[[seq,"ASK ..."],...]}   (last 12 outgoing lines)
//   in.txt      written by the bridge: first line "HB <counter>", then "<seq> <command>" lines, seq increasing.
struct Link {
    static constexpr const char* kDir = "/data/shvi/lucia";
    static constexpr const char* kState = "/data/shvi/lucia/state.json";
    static constexpr const char* kStateTmp = "/data/shvi/lucia/state.json.tmp";
    static constexpr const char* kIn = "/data/shvi/lucia/in.txt";
    std::vector<std::pair<int, std::string>> out;
    int outSeq = 0;
    int boot = 0;
    long long lastIn = -1;
    std::string hb;
    int hbChangedAt = -1000000;
    int nextRead = 0;
    bool dirty = false;
    std::string state = "{}";

    bool Alive(int now) const { return now - hbChangedAt < 15000; }

    static std::string ReadSmall(const char* path) {
        std::string r;
        FILE* f = std::fopen(path, "rb");
        if (!f) return r;
        // in.txt holds the bridge's last 20 commands (Lucia's lines up to ~400 chars each): 4 KiB could cut off the
        // NEWEST ones at the end. Static (not stack): the mod runs on a small fiber stack.
        static char buf[32768];
        size_t n = std::fread(buf, 1, sizeof(buf), f);
        std::fclose(f);
        r.assign(buf, n);
        return r;
    }

    // Lines of in.txt with seq > lastIn go to `cmds`; the heartbeat updates hbChangedAt.
    void Parse(const std::string& text, int now, std::vector<std::string>* cmds) {
        size_t pos = 0;
        while (pos < text.size()) {
            size_t nl = text.find('\n', pos);
            if (nl == std::string::npos) nl = text.size();
            std::string l = text.substr(pos, nl - pos);
            pos = nl + 1;
            if (!l.empty() && l.back() == '\r') l.pop_back();
            if (l.rfind("HB ", 0) == 0) {
                if (l != hb) { hb = l; hbChangedAt = now; }
                continue;
            }
            char* e = nullptr;
            long long seq = std::strtoll(l.c_str(), &e, 10);
            if (!e || e == l.c_str() || *e != ' ' || seq <= lastIn) continue;
            lastIn = seq;
            if (cmds) cmds->push_back(std::string(e + 1));
        }
    }

    void Init(int now) {
        mkdir(kDir, 0777);
        boot = now ^ 0x2C9A41;
        Parse(ReadSmall(kIn), now, nullptr);  // whatever is already there is old: skip it
        hbChangedAt = -1000000;
        Log("lucia: file link ready in %s (skipping commands up to seq %lld)", kDir, lastIn);
    }

    void Send(const std::string& line) {
        out.emplace_back(++outSeq, line);
        if (out.size() > 12) out.erase(out.begin());
        dirty = true;
    }

    void SetState(const char* js) { state = js; dirty = true; }

    void Poll(int now, std::vector<std::string>& cmds) {
        if (now < nextRead) return;
        nextRead = now + 300;
        Parse(ReadSmall(kIn), now, &cmds);
    }

    void Flush() {
        if (!dirty) return;
        dirty = false;
        std::string j = "{\"boot\":" + std::to_string(boot) + ",\"state\":" + state + ",\"out\":[";
        for (size_t i = 0; i < out.size(); ++i) {
            if (i) j += ',';
            j += "[" + std::to_string(out[i].first) + ",\"";
            for (char c : out[i].second) {
                if (c == '"' || c == '\\') j += '\\';
                if (static_cast<unsigned char>(c) >= 0x20) j += c;
            }
            j += "\"]";
        }
        j += "]}\n";
        FILE* f = std::fopen(kStateTmp, "wb");
        if (!f) return;
        std::fwrite(j.data(), 1, j.size(), f);
        std::fclose(f);
        std::rename(kStateTmp, kState);
    }
};

// ------------------------------------------------------------------ dialogue box
struct Dialogue {
    std::string speaker;
    std::string text;
    int until = 0;       // game timer ms
    bool thinking = false;
    int thinkingSince = 0;
};

// Word wrap to a width in screen widths, measured with the menu font metrics.
std::vector<std::string> WrapWidth(const std::string& text, float maxW, float scale, const shvi::ui::Style& st) {
    std::vector<std::string> out;
    std::string line, word;
    auto fits = [&](const std::string& t) { return shvi::ui::TextWidth(t, scale, shvi::ui::font::Regular, st) <= maxW; };
    auto flush = [&] {
        if (word.empty()) return;
        std::string cand = line.empty() ? word : line + " " + word;
        if (!line.empty() && !fits(cand)) { out.push_back(line); line = word; }
        else line = cand;
        word.clear();
    };
    for (char c : text) {
        if (c == ' ' || c == '\n' || c == '\t') {
            flush();
            if (c == '\n' && !line.empty()) { out.push_back(line); line.clear(); }
        } else word.push_back(c);
    }
    flush();
    if (!line.empty()) out.push_back(line);
    return out;
}

// ------------------------------------------------------------------ companion (Phase 2)
struct Companion {
    std::uint32_t hash = 0;  // which story character
    Ref handle{};            // persistent-character handle
    Ref ped{};
    bool active = false;     // summoned
    bool following = true;   // FOLLOW 1 / STAY
    bool hiddenForDrive = false;
    int nextRetask = 0;
    int onFootSince = 0;
    int checkAt = 0;         // game timer of the follow-up visibility log
    bool mine = false;       // a ped this mod made (not a story character)
    bool adopted = false;    // the game's own Lucia (story character) we asked to follow: release, never delete
    Vec3 home{};
};

struct Settings {
    bool sendState = true;
    bool readWaypoint = true;
    bool invincibleCompanion = true;
    float textScale = 0.42f;
};

class Mod {
public:
    void Run();

private:
    Link link_;
    shvi::ui::Menu* menu_ = nullptr;
    unsigned frames_ = 0;
    void Crumb(const char* where) { if (frames_ <= 5) Log("lucia: frame %u %s", frames_, where); }
    Dialogue dlg_;
    Companion comp_;
    Settings set_;
    int blip_ = 0;
    bool blipOn_ = false;
    Vec3 blipAt_{};
    int nextState_ = 0;
    int now_ = 0;
    std::vector<std::string> radioNames_;
    int radioTarget_ = -1, radioTries_ = 0, radioNextAt_ = 0;
    // Pause/loading guard. The GPU overlay clones a live game texture the first time anything is drawn; doing
    // that in the pause menu cloned a menu texture that was freed on resume, and the game hung (2026-12-08).
    // The game timer stands still while paused or loading, so nothing is drawn until it has run for a while.
    int lastTimer_ = -1;
    int stillTicks_ = 0;
    int runningSince_ = 0;  // game-timer ms when it started advancing again
    bool drewOnce_ = false;
    bool Paused() const { return stillTicks_ >= 2; }
    // The CPU flip-buffer overlay (the only one in use: the GPU overlay never gets memory) is safe to draw
    // over the pause menu and map, so Lucia keeps talking while paused. Only the very first draw still waits
    // for 2 s of running gameplay after load.
    bool SafeToDraw() const { return drewOnce_ || (!Paused() && now_ - runningSince_ >= 2000); }
    // Real-time ms (keeps counting while the game is paused, unlike the game timer): drives the bridge link
    // and the dialogue box, so messages and the voice still arrive with the pause map open.
    int rt_ = 0;
    int hideUntil_ = 0;  // real-time ms: no dialogue box until then (HIDE <ms>)
    unsigned long long objCountAddr_ = 0;  // OBJWATCH: the objective hook's counter
    static int RealMs() {
        timespec ts{};
        clock_gettime(CLOCK_MONOTONIC, &ts);
        return static_cast<int>(static_cast<long long>(ts.tv_sec) * 1000 + ts.tv_nsec / 1000000);
    }
    Ref me_{};
    struct Probes { bool wp = false, perschar = false, spawn = false, group = false, follow = false, blip = false, chash = false, radio = false, research = false, status = false, adopt = false; } probe_;

    std::uint32_t PlayerCharacter() {
        Probe(probe_.chash, "VI_GET_PLAYER_CHARACTER_HASH");
        return std::uint32_t(A::VI_GET_PLAYER_CHARACTER_HASH(A::GET_PLAYER_INDEX()));
    }
    std::uint32_t CompanionHash() { return PlayerCharacter() == kPlayerLucia ? kPlayerJason : kPlayerLucia; }
    static const char* NameOf(std::uint32_t h) {
        return h == kPlayerLucia ? "Lucia" : h == kPlayerJason ? "Jason" : "Companion";
    }

    static bool OwnerReady() {
        const shvi_api* a = shvi::api();
        return !(a && SHVI_API_HAS(a, script_owner_tick) && a->script_owner_tick) || a->script_owner_tick() == SHVI_OK;
    }

    void Say(const std::string& speaker, const std::string& text) {
        dlg_.speaker = speaker;
        dlg_.text = text;
        dlg_.thinking = false;
        int ms = 3500 + int(text.size()) * 55;  // ~reading speed
        dlg_.until = rt_ + (ms > 16000 ? 16000 : ms);
    }

    void Ask(const std::string& q) {
        if (!link_.Alive(rt_)) {
            Say(NameOf(CompanionHash()), "(No bridge connected. Start the bridge on the Mac.)");
            return;
        }
        if (menu_) menu_->SetOpen(false);  // the reply shows in the compact box, never next to the menu
        link_.Send("ASK " + q);
        dlg_.thinking = true;
        dlg_.thinkingSince = rt_;
    }

    // ---- live game status for Lucia (all read-only): pause, story chapter (_HAS_FLOW_FLAG, raw id on PS5),
    // running script hashes (a mission shows up as its own script; ambient ones like realestate stop), weapon,
    // weather and vehicle model hashes (the bridge names them from the NativeDB tables).
    void StatusJson(char* out, std::size_t n, bool inVeh) {
        Probe(probe_.status, "status: _HAS_FLOW_FLAG/thread iterator/GET_CURRENT_PED_WEAPON/weather/vehicle model");
        static const std::uint64_t flowFlag = shvi::sdk::EngineHash("_0xD0D3FDB70A5FEE95");
        int chapterDone = 0;
        for (int c = 1; c <= 8; ++c) {
            char key[32];
            std::snprintf(key, sizeof key, "flowchapter%dcomplete", c);
            if (!shvi::invoke<bool>(flowFlag, static_cast<std::uint32_t>(shvi::sdk::EngineHash(key)))) break;
            chapterDone = c;
        }
        std::string scripts;
        A::SCRIPT_THREAD_ITERATOR_RESET();
        for (int i = 0; i < 64; ++i) {
            const int id = A::SCRIPT_THREAD_ITERATOR_GET_NEXT_THREAD_ID();
            if (id == 0) break;
            char h[16];
            std::snprintf(h, sizeof h, "%s\"%08x\"", scripts.empty() ? "" : ",", static_cast<unsigned>(A::_GET_HASH_OF_THREAD(id)));
            scripts += h;
        }
        std::uint64_t weapon = 0;
        A::GET_CURRENT_PED_WEAPON(me_, reinterpret_cast<std::uint64_t>(&weapon), 0, true);
        const unsigned wclass = A::IS_WEAPON_MELEE_WEAPON(static_cast<std::uint32_t>(weapon)) ? 1
                              : A::IS_WEAPON_PISTOL(static_cast<std::uint32_t>(weapon))      ? 2
                              : A::IS_WEAPON_A_GUN(static_cast<std::uint32_t>(weapon))       ? 3 : 0;
        const unsigned weather = A::GET_PREV_WEATHER_TYPE_HASH_NAME();
        unsigned veh = 0;
        if (inVeh) {
            const Ref v = A::GET_VEHICLE_PED_IS_USING(me_, false);
            if (Valid(v)) veh = A::GET_ENTITY_MODEL(v);
        }
        const unsigned long long objCount =
            objCountAddr_ ? *reinterpret_cast<const volatile unsigned long long*>(static_cast<std::uintptr_t>(objCountAddr_)) : 0;
        if (const int e = mic::g_err.exchange(0)) Log("lucia: mic open failed 0x%08x", static_cast<unsigned>(e));
        std::snprintf(out, n, "\"paused\":%s,\"chapter_done\":%d,\"scripts\":[%s],\"weapon\":\"%08x\",\"weapon_class\":%u,"
                      "\"weather\":\"%08x\",\"vehicle_model\":\"%08x\",\"mic\":%d,\"ptt\":%d,\"listening\":%s,\"obj_count\":%lld",
                      Paused() ? "true" : "false", chapterDone, scripts.c_str(), static_cast<unsigned>(weapon), wclass, weather, veh,
                      mic::g_running.load() ? 1 : 0, mic::g_seq.load(), mic::g_listening.load() ? "true" : "false",
                      objCountAddr_ ? static_cast<long long>(objCount) : -1LL);
    }

    // ---- read-only state probe (research: which game functions expose missions/progress)
    void RunProbe(const std::string& args) {
        FILE* f = std::fopen("/data/shvi/lucia/probe.tmp", "w");
        if (!f) return;
        Probe(probe_.research, "PROBE: GET_PED_MONEY/_HAS_PLAYER_GOT_MISSION_INVENTORY/_HAS_FLOW_FLAG/thread iterator");
        std::fprintf(f, "rt %d game %d paused %d\n", rt_, now_, Paused() ? 1 : 0);
        std::fprintf(f, "money %u\n", static_cast<unsigned>(A::GET_PED_MONEY(me_)));
        std::fprintf(f, "mission_inventory %d\n", A::_HAS_PLAYER_GOT_MISSION_INVENTORY() ? 1 : 0);
        // _HAS_FLOW_FLAG: the PS5 table only knows it by its raw id
        const std::uint64_t flowFlag = shvi::sdk::EngineHash("_0xD0D3FDB70A5FEE95");
        const char* q = args.c_str();
        int nflags = 0;
        while (*q && nflags < 200) {
            while (*q == ' ') ++q;
            if (!*q) break;
            char* end = nullptr;
            const unsigned long h = std::strtoul(q, &end, 16);
            if (end == q) break;
            q = end;
            const bool set = shvi::invoke<bool>(flowFlag, static_cast<std::uint32_t>(h));
            std::fprintf(f, "flag %08lx %d\n", h, set ? 1 : 0);
            ++nflags;
        }
        A::SCRIPT_THREAD_ITERATOR_RESET();
        int nthreads = 0;
        for (int i = 0; i < 400; ++i) {
            const int id = A::SCRIPT_THREAD_ITERATOR_GET_NEXT_THREAD_ID();
            if (id == 0) break;
            std::fprintf(f, "thread %d %08x\n", id, static_cast<unsigned>(A::_GET_HASH_OF_THREAD(id)));
            ++nthreads;
        }
        std::fprintf(f, "done flags %d threads %d\n", nflags, nthreads);
        std::fclose(f);
        std::rename("/data/shvi/lucia/probe.tmp", "/data/shvi/lucia/probe.txt");
        Log("lucia: probe done (%d flags, %d threads)", nflags, nthreads);
    }

    // ---- research: call one native by name with typed args, result -> /data/shvi/lucia/native.txt (appended).
    // "NATIVE <name> [arg...]": i:<int> u:<hex> f:<float> h:<text> (joaat) v:<x>,<y>,<z> (2 slots) s:<text> (char*)
    // blip (Lucia's marker id) me (player ped, 2 slots). Unknown or unbound names are refused (never called).
    // "MODS <name|0xhex>[!] ...": BLIP_ADD_MODIFIER on Lucia's marker per modifier; the result says whether the game
    // knows it; it is removed again unless the token ends in '!'.
    static std::uint32_t Joaat(const char* s) {
        std::uint32_t h = 0;
        for (; *s; ++s) {
            char c = *s;
            if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
            h += static_cast<unsigned char>(c); h += h << 10; h ^= h >> 6;
        }
        h += h << 3; h ^= h >> 11; h += h << 15;
        return h;
    }
    static std::vector<std::string> Tokens(const std::string& t) {
        std::vector<std::string> out; std::string cur;
        for (char c : t) { if (c == ' ') { if (!cur.empty()) out.push_back(cur), cur.clear(); } else cur += c; }
        if (!cur.empty()) out.push_back(cur);
        return out;
    }
    void NativeOut(const char* fmt, ...) {
        FILE* f = std::fopen("/data/shvi/lucia/native.txt", "a");
        if (!f) return;
        std::fprintf(f, "%d ", rt_);
        va_list ap; va_start(ap, fmt); std::vfprintf(f, fmt, ap); va_end(ap);
        std::fputc('\n', f);
        std::fclose(f);
    }
    void RunNative(const std::string& line) {
        const std::vector<std::string> tk = Tokens(line);
        if (tk.empty()) return;
        const shvi_api* a = shvi::api();
        const std::uint64_t h = shvi::sdk::EngineHash(tk[0].c_str());
        if (!shvi::native_exists(h)) { NativeOut("NATIVE %s: not bound, not called", tk[0].c_str()); return; }
        static char strs[4][160];
        int nstr = 0;
        std::uint64_t slots[16]; int n = 0;
        for (size_t i = 1; i < tk.size() && n < 15; ++i) {
            const std::string& t = tk[i];
            const char* v = t.size() > 2 ? t.c_str() + 2 : "";
            if (t == "blip") slots[n++] = std::uint32_t(blip_);
            else if (t == "me") { slots[n++] = me_.lo; slots[n++] = me_.hi; }
            else if (t.rfind("i:", 0) == 0) slots[n++] = static_cast<std::uint64_t>(std::strtoll(v, nullptr, 0));
            else if (t.rfind("u:", 0) == 0) slots[n++] = std::strtoull(v, nullptr, 16);
            else if (t.rfind("f:", 0) == 0) slots[n++] = shvi::to_slot(static_cast<float>(std::atof(v)));
            else if (t.rfind("h:", 0) == 0) slots[n++] = Joaat(v);
            else if (t.rfind("s:", 0) == 0 && nstr < 4) {
                std::snprintf(strs[nstr], sizeof strs[nstr], "%s", v);
                for (char* c = strs[nstr]; *c; ++c) if (*c == '_') *c = ' ';  // '_' = space in the command line
                slots[n++] = reinterpret_cast<std::uintptr_t>(strs[nstr++]);
            } else if (t.rfind("v:", 0) == 0) {
                Vec3 p{0, 0, 0, 0};
                std::sscanf(v, "%f,%f,%f", &p.x, &p.y, &p.z);
                slots[n++] = shvi::nativedb::detail::pack_xy(p); slots[n++] = shvi::to_slot(p.z);
            } else { NativeOut("NATIVE %s: bad arg '%s', not called", tk[0].c_str(), t.c_str()); return; }
        }
        a->native_init(h);
        for (int i = 0; i < n; ++i) a->native_push64(slots[i]);
        const std::uint64_t* r = a->native_call();
        float f0, f1, f2, f3;
        std::uint32_t w0 = std::uint32_t(r[0]), w1 = std::uint32_t(r[0] >> 32), w2 = std::uint32_t(r[1]), w3 = std::uint32_t(r[1] >> 32);
        std::memcpy(&f0, &w0, 4); std::memcpy(&f1, &w1, 4); std::memcpy(&f2, &w2, 4); std::memcpy(&f3, &w3, 4);
        NativeOut("NATIVE %s (%d slots) -> r0 %#llx r1 %#llx | i %d | f %.3f %.3f %.3f %.3f | blip %d", line.c_str(), n,
                  (unsigned long long)r[0], (unsigned long long)r[1], int(w0), f0, f1, f2, f3, blip_);
    }
    void RunMods(const std::string& line) {
        if (!blipOn_) { NativeOut("MODS: no marker placed"); return; }
        for (std::string t : Tokens(line)) {
            const bool keep = !t.empty() && t.back() == '!';
            if (keep) t.pop_back();
            const std::uint32_t h = t.rfind("0x", 0) == 0 ? std::uint32_t(std::strtoul(t.c_str(), nullptr, 16)) : Joaat(t.c_str());
            const bool ok = A::BLIP_ADD_MODIFIER(blip_, h);
            if (ok && !keep) A::BLIP_REMOVE_MODIFIER(blip_, h);
            NativeOut("MOD %s %08x -> %d%s", t.c_str(), h, ok ? 1 : 0, ok && keep ? " (kept)" : "");
        }
    }

    // ---- car radio (GTA VI exposes only: has-radio, current index, station name, count, skip forward, retuning)
    // GET_RADIO_STATION_NAME returns a pointer to a name string: read it only if it points inside GTA's own
    // image (base 0x400000, ~240 MiB), where its static strings live, so a bad value can't fault.
    static std::string RadioName(int idx) {
        const std::uint64_t p = shvi::invoke<std::uint64_t>(shvi::sdk::EngineHash("GET_RADIO_STATION_NAME"), idx);
        if (p < 0x400000ull || p >= 0xF000000ull) return {};
        const char* c = reinterpret_cast<const char*>(static_cast<std::uintptr_t>(p));
        std::string out;
        for (int i = 0; i < 40 && c[i]; ++i) {
            if (c[i] < 32 || c[i] > 126 || c[i] == '"' || c[i] == '\\') return {};
            out.push_back(c[i]);
        }
        return out;
    }
    void RadioJson(char* out, std::size_t n) {
        Probe(probe_.radio, "DOES_PLAYER_VEH_HAVE_RADIO/GET_PLAYER_RADIO_STATION_INDEX/GET_RADIO_STATION_NAME");
        const bool has = A::DOES_PLAYER_VEH_HAVE_RADIO();
        if (!has) { std::snprintf(out, n, "{\"has\":false}"); return; }
        const int idx = A::GET_PLAYER_RADIO_STATION_INDEX();
        int count = A::GET_NUM_UNLOCKED_RADIO_STATIONS();
        if (count < 0 || count > 40) count = 0;
        if (radioNames_.empty() && count > 0)  // station list once per session
            for (int i = 0; i < count; ++i) radioNames_.push_back(RadioName(i));
        std::string list;
        for (std::size_t i = 0; i < radioNames_.size(); ++i) {
            list += i ? ",\"" : "\"";
            list += radioNames_[i] + "\"";
        }
        const std::string cur = (idx >= 0 && idx < static_cast<int>(radioNames_.size())) ? radioNames_[idx] : std::string();
        std::snprintf(out, n, "{\"has\":true,\"index\":%d,\"name\":\"%s\",\"count\":%d,\"stations\":[%s]}", idx,
                      cur.c_str(), count, list.c_str());
    }
    // RADIO TO <i>: skip forward one station at a time (after each retune finishes) until index i, or give up.
    void TickRadio() {
        if (radioTarget_ < 0 || now_ < radioNextAt_) return;
        if (!A::IS_PED_IN_ANY_VEHICLE(me_, false, false, false) || radioTries_ <= 0) { radioTarget_ = -1; return; }
        if (A::IS_RADIO_RETUNING()) { radioNextAt_ = now_ + 150; return; }
        if (A::GET_PLAYER_RADIO_STATION_INDEX() == radioTarget_) { radioTarget_ = -1; return; }
        A::SKIP_RADIO_FORWARD();
        --radioTries_;
        radioNextAt_ = now_ + 400;
    }

    // ---- state snapshot
    void SendState() {
        Vec3 p = A::GET_ENTITY_COORDS(me_, false);
        float heading = A::GET_ENTITY_HEADING(me_);
        Vec3 fwd = A::GET_ENTITY_FORWARD_VECTOR(me_);
        float speed = A::GET_ENTITY_SPEED(me_);
        int wanted = A::GET_PLAYER_WANTED_LEVEL(me_);
        int health = A::GET_ENTITY_HEALTH(me_);
        bool inVeh = A::IS_PED_IN_ANY_VEHICLE(me_, false, false, false);
        int hh = A::GET_CLOCK_HOURS(), mm = A::GET_CLOCK_MINUTES();
        std::uint32_t who = PlayerCharacter();
        char wp[96] = "null";
        if (set_.readWaypoint) {
            Probe(probe_.wp, "IS_WAYPOINT_ACTIVE/_GET_WAYPOINT_COORDS");
            if (A::IS_WAYPOINT_ACTIVE()) {
                Vec3 w = A::_GET_WAYPOINT_COORDS();
                std::snprintf(wp, sizeof(wp), "[%.1f,%.1f,%.1f]", w.x, w.y, w.z);
            }
        }
        char bl[96] = "null";
        if (blipOn_) std::snprintf(bl, sizeof(bl), "[%.1f,%.1f,%.1f]", blipAt_.x, blipAt_.y, blipAt_.z);
        char fol[160] = "{\"active\":false}";
        if (comp_.active && Valid(comp_.ped) && A::DOES_ENTITY_EXIST(comp_.ped)) {
            Vec3 q = A::GET_ENTITY_COORDS(comp_.ped, false);
            float dx = q.x - p.x, dy = q.y - p.y, dz = q.z - p.z;
            std::snprintf(fol, sizeof(fol), "{\"active\":true,\"following\":%s,\"dist\":%.1f,\"hidden\":%s}",
                          comp_.following ? "true" : "false", std::sqrt(dx * dx + dy * dy + dz * dz),
                          comp_.hiddenForDrive ? "true" : "false");
        } else if (comp_.active) {
            std::snprintf(fol, sizeof(fol), "{\"active\":true,\"hidden\":%s}", comp_.hiddenForDrive ? "true" : "false");
        }
        char radio[1400] = "null";
        if (inVeh) RadioJson(radio, sizeof radio);
        char status[900];
        StatusJson(status, sizeof status, inVeh);
        char js[3600];
        std::snprintf(js, sizeof(js),
                      "{\"t\":%d,\"player\":\"%s\",\"companion\":\"%s\",\"pos\":[%.1f,%.1f,%.1f],\"heading_rad\":%.3f,\"fwd\":[%.3f,%.3f],"
                      "\"speed\":%.1f,\"wanted\":%d,\"health\":%d,\"in_vehicle\":%s,\"clock\":\"%02d:%02d\",\"waypoint\":%s,"
                      "\"blip\":%s,\"follower\":%s,\"radio\":%s,%s}",
                      now_, NameOf(who), NameOf(CompanionHash()), p.x, p.y, p.z, heading, fwd.x, fwd.y, speed, wanted, health,
                      inVeh ? "true" : "false", hh, mm, wp, bl, fol, radio, status);
        link_.SetState(js);
    }

    // ---- blips
    void ClearBlip() {
        if (!blipOn_) return;
        std::uint64_t b = std::uint32_t(blip_);
        A::REMOVE_BLIP(reinterpret_cast<std::uint64_t>(&b));
        blipOn_ = false;
    }
    void SetBlip(float x, float y, float z) {
        ClearBlip();
        Probe(probe_.blip, "BLIP_ADD_FOR_COORDS");
        Vec3 v{x, y, z, 0};
        blip_ = A::BLIP_ADD_FOR_COORDS(kBlipStyleObjective, v);
        if (!blip_) { Log("lucia: BLIP_ADD_FOR_COORDS returned 0"); return; }
        A::BLIP_ADD_MODIFIER(blip_, kBlipModPulse);
        blipOn_ = true;
        blipAt_ = v;
        Log("lucia: blip %d at %.1f %.1f %.1f", blip_, x, y, z);
    }

    // ---- companion
    Vec3 Behind(float dist) {
        Vec3 p = A::GET_ENTITY_COORDS(me_, false);
        Vec3 f = A::GET_ENTITY_FORWARD_VECTOR(me_);
        return Vec3{p.x - f.x * dist, p.y - f.y * dist, p.z, 0};
    }

    void LogPed(const char* when) {
        if (!Valid(comp_.ped)) { Log("lucia: [%s] companion ped: none", when); return; }
        Vec3 q = A::GET_ENTITY_COORDS(comp_.ped, false), p = A::GET_ENTITY_COORDS(me_, false);
        float dx = q.x - p.x, dy = q.y - p.y;
        Log("lucia: [%s] ped %llX:%llX exists %d visible %d alpha %d on-screen %d usable %d model 0x%08X at %.1f %.1f %.1f (%.1f m)",
            when, (unsigned long long)comp_.ped.lo, (unsigned long long)comp_.ped.hi, A::DOES_ENTITY_EXIST(comp_.ped) ? 1 : 0,
            A::IS_ENTITY_VISIBLE(comp_.ped) ? 1 : 0, A::GET_ENTITY_ALPHA(comp_.ped), A::IS_ENTITY_ON_SCREEN(comp_.ped) ? 1 : 0,
            A::VI_IS_PED_USABLE(comp_.ped, 0) ? 1 : 0, A::GET_ENTITY_MODEL(comp_.ped), q.x, q.y, q.z, std::sqrt(dx * dx + dy * dy));
    }

    // ---- the follower: a separate ped with Lucia's model, made through the game's own script wrapper
    // (module "native" func_018247, the route docs/TRAINER.md documents). Lucia's story character (the second
    // playable protagonist) is never touched: taking that one over killed the map and pause menu.
    static constexpr std::uint32_t kNativeModule = 0x48391B87u, kCreatePedWrapper = 0x18247u;
    static constexpr std::uint64_t kLuciaModelKey = 0x6B13B6B43F959856ull;  // 64-bit model key (low half 0x3F959856)

    static std::uint64_t ModelKeyOf(const Ref& r) {
        return shvi::invoke<std::uint64_t>(shvi::sdk::EngineHash("GET_ENTITY_MODEL"), r.lo, r.hi);
    }
    static bool ModelIsPed(std::uint64_t key) {
        return (shvi::invoke<std::uint64_t>(shvi::sdk::EngineHash("IS_MODEL_A_PED"), key) & 0xFF) != 0;
    }
    static std::uint64_t PackXY(const Vec3& v) { return shvi_f2u(v.x) | (shvi_f2u(v.y) << 32); }
    // The task is a script object the pin keeps alive: its state byte sits in the header word at -0x10
    // (3 = running, 5 = done) and the made entity at +0x28.
    static int TaskState(std::uint64_t task) {
        auto w = *reinterpret_cast<const volatile std::uint64_t*>(static_cast<std::uintptr_t>(task - 0x10));
        return int((w >> 16) & 0xFF);
    }
    static Ref TaskResult(std::uint64_t task) {
        auto p = reinterpret_cast<const volatile std::uint64_t*>(static_cast<std::uintptr_t>(task + 0x28));
        return Ref{p[0], p[1]};
    }

    struct Spawn {
        bool active = false;
        std::uint64_t task = 0, pin = 0;
        int tries = 0, started = 0, nextTry = 0, reqAt = 0, dumps = 0;
    } sp_;

    void EndSpawnTask() {
        if (sp_.pin) shvi::script_object_unpin(sp_.pin);
        sp_.pin = 0;
        sp_.task = 0;
    }
    void SpawnFailed(const char* why) {
        Log("lucia: spawn failed: %s", why);
        EndSpawnTask();
        sp_ = Spawn{};
        comp_ = Companion{};
        Say("Lucia", "(I couldn't get there this time. Try again in a moment.)");
        link_.Send("EVT companion_spawn_failed");
    }

    // One creation request. Called again on later ticks while the engine refuses (no owning script yet).
    void RequestPed() {
        Vec3 p = Behind(2.0f);
        std::uint64_t a[13] = {};
        a[0] = kLuciaModelKey;
        a[1] = PackXY(p);
        a[2] = shvi_f2u(p.z);
        a[3] = shvi_f2u(A::GET_ENTITY_HEADING(me_));
        a[6] = 1;   // the flags a shipped script passes (TRAINER.md runs 13+)
        a[10] = 1;
        std::uint64_t task = 0;
        int rc = shvi::script_function_call(kNativeModule, kCreatePedWrapper, a, 13, &task, 1);
        ++sp_.tries;
        if (sp_.tries == 1 || rc != SHVI_OK) Log("lucia: ped request try %d -> rc %d task 0x%llX", sp_.tries, rc, (unsigned long long)task);
        if (rc != SHVI_OK || !task) { sp_.nextTry = now_ + 100; return; }
        std::uint64_t pin = 0;
        int prc = shvi::script_object_pin(task, &pin);
        if (prc != SHVI_OK) { Log("lucia: task pin failed (%d)", prc); sp_.nextTry = now_ + 100; return; }
        sp_.task = task;
        sp_.pin = pin;
        sp_.reqAt = now_;
        sp_.dumps = 0;
        DumpTask("at return");
    }

    void StepSpawn() {
        if (!sp_.active) return;
        if (now_ - sp_.started > 8000) { SpawnFailed("no ped after 8 s"); return; }
        if (!sp_.task) {
            if (now_ < sp_.nextTry) return;
            if (sp_.tries >= 30) { SpawnFailed("engine refused 30 times"); return; }
            RequestPed();
            return;
        }
        static const int kDumpAt[] = {200, 1000, 3000, 6000};
        if (sp_.dumps < 4 && now_ - sp_.reqAt >= kDumpAt[sp_.dumps]) {
            char w[24];
            std::snprintf(w, sizeof w, "+%d ms", kDumpAt[sp_.dumps]);
            ++sp_.dumps;
            DumpTask(w);
        }
        int st = TaskState(sp_.task);
        if (st != 5) return;  // still running
        Ref made = TaskResult(sp_.task);
        EndSpawnTask();
        if (!Valid(made) || !A::DOES_ENTITY_EXIST(made)) {  // refused at once: ask again on a later tick
            sp_.nextTry = now_ + 100;
            if (sp_.tries == 1 || sp_.tries % 10 == 0) Log("lucia: creation refused (try %d), retrying", sp_.tries);
            return;
        }
        sp_ = Spawn{};
        comp_.ped = made;
        comp_.active = true;
        comp_.following = true;
        comp_.mine = true;
        A::SET_ENTITY_AS_MISSION_ENTITY(made, true, true);  // keep the population code from cleaning her up
        if (set_.invincibleCompanion) A::SET_ENTITY_INVINCIBLE(made, true);
        A::SET_BLOCKING_OF_NON_TEMPORARY_EVENTS(made, true);
        A::SET_PED_KEEP_TASK(made, true);
        Log("lucia: companion ped made (model 0x%llX)", (unsigned long long)ModelKeyOf(made));
        LogPed("after spawn");
        comp_.checkAt = now_ + 3000;
        comp_.nextRetask = 0;
        link_.Send("EVT companion_spawned Lucia");
    }

    // ---- diagnostics: did Options / the touchpad open the game's menu?
    int optSeen_ = 0, padSeen_ = 0, checkAtFrame_ = 0, timerAtPress_ = 0;
    const char* pressWhat_ = "";
    void StepPauseCheck() {
        int o = g_optPress.load(), t = g_padPress.load();
        if (o != optSeen_ || t != padSeen_) {
            pressWhat_ = o != optSeen_ ? "Options" : "touchpad";
            optSeen_ = o;
            padSeen_ = t;
            timerAtPress_ = now_;
            checkAtFrame_ = frames_ + 45;
            Log("lucia: [check] %s pressed (timer %d, host script 0x%08X, lucia menu %s, companion %s, spawn %s)", pressWhat_,
                now_, (unsigned)A::GET_HASH_OF_THIS_SCRIPT_NAME(), menu_ && menu_->IsOpen() ? "open" : "closed",
                comp_.active ? "out" : "none", sp_.active ? "pending" : "idle");
        }
        if (checkAtFrame_ && frames_ >= checkAtFrame_) {
            checkAtFrame_ = 0;
            bool paused = now_ - timerAtPress_ < 400;
            Log("lucia: [check] after %s: %s (timer %d -> %d over 45 frames)", pressWhat_,
                paused ? "game PAUSED - its menu opened" : "game still RUNNING - its menu did not open", timerAtPress_, now_);
        }
    }
    void DumpTask(const char* when) {
        if (!sp_.task) return;
        auto q = reinterpret_cast<const volatile std::uint64_t*>(static_cast<std::uintptr_t>(sp_.task - 0x20));
        Log("lucia: task %s: %llX %llX %llX %llX | %llX %llX %llX %llX | %llX %llX %llX %llX", when,
            (unsigned long long)q[0], (unsigned long long)q[1], (unsigned long long)q[2], (unsigned long long)q[3],
            (unsigned long long)q[4], (unsigned long long)q[5], (unsigned long long)q[6], (unsigned long long)q[7],
            (unsigned long long)q[8], (unsigned long long)q[9], (unsigned long long)q[10], (unsigned long long)q[11]);
    }

    void Summon() {
        if (comp_.active && Valid(comp_.ped) && A::DOES_ENTITY_EXIST(comp_.ped)) {
            A::SET_ENTITY_COORDS(comp_.ped, Behind(2.0f), false, false, false, false, -1.0f);
            comp_.following = true;
            comp_.nextRetask = 0;
            comp_.checkAt = now_ + 3000;
            LogPed("come again");
            return;
        }
        if (sp_.active) return;  // already on her way
        if (PlayerCharacter() == kPlayerLucia) {
            Log("lucia: playing as Lucia (model 0x%llX): no Jason companion model yet", (unsigned long long)ModelKeyOf(me_));
            Say("Jason", "(The in-person companion only works while you play as Jason for now.)");
            return;
        }
        if (!ModelIsPed(kLuciaModelKey)) { Log("lucia: model key 0x%llX is not a ped model", (unsigned long long)kLuciaModelKey); SpawnFailed("model"); return; }
        Log("lucia: player model 0x%llX; requesting a Lucia ped (host script 0x%08X)", (unsigned long long)ModelKeyOf(me_),
            (unsigned)A::GET_HASH_OF_THIS_SCRIPT_NAME());
        comp_ = Companion{};
        comp_.hash = kPlayerLucia;
        sp_ = Spawn{};
        sp_.active = true;
        sp_.started = now_;
        Say("Lucia", "(On my way.)");
    }

    // ---- the game's own Lucia, when the story has her next to the player (no spawning)
    // Returns the nearest ped with Lucia's model (not the player), or a null ref; *dist / *mission describe it.
    Ref FindStoryLucia(float* dist, bool* mission) {
        static shvi_entity_ref buf[512];
        const int n = shvi::world_get_all(SHVI_ENTITY_PED, buf, 512);
        Ref best{};
        float bestD = 1e9f;
        if (n <= 0) return best;
        const Vec3 p = A::GET_ENTITY_COORDS(me_, false);
        for (int i = 0; i < n && i < 512; ++i) {
            const Ref r = buf[i];
            if (!Valid(r) || (r.lo == me_.lo && r.hi == me_.hi)) continue;
            if (ModelKeyOf(r) != kLuciaModelKey) continue;
            const Vec3 q = A::GET_ENTITY_COORDS(r, false);
            const float dx = q.x - p.x, dy = q.y - p.y, d = std::sqrt(dx * dx + dy * dy);
            if (d < bestD) { bestD = d; best = r; }
        }
        if (Valid(best)) {
            *dist = bestD;
            *mission = A::IS_ENTITY_A_MISSION_ENTITY(best);
        }
        return best;
    }
    void LuciaCommand(const std::string& what) {
        Probe(probe_.adopt, "LUCIA FIND/FOLLOW: world_get_all + GET_ENTITY_MODEL + IS_ENTITY_A_MISSION_ENTITY");
        float d = 0;
        bool mission = false;
        if (what == "STOP") {
            if (comp_.adopted && Valid(comp_.ped) && A::DOES_ENTITY_EXIST(comp_.ped)) A::CLEAR_PED_TASKS(comp_.ped, false, false);
            if (comp_.adopted) comp_ = Companion{};
            link_.Send("EVT lucia_released");
            return;
        }
        const Ref l = FindStoryLucia(&d, &mission);
        if (!Valid(l)) { link_.Send("EVT lucia_not_found"); Log("lucia: no Lucia ped near the player"); return; }
        char ev[96];
        std::snprintf(ev, sizeof ev, "EVT lucia_found dist=%.1f mission=%d", d, mission ? 1 : 0);
        link_.Send(ev);
        Log("lucia: story Lucia found %.1f m away (mission entity %d)", d, mission ? 1 : 0);
        if (what != "FOLLOW") return;
        if (comp_.active && !comp_.adopted) Dismiss();  // never two Lucias
        comp_ = Companion{};
        comp_.hash = kPlayerLucia;
        comp_.ped = l;
        comp_.active = true;
        comp_.adopted = true;
        comp_.following = true;
        comp_.nextRetask = 0;
        comp_.home = A::GET_ENTITY_COORDS(l, false);
        link_.Send("EVT lucia_following");
    }

    void RespawnFresh() {
        Dismiss();
        Summon();
    }

    void Dismiss() {
        if (sp_.active) { EndSpawnTask(); sp_ = Spawn{}; }
        if (!comp_.active) return;
        if (comp_.adopted) {  // the game's own Lucia: hand her back, never delete her
            if (Valid(comp_.ped) && A::DOES_ENTITY_EXIST(comp_.ped)) A::CLEAR_PED_TASKS(comp_.ped, false, false);
            comp_ = Companion{};
            link_.Send("EVT lucia_released");
            return;
        }
        if (Valid(comp_.ped) && A::DOES_ENTITY_EXIST(comp_.ped)) {
            A::CLEAR_PED_TASKS(comp_.ped, false, false);
            A::SET_ENTITY_AS_MISSION_ENTITY(comp_.ped, true, true);
            Ref r = comp_.ped;
            A::DELETE_PED(shvi_p2u(&r));
            if (A::DOES_ENTITY_EXIST(comp_.ped)) {  // could not delete: hide her instead
                Log("lucia: DELETE_PED left the ped; hiding it");
                A::SET_ENTITY_VISIBLE(comp_.ped, false);
                A::SET_ENTITY_COORDS(comp_.ped, Vec3{comp_.home.x, comp_.home.y, comp_.home.z - 50.0f, 0}, false, false, false, false, -1.0f);
            }
        }
        comp_ = Companion{};
        link_.Send("EVT companion_dismissed");
    }

    void TickCompanion() {
        StepSpawn();
        if (!comp_.active) return;
        if (!Valid(comp_.ped) || !A::DOES_ENTITY_EXIST(comp_.ped)) {
            Log("lucia: companion ped is gone");
            comp_ = Companion{};
            link_.Send("EVT companion_dismissed");
            return;
        }
        if (A::IS_PED_DEAD_OR_DYING(comp_.ped, true)) { Dismiss(); return; }
        if (comp_.checkAt && now_ >= comp_.checkAt) {
            comp_.checkAt = 0;
            LogPed("3 s later");
            comp_.home = A::GET_ENTITY_COORDS(comp_.ped, false);
        }
        if (!comp_.following || now_ < comp_.nextRetask) return;
        comp_.nextRetask = now_ + 2500;
        bool inVeh = A::IS_PED_IN_ANY_VEHICLE(me_, false, false, false);
        if (inVeh) return;  // she waits while the player drives; catches up on foot
        Vec3 p = A::GET_ENTITY_COORDS(me_, false), q = A::GET_ENTITY_COORDS(comp_.ped, false);
        float dx = q.x - p.x, dy = q.y - p.y, d = std::sqrt(dx * dx + dy * dy);
        if (d > 70.0f) {
            if (comp_.adopted) { Dismiss(); return; }  // the story moved her away: let the game have her back
            A::SET_ENTITY_COORDS(comp_.ped, Behind(3.0f), false, false, false, false, -1.0f);
            return;
        }
        if (d > 3.5f) {
            Probe(probe_.follow, "TASK_FOLLOW_TO_OFFSET_OF_ENTITY");
            float speed = d > 15.0f ? 3.0f : 2.0f;  // run when far behind
            A::TASK_FOLLOW_TO_OFFSET_OF_ENTITY(comp_.ped, me_, Vec3{-1.2f, -1.5f, 0.0f, 0}, speed, -1, 1.5f, true, false,
                                               false, false, false);
        }
    }

    // ---- bridge commands
    void Handle(const std::string& l) {
        auto arg = [&](size_t n) { return l.size() > n ? l.substr(n) : std::string(); };
        if (l.rfind("SAY ", 0) == 0) {
            std::string rest = arg(4);
            size_t bar = rest.find('|');
            if (bar == std::string::npos) Say(NameOf(CompanionHash()), rest);
            else Say(rest.substr(0, bar), rest.substr(bar + 1));
        } else if (l.rfind("THINK", 0) == 0) {
            dlg_.thinking = true;
            dlg_.thinkingSince = rt_;
        } else if (l.rfind("BLIP ", 0) == 0) {
            float x = 0, y = 0, z = 0;
            if (std::sscanf(l.c_str() + 5, "%f %f %f", &x, &y, &z) >= 2) SetBlip(x, y, z);
        } else if (l == "CLEARBLIP") {
            ClearBlip();
        } else if (l.rfind("FOLLOW", 0) == 0) {
            bool on = l.size() < 8 || l[7] != '0';
            if (on && !comp_.active) Summon();
            comp_.following = on;
            comp_.nextRetask = 0;
            if (!on && comp_.active && Valid(comp_.ped)) A::TASK_STAND_STILL(comp_.ped, -1);
        } else if (l == "STAY") {
            comp_.following = false;
            if (comp_.active && Valid(comp_.ped)) A::TASK_STAND_STILL(comp_.ped, -1);
        } else if (l == "COME") {
            Summon();
        } else if (l == "RESPAWN") {
            RespawnFresh();
        } else if (l == "DISMISS") {
            Dismiss();
        } else if (l.rfind("VOICE ", 0) == 0) {
            voice::Play(std::atoi(l.c_str() + 6));
            if (!dlg_.text.empty() && dlg_.until < rt_ + 5000) dlg_.until = rt_ + 5000;  // covers the audio start
        } else if (l.rfind("RADIO NEXT", 0) == 0) {
            if (A::IS_PED_IN_ANY_VEHICLE(me_, false, false, false)) A::SKIP_RADIO_FORWARD();
        } else if (l.rfind("RADIO TO ", 0) == 0) {
            radioTarget_ = std::atoi(l.c_str() + 9);
            radioTries_ = radioNames_.empty() ? 30 : static_cast<int>(radioNames_.size()) + 1;
            radioNextAt_ = 0;
        } else if (l.rfind("PROBE", 0) == 0) {
            // "PROBE [hexhash ...]": read-only game-state probe for Lucia's knowledge (results ->
            // /data/shvi/lucia/probe.txt): cash, mission-inventory flag, _HAS_FLOW_FLAG for each given flag
            // hash, and every running script thread's hash.
            RunProbe(l.size() > 5 ? l.substr(5) : std::string());
        } else if (l.rfind("LUCIA ", 0) == 0) {
            LuciaCommand(l.substr(6));
        } else if (l.rfind("MIC ON ", 0) == 0) {
            mic::Start(l.substr(7));
        } else if (l == "MIC OFF") {
            mic::g_on.store(false);
        } else if (l.rfind("OBJWATCH ", 0) == 0) {
            // the objective hook's call counter (in the code cave inside GTA's image, always mapped): report it
            // in the state so the bridge knows the moment a new mission objective is shown
            const unsigned long long a = std::strtoull(l.c_str() + 9, nullptr, 16);
            objCountAddr_ = (a >= 0x400000ull && a < 0xF000000ull && (a & 7) == 0) ? a : 0;
            Log("lucia: objective watch at %#llx", objCountAddr_);
        } else if (l.rfind("HIDE ", 0) == 0) {
            const int ms = std::atoi(l.c_str() + 5);
            hideUntil_ = rt_ + (ms < 0 ? 0 : ms > 10000 ? 10000 : ms);
        } else if (l.rfind("NATIVE ", 0) == 0) {
            RunNative(l.substr(7));
        } else if (l.rfind("MODS ", 0) == 0) {
            RunMods(l.substr(5));
        } else if (l == "HUSH") {
            voice::Stop();
        } else if (l == "PING") {
            link_.Send("PONG");
        } else {
            Log("lucia: unknown command '%.60s'", l.c_str());
        }
    }

    // ---- drawing
    // The GPU overlay rasterizes the bounding box of everything drawn into one 1024-wide texture and stretches it
    // back up: keep that box small (no far-apart pieces) or everything turns soft. With the menu open the
    // dialogue sits right under it in the same column; on its own it is a compact box at the bottom centre.
    void Draw(shvi::vi::EngineBackend& be, bool menuOpen, float menuBottom, const shvi::ui::Style& st) {
        using namespace shvi::ui;
        if (dlg_.thinking && rt_ - dlg_.thinkingSince > 30000) dlg_.thinking = false;
        // keep her line on screen while her voice plays, and 2.5 s after it ends
        if (voice::g_speaking.load() && !dlg_.text.empty() && dlg_.until < rt_ + 2500) dlg_.until = rt_ + 2500;
        bool talk = rt_ < dlg_.until && !dlg_.text.empty();
        const bool listening = mic::g_listening.load();
        if (listening) talk = false;  // the player is talking: show that instead of her last line
        if (!talk && !dlg_.thinking && !listening) return;
        if (rt_ < hideUntil_) return;  // HIDE: off screen while the bridge snapshots the TV
        // GTA VI-styled lower-third: a centered dark card with neon pink+cyan edges (the Vice City duo), a
        // Bahnschrift speaker name, and drop-shadowed text so it stays legible over any scene.
        const float scale = set_.textScale < 0.46f ? 0.46f : set_.textScale;  // readability floor
        const float nameScale = scale * 1.04f;
        const float lineH = scale * st.textHeight * 1.24f, pad = 0.015f;
        // Compact subtitle layout when the menu is closed: the name sits INLINE on the first row (no separate
        // name row) and the panel shrinks to the text. Every pixel of the opaque panel is repainted after each
        // game frame, so a smaller panel = a shorter paint = less time on screen without it (= less flicker).
        const bool inl = !menuOpen;
        const std::string who = talk ? dlg_.speaker : NameOf(CompanionHash());
        // 0.88: the SDK width table under-measures the PS5 rasterizer's baked font (~5%, seen as the first line
        // spilling past the panel's right edge), so measure/wrap with a safety margin.
        const float nameW = inl ? shvi::ui::TextWidth(who, nameScale, font::Display, st) / 0.88f + 0.010f : 0.f;
        const float maxW = menuOpen ? st.width : 0.52f;
        std::vector<std::string> lines;
        if (talk) {
            lines = WrapWidth(dlg_.text, (maxW - 2 * pad - 0.006f - nameW) * 0.88f, scale, st);
            if (lines.size() > 8) { lines.resize(8); lines.back() += " ..."; }
        } else {
            lines.push_back(listening ? "listening..." : "thinking...");  // static: every change re-rasters
        }
        float textW = 0.f;
        for (const std::string& l : lines) textW = std::max(textW, shvi::ui::TextWidth(l, scale, font::Regular, st) / 0.88f);
        const float w = inl ? std::min(maxW, 2 * pad + 0.010f + nameW + textW) : maxW;
        const float x = menuOpen ? st.x : 0.5f - w * 0.5f;  // centered when the menu is closed
        const float padY = inl ? 0.010f : pad;
        const float nameH = inl ? 0.f : nameScale * st.textHeight * 1.34f;
        const float h = padY * 2 + nameH + lineH * float(lines.size());
        const float y = menuOpen ? menuBottom + 0.010f : 0.90f - h;

        // Text sits on the opaque dark panel, so it needs no drop shadow (a shadow would be invisible there and
        // double the per-glyph read-back cost on the PS5 CPU overlay).
        auto glyph = [&](float gx, float gy, float gs, int gf, Color gc, const std::string& s) {
            DrawCmd t; t.kind = DrawCmd::Text; t.font = gf; t.scale = gs; t.align = Align::Left;
            t.x = gx; t.y = gy; t.color = gc; t.text = s; be.Draw(t);
        };

        DrawCmd bg; bg.kind = DrawCmd::Rect; bg.x = x; bg.y = y; bg.w = w; bg.h = h;
        {
            // Snap the panel to the PS5 4K scan-out's 4x8-pixel blocks: the CPU overlay then copies whole blocks
            // with no read-back from (uncached) video memory. Harmless at other resolutions.
            auto snap = [](float v, float px, float step) { return std::round(v * px / step) * step / px; };
            const float sx0 = snap(x, 3840.f, 4.f), sx1 = snap(x + w, 3840.f, 4.f);
            const float sy0 = snap(y, 2160.f, 8.f), sy1 = snap(y + h, 2160.f, 8.f);
            bg.x = sx0, bg.y = sy0, bg.w = sx1 - sx0, bg.h = sy1 - sy0;
        }
        // Fully opaque on purpose: the PS5 CPU overlay writes into GTA's scan-out buffer, and any alpha < 255
        // forces a read-back of every pixel from video memory (very slow), so the draw lost the race with the
        // display and flickered. Opaque = pure writes, and every redraw lands identically on a fresh panel.
        bg.color = {10, 12, 20, 255}; be.Draw(bg);                                 // dark panel, high contrast
        DrawCmd topln = bg; topln.h = 0.0016f; topln.color = {37, 39, 46, 255}; be.Draw(topln);    // top highlight (pre-blended)
        DrawCmd bar = bg; bar.w = 0.0035f; bar.color = {236, 72, 153, 255}; be.Draw(bar);           // left neon (magenta)
        DrawCmd under = bg; under.y = bg.y + bg.h - 0.0024f; under.h = 0.0024f;
        under.color = {34, 211, 238, 255}; be.Draw(under);                        // bottom neon (cyan)

        const float tx = x + pad + 0.005f;
        glyph(tx, y + padY, nameScale, font::Display, Color{244, 114, 182, 255}, who);
        for (size_t i = 0; i < lines.size(); ++i) {
            Color col = talk ? Color{248, 248, 250, 255} : Color{205, 205, 215, 255};
            glyph(tx + nameW, y + padY + nameH + lineH * float(i), scale, font::Regular, col, lines[i]);
        }
    }
};

void Mod::Run() {
    using namespace shvi;
    ui::Style style;
    style.header = {190, 40, 120, 235};
    ui::Menu menu("LUCIA");
    menu_ = &menu;
    ui::Page& ask = menu.AddPage("ASK LUCIA");
    ui::Page& comp = menu.AddPage("COMPANION");
    ui::Page& opts = menu.AddPage("SETTINGS");
    menu.Root()
        .Submenu("Ask Lucia", ask)
        .Submenu("Companion (follow me)", comp)
        .Button("Remember this spot", [this] {
            if (link_.Alive(rt_)) link_.Send("ASK [remember this spot]");
            else Say("Lucia", "(No bridge connected.)");
        })
        .Button("Clear marker", [this] { ClearBlip(); link_.Send("EVT blip_cleared"); })
        .Submenu("Settings", opts);
    ask.Button("Where should I go next?", [this] { Ask("Where should I go next?"); })
        .Button("Guide me to my waypoint", [this] { Ask("Guide me to my map waypoint."); })
        .Button("Where am I?", [this] { Ask("Where am I right now?"); })
        .Button("How do I lose the cops?", [this] { Ask("I've got cops on me. How do I lose them?"); })
        .Button("Take me to a saved spot", [this] { Ask("Take me to the nearest place you remember."); })
        .Button("Any advice?", [this] { Ask("Any advice for what I'm doing right now?"); })
        .Button("Talk to me", [this] { Ask("Just talk to me for a bit."); })
        .Button("Repeat that", [this] { dlg_.until = rt_ + 8000; if (menu_) menu_->SetOpen(false); });
    comp.Button("Come here / follow me", [this] { Summon(); if (menu_) menu_->SetOpen(false); })
        .Button("Respawn fresh (if you can't see her)", [this] { RespawnFresh(); if (menu_) menu_->SetOpen(false); })
        .Button("Log companion status", [this] { LogPed("menu"); })
        .Button("Wait here", [this] { Handle("STAY"); })
        .Button("Follow me again", [this] { Handle("FOLLOW 1"); })
        .Button("Go home (dismiss)", [this] { Dismiss(); })
        .Toggle("Companion can't be hurt", &set_.invincibleCompanion);
    opts.Toggle("Send game state to bridge", &set_.sendState)
        .Toggle("Read map waypoint", &set_.readWaypoint)
        .Float("Dialogue text size", &set_.textScale, 0.30f, 0.60f, 0.02f);

    vi::EngineBackend backend;
    Log("lucia: companion v%d started; L1+R3 (F4) opens the menu", kVersion);
    std::vector<std::string> lines;
    rt_ = RealMs();
    link_.Init(rt_);
    int nextAlive = 0, prevRt = rt_;
    for (;;) {
        ++frames_;
        Crumb("begin");
        now_ = A::GET_GAME_TIMER();
        rt_ = RealMs();
        if (now_ >= nextAlive) { nextAlive = now_ + 60000; Log("lucia: alive, game timer %d", now_); }
        if (now_ == lastTimer_) {
            if (++stillTicks_ == 2 && menu.IsOpen()) menu.SetOpen(false);
        } else {
            if (lastTimer_ < 0 || stillTicks_ >= 2) runningSince_ = now_;
            stillTicks_ = 0;
        }
        lastTimer_ = now_;
        me_ = A::PLAYER_PED_ID();
        for (ui::Action a; (a = g_input.Pop()) != ui::Action::None;) {
            if (SafeToDraw()) menu.Handle(a);  // no menu while paused or loading
        }
        if (menu.IsOpen()) vi::DisableMenuControls();

        StepPauseCheck();
        lines.clear();
        Crumb("link poll");
        link_.Poll(rt_, lines);
        for (const auto& l : lines) Handle(l);

        if (Valid(me_)) {
            if (set_.sendState && rt_ >= nextState_) {  // real time: state stays fresh while paused too
                nextState_ = rt_ + 1000;
                Crumb("state");
                SendState();
            }
            Crumb("companion");
            TickCompanion();
            TickRadio();
        }
        Crumb("flush");
        link_.Flush();
        if (SafeToDraw()) {
            style.rootCaption = link_.Alive(rt_) ? "MAIN MENU  -  BRIDGE ONLINE" : "MAIN MENU  -  BRIDGE OFFLINE";
            ui::DrawList ml = menu.Layout(style);
            float bottom = style.y;
            for (const auto& c : ml) if (c.kind == ui::DrawCmd::Rect) bottom = std::max(bottom, c.y + c.h);
            ui::Submit(backend, ml);
            // One thing on screen at a time keeps the overlay's texture sharp: while the menu is open the
            // dialogue waits (its timer is held) and comes back when the menu closes.
            if (menu.IsOpen()) { if (rt_ < dlg_.until) dlg_.until += rt_ - prevRt; }
            else Draw(backend, false, bottom, style);
            if (!drewOnce_ && (menu.IsOpen() || rt_ < dlg_.until || dlg_.thinking)) {
                drewOnce_ = true;
                Log("lucia: first on-screen draw (game running %d ms since resume)", now_ - runningSince_);
            }
        }
        prevRt = rt_;
        Crumb("wait");
        wait(0);
    }
}

Mod g_mod;

// Diagnostics: the runtime reports Options as Escape and the touchpad as Tab. The script loop logs each press
// and whether the game paused (its timer stood still) 1.5 s later, so a log shows where the menus stop opening.
std::atomic<int> g_optPress{0}, g_padPress{0};
void OnKeyDiag(std::uint32_t key, int isDown, void* user) {
    if (isDown && key == 0x1B) g_optPress.fetch_add(1);
    if (isDown && key == 0x09) g_padPress.fetch_add(1);
    shvi::ui::InputQueue::OnKey(key, isDown, user);
}

void ScriptMain(void*) { g_mod.Run(); }

}  // namespace

extern "C" SHVI_PLUGIN_EXPORT int shvi_plugin_load(const shvi_api* a) {
    if (!shvi_api_compatible(a)) return SHVI_E_ABI_MISMATCH;
    shvi::api() = a;
    int rc = a->keyboard_register(&OnKeyDiag, &g_input);
    if (rc != SHVI_OK) return rc;
    return a->script_register(SHVI_THIS_MODULE, ScriptMain, nullptr);
}
