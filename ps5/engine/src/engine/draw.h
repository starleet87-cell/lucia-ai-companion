// GENERIC. The shared draw layer behind the SDK's UI_* contract (sdk/include/shvi/vi_ui.hpp), built on
// every platform (win64, sim, ps5).
//
//   script thread                                   present / flip thread (platform)
//   UI_DRAW_RECT -> draw::Rect ─┐
//   UI_DRAW_TEXT -> draw::Text ─┴> List() back ── FinishTick ──> Front() -> the platform's renderer
//   UI_DISABLE_MENU_CONTROLS -> draw::DisableMenuControls -> Platform::DisableMenuControls
//
// The producer (fibers and tick callbacks) appends to the back frame; FinishTick publishes it at the end
// of each tick, or clears it when no script ran (gate closed, online guard latched) so a menu vanishes
// instead of staying frozen. The consumer reads the newest published frame and redraws it if presents
// outpace ticks. A published frame is immutable and shared: the consumer keeps it alive while drawing.
//
// Each platform binds the three UI_* names to the functions below in its own way (Windows: the profile's
// engine table; PS5: the runtime's native backend), draws Front() with its own renderer, and sets a
// Platform for what only it can do.
#pragma once
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace shvi::draw {

// UI_DRAW_TEXT's font argument. Anything else draws with the regular face.
inline constexpr int kFontRegular = 0, kFontBold = 1, kFontDisplay = 2, kFontCount = 3;

struct Item {
    enum class Kind : std::uint8_t { Rect, Text } kind = Kind::Rect;
    float x = 0, y = 0, w = 0, h = 0;  // normalised 0..1, top-left (text: anchor per align, top of line)
    std::uint32_t rgba = 0;            // 0xRRGGBBAA
    float scale = 0.35f;
    int align = 0;                     // 0 left, 1 centre, 2 right
    int font = kFontRegular;
    std::string text;
};
using Frame = std::vector<Item>;

class DrawList {
public:
    DrawList();
    // Producer side (one thread).
    void AddRect(float x, float y, float w, float h, std::uint32_t rgba);
    // align is clamped to 0..2; a font outside 0..kFontCount-1 becomes kFontRegular; the text is copied.
    void AddText(std::string_view text, float x, float y, float scale, std::uint32_t rgba, int align,
                 int font = kFontRegular);
    void Publish();  // back -> front, back cleared
    void Clear();    // publish an empty frame and drop pending back items
    std::size_t Pending() const { return back_.size(); }
    // Consumer side (any thread).
    std::shared_ptr<const Frame> Front() const;  // never null
    std::uint64_t Generation() const;            // increments on each Publish/Clear

private:
    void Swap(Frame next);
    Frame back_;
    mutable std::mutex mu_;
    std::shared_ptr<const Frame> front_;
    std::uint64_t gen_ = 0;
};

DrawList& List();
void FinishTick(bool pluginsRan);  // true: Publish, false: Clear

// What a platform does itself.
class Platform {
public:
    virtual ~Platform() = default;
    // Keep the menu's buttons away from the game this frame (UI_DISABLE_MENU_CONTROLS).
    virtual void DisableMenuControls() = 0;
};
void SetPlatform(Platform* p);  // nullptr: DisableMenuControls does nothing

// The UI_* contract, in vi_ui.hpp's argument order. Call from the script thread.
void Rect(float x, float y, float w, float h, std::uint32_t rgba);
void Text(const char* utf8, float x, float y, float scale, std::int32_t font, std::uint32_t rgba, std::int32_t align);
void DisableMenuControls();

}  // namespace shvi::draw
