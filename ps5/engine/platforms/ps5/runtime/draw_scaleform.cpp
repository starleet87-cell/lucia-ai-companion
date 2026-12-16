// PS5 Scaleform/GFx menu backend (see draw_scaleform.h).
//
// The portable half is BuildHtmlText and BuildScaleformScene. It turns a draw::Frame into GFx operations.
// It is host-tested. The PS5 half is the GameGfxBackend and the shvi_ps5_runtime_draw_scaleform entry. It
// marshals those operations into GTA VI's GFx HUD API through the addresses in the control-page profile.
// Its GFx::Value ABI constants are the documented GFx 4 layout. They are flagged for on-console
// confirmation. On every non-PS5 build the entry is inert (returns 0), so the dry run and tests link.
#include "draw_scaleform.h"

#include "game_profile.h"
#include "runtime.h"

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>

namespace shvi::ps5 {
namespace {

// Clamp a normalised colour channel (0..255) out of 0xRRGGBBAA.
struct Rgb {
    unsigned r, g, b, a;
};
Rgb UnpackRgb(std::uint32_t c) {
    return {(c >> 24) & 0xFF, (c >> 16) & 0xFF, (c >> 8) & 0xFF, c & 0xFF};
}

// A bounded string writer that reports the length it would have written (snprintf semantics).
struct Writer {
    char* out;
    int cap;
    int n = 0;
    void ch(char c) {
        if (n + 1 < cap) out[n] = c;
        ++n;
    }
    void str(const char* s) {
        for (; *s; ++s) ch(*s);
    }
    void uint2(unsigned v) {  // two-digit lowercase hex
        static const char* hx = "0123456789ABCDEF";
        ch(hx[(v >> 4) & 0xF]);
        ch(hx[v & 0xF]);
    }
    void dec(int v) {
        char tmp[16];
        int k = 0;
        if (v < 0) {
            ch('-');
            v = -v;
        }
        do {
            tmp[k++] = char('0' + v % 10);
            v /= 10;
        } while (v && k < 15);
        while (k) ch(tmp[--k]);
    }
    void finish() {
        if (cap > 0) out[n < cap ? n : cap - 1] = '\0';
    }
};

const char* AlignName(int align) { return align == 1 ? "center" : align == 2 ? "right" : "left"; }

// GTA VI's GFx::Value — the {owner, type, value} handle the four GFx entries marshal. It is resolved from
// the game's own value converter (sub_801D4CBA0, which SetMember/GetMember feed). The converter switches
// on the tag at +0x18 (`a2[6] & 0x8F`). It reads the value union at +0x20 (the double at `(double*)a2+4`,
// pointers at `(uint64*)a2+4`). That is a 0x28-byte struct. It is NOT the compact {+0x00,+0x08,+0x10}
// GFx-doc layout the first cut assumed. In that layout the type and value landed at the wrong offsets. The
// static_asserts lock the layout, so a host build fails if it drifts. A wrong tag or offset draws nothing.
// It cannot corrupt the game, because the handles are our own stack storage. It is defined here (always
// compiled), so the ABI is host-verified.
struct GfxValue {
    void* owner;         // +0x00  MovieImpl*/ObjectInterface*, set by CreateObject/GetMember
    std::uint64_t _r1;   // +0x08  (ref-count / heap bookkeeping, opaque to us)
    std::uint64_t _r2;   // +0x10
    std::uint32_t type;  // +0x18  ValueType tag (converter: a2[6] & 0x8F)
    std::uint32_t _pad;  // +0x1C
    union {              // +0x20
        double number;
        const char* str;
        void* data;
    } v;
};
static_assert(offsetof(GfxValue, type) == 0x18, "GFx::Value type tag is at +0x18 (sub_801D4CBA0 a2[6])");
static_assert(offsetof(GfxValue, v) == 0x20, "GFx::Value union is at +0x20 (sub_801D4CBA0 (double*)a2+4)");
static_assert(sizeof(GfxValue) == 0x28, "GFx::Value is a 0x28-byte struct");

// ValueType tags, from the converter's switch cases.
enum : std::uint32_t {
    VT_Number = 5,       // case 5: reads the double at +0x20
    VT_String = 6,       // case 6: reads the char* at +0x20, interns it (no 0x40 external-string flag)
    VT_DisplayObj = 0xA, // case 0xA: a display object (we only ever copy these back from CreateObject)
};

}  // namespace

int BuildHtmlText(char* out, int cap, const char* text, float px, std::uint32_t rgba, int align) {
    Writer w{out, cap};
    int size = static_cast<int>(px + 0.5f);
    if (size < 1) size = 1;
    Rgb c = UnpackRgb(rgba);
    w.str("<p align='");
    w.str(AlignName(align));
    w.str("'><font size='");
    w.dec(size);
    w.str("' color='#");
    w.uint2(c.r);
    w.uint2(c.g);
    w.uint2(c.b);
    w.str("'>");
    for (const char* p = text ? text : ""; *p; ++p) {
        switch (*p) {
        case '&': w.str("&amp;"); break;
        case '<': w.str("&lt;"); break;
        case '>': w.str("&gt;"); break;
        default: w.ch(*p); break;
        }
    }
    w.str("</font></p>");
    w.finish();
    return w.n;
}

int BuildScaleformScene(const draw::Frame& frame, GfxBackend& backend, std::uint32_t screenW,
                        std::uint32_t screenH) {
    int root = backend.Root();
    if (root < 0) return 0;
    const double W = static_cast<double>(screenW), H = static_cast<double>(screenH);
    int added = 0;
    for (const draw::Item& it : frame) {
        if (it.kind == draw::Item::Kind::Rect) {
            Rgb c = UnpackRgb(it.rgba);
            if (c.a == 0) continue;
            int sp = backend.Create(GfxClass::Sprite);
            if (sp < 0) continue;
            int g = backend.GetMember(sp, "graphics");
            if (g >= 0) {
                // beginFill(colorRGB:uint, alpha:0..1); drawRect in stage pixels; endFill().
                double fill[2] = {static_cast<double>((c.r << 16) | (c.g << 8) | c.b),
                                  static_cast<double>(c.a) / 255.0};
                backend.Invoke(g, "beginFill", fill, 2);
                double rect[4] = {it.x * W, it.y * H, it.w * W, it.h * H};
                backend.Invoke(g, "drawRect", rect, 4);
                backend.Invoke(g, "endFill", nullptr, 0);
            }
            backend.AddChild(root, sp);
            ++added;
        } else {  // Text
            const float pxh = it.scale * static_cast<float>(screenH) * kScaleformTextScale;
            Rgb c = UnpackRgb(it.rgba);
            if (!(pxh >= 1.0f) || it.text.empty() || c.a == 0) continue;
            int tf = backend.Create(GfxClass::TextField);
            if (tf < 0) continue;
            // Anchor at (x, y). autoSize grows the field around that anchor per the alignment. This
            // matches the CPU path, which offsets the pen by the measured width for centre/right.
            backend.SetNumber(tf, "x", it.x * W);
            backend.SetNumber(tf, "y", it.y * H);
            backend.SetString(tf, "autoSize", AlignName(it.align));
            backend.SetNumber(tf, "selectable", 0);
            backend.SetNumber(tf, "multiline", 0);
            backend.SetNumber(tf, "alpha", static_cast<double>(c.a) / 255.0);
            char html[1024];
            BuildHtmlText(html, static_cast<int>(sizeof(html)), it.text.c_str(), pxh, it.rgba, it.align);
            backend.SetString(tf, "htmlText", html);
            backend.AddChild(root, tf);
            ++added;
        }
    }
    return added;
}

}  // namespace shvi::ps5

