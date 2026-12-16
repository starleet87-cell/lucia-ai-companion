// GENERIC. See draw.h.
#include "draw.h"

#include <algorithm>
#include <atomic>

namespace shvi::draw {

DrawList::DrawList() : front_(std::make_shared<const Frame>()) {}

void DrawList::AddRect(float x, float y, float w, float h, std::uint32_t rgba) {
    Item it;
    it.kind = Item::Kind::Rect;
    it.x = x, it.y = y, it.w = w, it.h = h;
    it.rgba = rgba;
    back_.push_back(std::move(it));
}

void DrawList::AddText(std::string_view text, float x, float y, float scale, std::uint32_t rgba, int align, int font) {
    Item it;
    it.kind = Item::Kind::Text;
    it.x = x, it.y = y;
    it.rgba = rgba;
    it.scale = scale;
    it.align = std::clamp(align, 0, 2);
    it.font = font >= 0 && font < kFontCount ? font : kFontRegular;
    it.text.assign(text);
    back_.push_back(std::move(it));
}

void DrawList::Swap(Frame next) {
    auto f = std::make_shared<const Frame>(std::move(next));
    std::shared_ptr<const Frame> old;
    {
        std::lock_guard<std::mutex> lock(mu_);
        old = std::move(front_);
        front_ = std::move(f);
        ++gen_;
    }
    // `old` is released here, outside the lock.
}

void DrawList::Publish() {
    Frame next;
    next.swap(back_);
    Swap(std::move(next));
}

void DrawList::Clear() {
    back_.clear();
    Swap(Frame{});
}

std::shared_ptr<const Frame> DrawList::Front() const {
    std::lock_guard<std::mutex> lock(mu_);
    return front_;
}

std::uint64_t DrawList::Generation() const {
    std::lock_guard<std::mutex> lock(mu_);
    return gen_;
}

DrawList& List() {
    static DrawList d;
    return d;
}

void FinishTick(bool pluginsRan) {
    if (pluginsRan) List().Publish();
    else List().Clear();
}

namespace {
std::atomic<Platform*> g_platform{nullptr};
}

void SetPlatform(Platform* p) { g_platform.store(p); }

void Rect(float x, float y, float w, float h, std::uint32_t rgba) { List().AddRect(x, y, w, h, rgba); }

void Text(const char* utf8, float x, float y, float scale, std::int32_t font, std::uint32_t rgba, std::int32_t align) {
    if (!utf8) return;
    List().AddText(std::string_view(utf8), x, y, scale, rgba, align, font);
}

void DisableMenuControls() {
    if (Platform* p = g_platform.load()) p->DisableMenuControls();
}

}  // namespace shvi::draw
