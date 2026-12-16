// PS5 menu drawing (see draw.h).
#include "draw.h"

#include <shvi/shvi.hpp>

#include <algorithm>
#include <cmath>
#include <cstring>

namespace shvi::ps5 {
namespace {

struct BakedGlyph {
    std::uint32_t offset;  // into the face's pixel string
    std::uint8_t w, h;
    std::int8_t xoff, yoff;  // from the pen and the top of the line, baked pixels
    std::uint16_t advance;   // baked pixels x 16
};
#include "menu_font.inc"
constexpr float kBakePx = 32.0f;  // tools/fontbake was run with 32

struct Face {
    const BakedGlyph* glyphs;
    const char* pixels;
};
const Face kFaces[2] = {{kRegularGlyphs, kRegularPixels}, {kBoldGlyphs, kBoldPixels}};
const Face& FaceOf(int font) { return kFaces[font == draw::kFontBold || font == draw::kFontDisplay ? 1 : 0]; }

constexpr std::uint64_t kDrawRect = sdk::EngineHash("UI_DRAW_RECT");
constexpr std::uint64_t kDrawText = sdk::EngineHash("UI_DRAW_TEXT");
constexpr std::uint64_t kDisableControls = sdk::EngineHash("UI_DISABLE_MENU_CONTROLS");

// Calls fn(glyph) for each byte sequence of a UTF-8 string. It passes printable ASCII as itself. It passes
// any other character as '?'. It skips control bytes.
template <class Fn>
void ForEachGlyph(std::string_view s, const Face& f, Fn fn) {
    for (std::size_t i = 0; i < s.size(); ++i) {
        unsigned char c = static_cast<unsigned char>(s[i]);
        if (c >= 0x80) {
            if (c < 0xC0) continue;  // continuation byte of a character already drawn
            c = '?';
        }
        if (c < 32 || c > 126) continue;
        fn(f.glyphs[c - 32]);
    }
}

// 0..15 coverage of a baked glyph pixel, 0 outside it.
inline int Coverage(const Face& f, const BakedGlyph& g, int x, int y) {
    if (x < 0 || y < 0 || x >= g.w || y >= g.h) return 0;
    char c = f.pixels[g.offset + static_cast<std::uint32_t>(y) * g.w + static_cast<std::uint32_t>(x)];
    return c <= '9' ? c - '0' : c - 'a' + 10;
}

float Sample(const Face& f, const BakedGlyph& g, float u, float v) {  // bilinear, 0..1
    int x0 = static_cast<int>(std::floor(u)), y0 = static_cast<int>(std::floor(v));
    float fx = u - static_cast<float>(x0), fy = v - static_cast<float>(y0);
    float a = static_cast<float>(Coverage(f, g, x0, y0)), b = static_cast<float>(Coverage(f, g, x0 + 1, y0));
    float c = static_cast<float>(Coverage(f, g, x0, y0 + 1)), d = static_cast<float>(Coverage(f, g, x0 + 1, y0 + 1));
    return ((a + (b - a) * fx) * (1 - fy) + (c + (d - c) * fx) * fy) / 15.0f;
}

// ---- pixels
struct Rgba {
    int r, g, b, a;
};
Rgba Unpack(std::uint32_t c) {
    return {int(c >> 24), int((c >> 16) & 0xFF), int((c >> 8) & 0xFF), int(c & 0xFF)};
}
inline int Mix(int dst, int src, int a) {  // a in 0..256
    return dst + (((src - dst) * a) >> 8);
}

// src-over of colour c with coverage a (0..256) onto one pixel.
inline void Blend(std::uint32_t* p, std::uint32_t format, const Rgba& c, int a) {
    if (a <= 0) return;
    std::uint32_t d = *p;
    switch (format) {
    case SHVI_PS5_FMT_R8G8B8A8_STRAIGHT: {  // bytes R, G, B, A; straight alpha, "over" onto a transparent canvas
        const int s = a >= 256 ? 255 : (a * 255 + 128) >> 8;
        const int da = int(d >> 24);
        const int keep = da * (255 - s);  // destination weight x255
        const int oa255 = s * 255 + keep; // out alpha x255
        if (oa255 <= 0) { *p = 0; return; }
        auto ch = [&](int src, int dst) { return (src * s * 255 + dst * keep + oa255 / 2) / oa255; };
        const int r = ch(c.r, int(d & 0xFF)), g = ch(c.g, int((d >> 8) & 0xFF)), b = ch(c.b, int((d >> 16) & 0xFF));
        *p = std::uint32_t((oa255 + 127) / 255) << 24 | std::uint32_t(b) << 16 | std::uint32_t(g) << 8 | std::uint32_t(r);
        return;
    }
    case SHVI_PS5_FMT_R8G8B8A8: {  // bytes R, G, B, A
        if (a >= 256) { *p = 0xFF000000u | std::uint32_t(c.b) << 16 | std::uint32_t(c.g) << 8 | std::uint32_t(c.r); return; }
        int r = Mix(int(d & 0xFF), c.r, a), g = Mix(int((d >> 8) & 0xFF), c.g, a);
        int b = Mix(int((d >> 16) & 0xFF), c.b, a), da = Mix(int(d >> 24), 255, a);
        *p = std::uint32_t(da) << 24 | std::uint32_t(b) << 16 | std::uint32_t(g) << 8 | std::uint32_t(r);
        return;
    }
    case SHVI_PS5_FMT_A2R10G10B10: {  // A in bits 30..31, R 20..29, G 10..19, B 0..9
        auto ten = [](int v8) { return (v8 << 2) | (v8 >> 6); };
        if (a >= 256) { *p = 3u << 30 | std::uint32_t(ten(c.r)) << 20 | std::uint32_t(ten(c.g)) << 10 | std::uint32_t(ten(c.b)); return; }
        int r = Mix(int((d >> 20) & 0x3FF), ten(c.r), a), g = Mix(int((d >> 10) & 0x3FF), ten(c.g), a);
        int b = Mix(int(d & 0x3FF), ten(c.b), a);
        *p = 3u << 30 | std::uint32_t(r) << 20 | std::uint32_t(g) << 10 | std::uint32_t(b);
        return;
    }
    case SHVI_PS5_FMT_A2B10G10R10: {  // A in bits 30..31, B 20..29, G 10..19, R 0..9 (PS5 A2B10G10R10 scanout)
        auto ten = [](int v8) { return (v8 << 2) | (v8 >> 6); };
        if (a >= 256) { *p = 3u << 30 | std::uint32_t(ten(c.b)) << 20 | std::uint32_t(ten(c.g)) << 10 | std::uint32_t(ten(c.r)); return; }
        int b = Mix(int((d >> 20) & 0x3FF), ten(c.b), a), g = Mix(int((d >> 10) & 0x3FF), ten(c.g), a);
        int r = Mix(int(d & 0x3FF), ten(c.r), a);
        *p = 3u << 30 | std::uint32_t(b) << 20 | std::uint32_t(g) << 10 | std::uint32_t(r);
        return;
    }
    default: {  // SHVI_PS5_FMT_B8G8R8A8: bytes B, G, R, A (A8R8G8B8 as a little-endian word)
        if (a >= 256) { *p = 0xFF000000u | std::uint32_t(c.r) << 16 | std::uint32_t(c.g) << 8 | std::uint32_t(c.b); return; }
        int b = Mix(int(d & 0xFF), c.b, a), g = Mix(int((d >> 8) & 0xFF), c.g, a);
        int r = Mix(int((d >> 16) & 0xFF), c.r, a), da = Mix(int(d >> 24), 255, a);
        *p = std::uint32_t(da) << 24 | std::uint32_t(r) << 16 | std::uint32_t(g) << 8 | std::uint32_t(b);
        return;
    }
    }
}

// ---- addressing
// GFX10 SW_64K_R_X, 16 pipes, 4 bytes per pixel (addrlib GFX10_SW_64K_R_X_1xaa_PATINFO). Each byte-address
// bit of a 64 KiB tile is an XOR of pixel coordinate bits. So a pixel's in-tile offset is kTileX[x] ^ kTileY[y].
//   b2 x0  b3 x1  b4 y0  b5 y1  b6 y2  b7 x2  b8 x3^y3  b9 x4^y4  b10 x6^y5  b11 x5^y6  b12 y3  b13 x4  b14 y6  b15 x6
constexpr std::uint32_t kXBits[7] = {1u << 2, 1u << 3, 1u << 7, 1u << 8, 1u << 9 | 1u << 13, 1u << 11, 1u << 10 | 1u << 15};
constexpr std::uint32_t kYBits[7] = {1u << 4, 1u << 5, 1u << 6, 1u << 8 | 1u << 12, 1u << 9, 1u << 10, 1u << 11 | 1u << 14};
struct TileTable {
    std::uint32_t v[128];
    constexpr explicit TileTable(const std::uint32_t (&bits)[7]) : v{} {
        for (int i = 0; i < 128; ++i)
            for (int b = 0; b < 7; ++b)
                if (i >> b & 1) v[i] ^= bits[b];
    }
};
constexpr TileTable kTileX(kXBits), kTileY(kYBits);
constexpr std::uint32_t kTileLog2 = 7, kTileMask = 127, kTileBytes = 65536;

// Where a surface's pixels live: linear rows or tiles.
struct Target {
    std::uint8_t* base;
    std::size_t rowPixels;   // linear: pitch
    std::size_t tilesPerRow; // tiled: tiles across the pitch
    bool tiled;
    explicit Target(const shvi_ps5_surface& s)
        : base(static_cast<std::uint8_t*>(s.pixels)), rowPixels(s.pitch),
          tilesPerRow((std::size_t(s.pitch) + kTileMask) >> kTileLog2), tiled(s.tiling == SHVI_PS5_TILE_GFX10_64K_R_X) {}
    std::uint32_t* At(int x, int y) const {
        const auto ux = static_cast<std::uint32_t>(x), uy = static_cast<std::uint32_t>(y);
        std::size_t off = tiled ? ((uy >> kTileLog2) * tilesPerRow + (ux >> kTileLog2)) * kTileBytes +
                                      (kTileX.v[ux & kTileMask] ^ kTileY.v[uy & kTileMask])
                                : (uy * rowPixels + ux) * 4;
        return reinterpret_cast<std::uint32_t*>(base + off);
    }
};

// The screen the normalised coordinates map to (W x H pixels), and where the surface sits in it: the surface
// holds the window [ox, ox + width) x [oy, oy + height). A plain surface is the whole screen (0, 0, w, h).
struct View {
    float W, H;
    int ox, oy;
};

bool DrawRect(const shvi_ps5_surface& s, const View& v, const draw::Item& it) {
    const float W = v.W, H = v.H;
    int x0 = static_cast<int>(std::lround(it.x * W)), x1 = static_cast<int>(std::lround((it.x + it.w) * W));
    int y0 = static_cast<int>(std::lround(it.y * H)), y1 = static_cast<int>(std::lround((it.y + it.h) * H));
    if (x1 == x0 && it.w > 0) ++x1;  // a hairline stays one pixel wide at any resolution
    if (y1 == y0 && it.h > 0) ++y1;
    x0 -= v.ox, x1 -= v.ox, y0 -= v.oy, y1 -= v.oy;
    x0 = std::max(x0, 0), y0 = std::max(y0, 0);
    x1 = std::min(x1, int(s.width)), y1 = std::min(y1, int(s.height));
    Rgba c = Unpack(it.rgba);
    if (x0 >= x1 || y0 >= y1 || c.a == 0) return false;
    const int a = c.a == 255 ? 256 : c.a;
    const Target t(s);
    for (int y = y0; y < y1; ++y)
        for (int x = x0; x < x1; ++x) Blend(t.At(x, y), s.format, c, a);
    return true;
}

bool DrawText(const shvi_ps5_surface& s, const View& v, const draw::Item& it) {
    const float px = it.scale * v.H * kTextScale;
    Rgba c = Unpack(it.rgba);
    if (!(px >= 1.0f) || it.text.empty() || c.a == 0) return false;
    const Face& face = FaceOf(it.font);
    const float k = px / kBakePx;
    float pen = it.x * v.W - static_cast<float>(v.ox);
    if (it.align == 1) pen -= TextWidthPx(it.text, px, it.font) * 0.5f;
    else if (it.align == 2) pen -= TextWidthPx(it.text, px, it.font);
    const float top = it.y * v.H - static_cast<float>(v.oy);
    // Shrinking: average 2x2 samples per pixel so thin strokes don't drop out.
    const int ss = k < 1.0f ? 2 : 1;
    const float step = 1.0f / static_cast<float>(ss), inv = 1.0f / k;
    bool touched = false;
    const Target t(s);
    ForEachGlyph(it.text, face, [&](const BakedGlyph& g) {
        if (g.w) {
            const float gx = pen + static_cast<float>(g.xoff) * k, gy = top + static_cast<float>(g.yoff) * k;
            int x0 = std::max(0, static_cast<int>(std::floor(gx))), y0 = std::max(0, static_cast<int>(std::floor(gy)));
            int x1 = std::min(int(s.width), static_cast<int>(std::ceil(gx + g.w * k)) + 1);
            int y1 = std::min(int(s.height), static_cast<int>(std::ceil(gy + g.h * k)) + 1);
            for (int y = y0; y < y1; ++y) {
                for (int x = x0; x < x1; ++x) {
                    float cov = 0;
                    for (int j = 0; j < ss; ++j)
                        for (int i = 0; i < ss; ++i) {
                            float dx = static_cast<float>(x) + (static_cast<float>(i) + 0.5f) * step - gx;
                            float dy = static_cast<float>(y) + (static_cast<float>(j) + 0.5f) * step - gy;
                            cov += Sample(face, g, dx * inv - 0.5f, dy * inv - 0.5f);
                        }
                    int a = static_cast<int>(cov / static_cast<float>(ss * ss) * static_cast<float>(c.a) * (256.0f / 255.0f) + 0.5f);
                    if (a > 0) {
                        Blend(t.At(x, y), s.format, c, std::min(a, 256));
                        touched = true;
                    }
                }
            }
        }
        pen += static_cast<float>(g.advance) / 16.0f * k;
    });
    return touched;
}

}  // namespace

// ---- natives
void DrawNatives::Begin(std::uint64_t hash) {
    argc_ = 0;
    ret_[0] = ret_[1] = ret_[2] = ret_[3] = 0;
    op_ = hash == kDrawRect ? Op::Rect : hash == kDrawText ? Op::Text : hash == kDisableControls ? Op::Disable : Op::Forward;
    if (op_ == Op::Forward) inner_.Begin(hash);
}

void DrawNatives::Push(std::uint64_t value) {
    if (op_ == Op::Forward) inner_.Push(value);
    else if (argc_ < 8) args_[argc_++] = value;
}

std::uint64_t* DrawNatives::Call() {
    auto f = [this](int i) { return shvi_u2f(args_[i]); };
    auto i32 = [this](int i) { return static_cast<std::int32_t>(static_cast<std::uint32_t>(args_[i])); };
    switch (op_) {
    case Op::Forward: return inner_.Call();
    case Op::Rect:
        if (argc_ >= 5) draw::Rect(f(0), f(1), f(2), f(3), static_cast<std::uint32_t>(args_[4]));
        break;
    case Op::Text:
        if (argc_ >= 7)
            draw::Text(reinterpret_cast<const char*>(static_cast<std::uintptr_t>(args_[0])), f(1), f(2), f(3), i32(4),
                       static_cast<std::uint32_t>(args_[5]), i32(6));
        break;
    case Op::Disable: draw::DisableMenuControls(); break;
    }
    return ret_;
}

bool DrawNatives::Exists(std::uint64_t hash) {
    return hash == kDrawRect || hash == kDrawText || hash == kDisableControls || inner_.Exists(hash);
}

// ---- raster
std::size_t TiledOffset(std::uint32_t x, std::uint32_t y, std::uint32_t pitch) {
    shvi_ps5_surface s{nullptr, pitch, 1, pitch, SHVI_PS5_FMT_R8G8B8A8, SHVI_PS5_TILE_GFX10_64K_R_X};
    return reinterpret_cast<std::uintptr_t>(Target(s).At(int(x), int(y)));
}

float TextWidthPx(std::string_view text, float px, int font) {
    std::uint32_t sum = 0;
    ForEachGlyph(text, FaceOf(font), [&](const BakedGlyph& g) { sum += g.advance; });
    return static_cast<float>(sum) / 16.0f * px / kBakePx;
}

int Rasterize(const draw::Frame& frame, const shvi_ps5_surface& s) {
    return RasterizeRegion(frame, s, 0, 0, s.width, s.height);
}

int RasterizeRegion(const draw::Frame& frame, const shvi_ps5_surface& s, int ox, int oy, std::uint32_t screenW,
                    std::uint32_t screenH) {
    if (!s.pixels || !s.width || !s.height || s.pitch < s.width || !screenW || !screenH) return 0;
    const View v{static_cast<float>(screenW), static_cast<float>(screenH), ox, oy};
    int n = 0;
    for (const draw::Item& it : frame)
        n += (it.kind == draw::Item::Kind::Rect ? DrawRect(s, v, it) : DrawText(s, v, it)) ? 1 : 0;
    return n;
}

// Fast path for a tiled (GFX10 SW_64K_R_X) 32-bit scan-out surface whose memory is uncached for the CPU:
// there every 4-byte store and especially every read-back for blending is a separate slow memory trip
// (measured: ~12 ms to paint the dialogue panel per-pixel at 4K). So compose the box in normal cached memory,
// one 8-row band at a time (blending included), then copy it out with 16-byte stores. In this tiling a block
// of 4 x 8 pixels whose x is a multiple of 4 and y a multiple of 8 is one contiguous 128-byte run (pixel
// (x+i, y+j) at block base + j*16 + i*4), so each block is 8 aligned 16-byte stores and zero reads, except
// for blocks not fully under an opaque rect, which are first read back so translucent items still blend.
// One 4x8-pixel block = 128 contiguous bytes of the tiled scan-out (128-byte aligned): write it as 4 x 32-byte
// AVX2 stores instead of 8 x 16-byte ones. The scan-out is uncached for the CPU, so every store is a bus
// transaction; fewer, wider ones shorten the paint (and the time the panel is missing from the screen).
__attribute__((target("avx2"))) static void StoreBlock32(std::uint8_t* dst, const std::uint32_t* strip, int cw, int off) {
    typedef std::uint32_t V8 __attribute__((vector_size(32), aligned(32)));
    for (int j = 0; j < 8; j += 2) {
        V8 v;
        std::memcpy(&v, &strip[j * cw + off], 16);
        std::memcpy(reinterpret_cast<char*>(&v) + 16, &strip[(j + 1) * cw + off], 16);
        *reinterpret_cast<volatile V8*>(dst + j * 16) = v;
    }
}

int RasterizeTiledFast(const draw::Frame& frame, const shvi_ps5_surface& s, int x0, int y0, int x1, int y1) {
    if (!s.pixels || s.tiling != SHVI_PS5_TILE_GFX10_64K_R_X || s.pitch < s.width) return Rasterize(frame, s);
    x0 = std::max(0, x0) & ~3, y0 = std::max(0, y0) & ~7;
    x1 = std::min(int(s.width), (x1 + 3) & ~3), y1 = std::min(int(s.height), (y1 + 7) & ~7);
    if (x1 - x0 < 4 || y1 - y0 < 8) return Rasterize(frame, s);
    // Opaque rects in screen pixels (DrawRect's rounding): blocks fully under one need no read-back.
    struct R { int x0, y0, x1, y1; };
    R opq[16];
    int nopq = 0;
    const float W = float(s.width), H = float(s.height);
    for (const draw::Item& it : frame) {
        if (it.kind != draw::Item::Kind::Rect || (it.rgba & 0xFF) != 0xFF || nopq == 16) continue;
        opq[nopq++] = {int(std::lround(it.x * W)), int(std::lround(it.y * H)), int(std::lround((it.x + it.w) * W)),
                       int(std::lround((it.y + it.h) * H))};
    }
    typedef std::uint32_t V4 __attribute__((vector_size(16), aligned(16)));
    constexpr int kChunkW = 2048;  // strip width in pixels: 2048 x 8 x 4 B = 64 KiB of scratch
    alignas(64) static std::uint32_t strip[kChunkW * 8];
    const std::size_t tilesPerRow = (std::size_t(s.pitch) + kTileMask) >> kTileLog2;
    auto* fb = static_cast<std::uint8_t*>(s.pixels);
    int touched = 0;
    for (int cx = x0; cx < x1; cx += kChunkW) {
        const int cw = std::min(kChunkW, x1 - cx);
        for (int by = y0; by < y1; by += 8) {
            const std::uint32_t uy = std::uint32_t(by);
            auto blockAddr = [&](int bx) {
                const std::uint32_t ux = std::uint32_t(bx);
                return fb + ((uy >> kTileLog2) * tilesPerRow + (ux >> kTileLog2)) * kTileBytes +
                       (kTileX.v[ux & kTileMask] ^ kTileY.v[uy & kTileMask]);
            };
            // seed the band: read back only blocks no opaque rect fully covers
            for (int bx = cx; bx < cx + cw; bx += 4) {
                bool covered = false;
                for (int r = 0; r < nopq && !covered; ++r)
                    covered = opq[r].x0 <= bx && opq[r].x1 >= bx + 4 && opq[r].y0 <= by && opq[r].y1 >= by + 8;
                if (covered) continue;
                const std::uint8_t* src = blockAddr(bx);
                for (int j = 0; j < 8; ++j) {
                    V4 v = *reinterpret_cast<const volatile V4*>(src + j * 16);
                    std::memcpy(&strip[j * cw + (bx - cx)], &v, 16);
                }
            }
            const shvi_ps5_surface band{strip, std::uint32_t(cw), 8u, std::uint32_t(cw), s.format, SHVI_PS5_TILE_LINEAR};
            touched += RasterizeRegion(frame, band, cx, by, s.width, s.height);
            for (int bx = cx; bx < cx + cw; bx += 4) StoreBlock32(blockAddr(bx), strip, cw, bx - cx);
        }
    }
    return touched;
}

std::uint8_t* PixelAddr(const shvi_ps5_surface& s, int x, int y) {
    if (!s.pixels || x < 0 || y < 0 || x >= int(s.width) || y >= int(s.height) || s.pitch < s.width) return nullptr;
    const Target t(s);
    return reinterpret_cast<std::uint8_t*>(t.At(x, y));
}

void Fill(const shvi_ps5_surface& s, std::uint32_t rgba) {
    if (!s.pixels || s.pitch < s.width) return;
    Rgba c = Unpack(rgba);
    c.a = 255;
    const Target t(s);
    for (int y = 0; y < int(s.height); ++y)
        for (int x = 0; x < int(s.width); ++x) Blend(t.At(x, y), s.format, c, 256);
}

}  // namespace shvi::ps5