// ---- the console entry point ---------------------------------------------------------------------- *
// On PS5 this constructs the game-backed GFx backend from the control-page profile. It builds the newest
// menu frame into the HUD movie. Elsewhere (dry run, tests) it is inert.

extern "C" shvi_ps5_control_page* shvi_ps5_runtime_ctrl;

#if defined(SHVI_PLATFORM_PS5)
namespace shvi::ps5 {
namespace {

// The GFx::Value ABI (struct GfxValue and the VT_* tags) is defined in the portable section above. It is
// resolved from the game's value converter and locked by static_assert. The four entries are plain
// function pointers into the game image. They are called with that struct.
using CreateObjectFn = void (*)(void* movie, GfxValue* out, const char* className, GfxValue* argv, int argc);
using SetMemberFn = bool (*)(void* movie, GfxValue* obj, const char* name, const GfxValue* value);
using GetMemberFn = bool (*)(void* movie, GfxValue* obj, const char* name, GfxValue* out);
using InvokeFn = bool (*)(void* movie, GfxValue* obj, GfxValue* ret, const char* method, const GfxValue* argv, int argc);

// Maps display objects (and the root, and member objects) to GfxValue storage. A fixed pool is plenty
// for a menu frame. It also avoids any allocation on the draw path.
class GameGfxBackend final : public GfxBackend {
public:
    GameGfxBackend(const shvi_ps5_game_profile& p, void* movie, GfxValue root)
        : p_(p), movie_(movie) {
        pool_[0] = root;  // handle 0 is the root movie-clip
        n_ = 1;
    }

    int Root() override { return movie_ ? 0 : -1; }

    int Create(GfxClass cls) override {
        if (n_ >= kPool) return -1;
        GfxValue out{};
        const char* name = cls == GfxClass::TextField ? "flash.text.TextField" : "flash.display.Sprite";
        reinterpret_cast<CreateObjectFn>(p_.gfx_create_object)(movie_, &out, name, nullptr, 0);
        pool_[n_] = out;
        return n_++;
    }

    int GetMember(int obj, const char* member) override {
        if (!valid(obj) || n_ >= kPool) return -1;
        GfxValue out{};
        if (!reinterpret_cast<GetMemberFn>(p_.gfx_get_member)(movie_, &pool_[obj], member, &out)) return -1;
        pool_[n_] = out;
        return n_++;
    }

    void SetNumber(int obj, const char* member, double value) override {
        if (!valid(obj)) return;
        GfxValue val{};
        val.type = VT_Number;
        val.v.number = value;
        reinterpret_cast<SetMemberFn>(p_.gfx_set_member)(movie_, &pool_[obj], member, &val);
    }

    void SetString(int obj, const char* member, const char* value) override {
        if (!valid(obj)) return;
        GfxValue val{};
        val.type = VT_String;
        val.v.str = value;
        reinterpret_cast<SetMemberFn>(p_.gfx_set_member)(movie_, &pool_[obj], member, &val);
    }

    void Invoke(int obj, const char* method, const double* args, int n) override {
        if (!valid(obj)) return;
        GfxValue argv[8];
        if (n > 8) n = 8;
        for (int i = 0; i < n; ++i) {
            argv[i] = GfxValue{};
            argv[i].type = VT_Number;
            argv[i].v.number = args ? args[i] : 0.0;
        }
        GfxValue ret{};
        reinterpret_cast<InvokeFn>(p_.gfx_invoke)(movie_, &pool_[obj], &ret, method, n ? argv : nullptr, n);
    }

    void AddChild(int parent, int child) override {
        if (!valid(parent) || !valid(child)) return;
        GfxValue argv = pool_[child];  // the child display object is the argument
        GfxValue ret{};
        reinterpret_cast<InvokeFn>(p_.gfx_invoke)(movie_, &pool_[parent], &ret, "addChild", &argv, 1);
    }

private:
    static constexpr int kPool = 256;
    bool valid(int h) const { return h >= 0 && h < n_; }
    const shvi_ps5_game_profile& p_;
    void* movie_;
    GfxValue pool_[kPool];
    int n_ = 0;
};

// Resolve the HUD movie handle the menu is built into. hud_movie_root points at the game's HUD movie
// list. Walking it to a usable GFx::Movie* is build-specific and still TODO (game_profile.h). So until
// that is resolved, this returns false and the Scaleform path stays inert (the CPU rasterizer draws).
bool FindHudMovie(const shvi_ps5_game_profile& p, void** out_movie, GfxValue* out_root) {
    (void)p;
    (void)out_movie;
    (void)out_root;
    return false;  // TODO: resolve hud_movie_root to the HUD GFx::Movie* + root MovieClip on the console
}

}  // namespace
}  // namespace shvi::ps5
#endif  // SHVI_PLATFORM_PS5

// Draws the newest menu frame through the game's HUD movie. Returns the number of display objects added.
// Returns 0 if the Scaleform path is unavailable (no control page, profile not draw-ready, no HUD movie).
// The caller then falls back to shvi_ps5_runtime_draw (the CPU rasterizer).
extern "C" int shvi_ps5_runtime_draw_scaleform(void) {
#if defined(SHVI_PLATFORM_PS5)
    shvi_ps5_control_page* ctrl = shvi_ps5_runtime_ctrl;
    if (!ctrl) return 0;
    const shvi_ps5_game_profile& p = ctrl->profile;
    if (!p.gfx_create_object || !p.gfx_set_member || !p.gfx_get_member || !p.gfx_invoke) return 0;

    void* movie = nullptr;
    shvi::ps5::GfxValue root{};
    if (!shvi::ps5::FindHudMovie(p, &movie, &root)) return 0;

    std::shared_ptr<const shvi::draw::Frame> frame = shvi::draw::List().Front();
    if (frame->empty()) return 0;
    // The HUD movie stage is the menu's layout space. 1920x1080 matches the overlay's design size.
    shvi::ps5::GameGfxBackend backend(p, movie, root);
    return shvi::ps5::BuildScaleformScene(*frame, backend, 1920, 1080);
#else
    return 0;  // no game HUD off-console
#endif
}
