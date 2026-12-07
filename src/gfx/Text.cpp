#include "gfx/Text.h"

#include "core/Utf.h"

#include <algorithm>
#include <mutex>
#include <unordered_map>

// gfx::Text, the cached layout holder: the same on every backend (the layouts themselves are Text_dwrite.cpp /
// Text_pango.cpp).

namespace st::gfx {

void Text::setText(std::wstring text) {
    if (text == text_) return;
    text_ = std::move(text);
    layout_.Reset();
}
void Text::setText(std::string_view utf8) { setText(toWide(utf8)); }
void Text::setStyle(const TextStyle& style) {
    if (style == style_) return;
    style_ = style;
    layout_.Reset();
}
void Text::setOptions(const TextOptions& opts) {
    if (opts == opts_) return;
    opts_ = opts;
    layout_.Reset();
}

TextLayout* Text::layout(float maxWidth, float maxHeight) {
    if (fontGen_ != Fonts::generation()) {   // the UI font changed: shape again
        fontGen_ = Fonts::generation();
        layout_.Reset();
    }
    if (!layout_ || layoutW_ != maxWidth || layoutH_ != maxHeight) {
        if (layout_ && layoutH_ == maxHeight && layoutW_ != maxWidth) {
            // Width-only change: reuse the layout (much cheaper than re-shaping).
            layout_->SetMaxWidth(std::max(1.f, maxWidth));
        } else {
            layout_ = makeLayout(text_, style_, maxWidth, opts_, maxHeight);
        }
        layoutW_ = maxWidth;
        layoutH_ = maxHeight;
    }
    return layout_.Get();
}

Size Text::measure(float maxWidth, float maxHeight) {
    auto* l = layout(maxWidth, maxHeight);
    if (!l) return {};
    const TextMetrics m = textMetrics(l);
    return {m.widthIncludingTrailingWhitespace, m.height};
}

bool Text::isTrimmed(float maxWidth) {
    auto* l = layout(maxWidth);
    if (!l) return false;
    return textMetrics(l).widthIncludingTrailingWhitespace > maxWidth + 0.5f;
}

namespace {
struct LayoutKey {
    std::wstring text;
    TextStyle style;
    float maxWidth;
    TextOptions opts;
    bool operator==(const LayoutKey&) const = default;
};
struct LayoutKeyHash {
    size_t operator()(const LayoutKey& k) const {
        return std::hash<std::wstring>{}(k.text) ^ (std::hash<float>{}(k.maxWidth) * 31) ^
               (std::hash<float>{}(k.style.size) * 131) ^ (std::hash<float>{}(k.style.weight) * 1031);
    }
};
} // namespace

ComPtr<TextLayout> sharedLayout(std::wstring_view text, const TextStyle& style, float maxWidth, const TextOptions& opts) {
    static std::mutex mutex;
    static std::unordered_map<LayoutKey, ComPtr<TextLayout>, LayoutKeyHash> cache;
    static uint64_t fontGen = 0;
    LayoutKey key{std::wstring(text), style, maxWidth, opts};
    std::lock_guard lock(mutex);
    // ponytail: cleared whole when full (no LRU): a frame's few dozen strings come back within a frame.
    if (fontGen != Fonts::generation() || cache.size() > 512) {
        cache.clear();
        fontGen = Fonts::generation();
    }
    auto it = cache.find(key);
    if (it != cache.end()) return it->second;
    ComPtr<TextLayout> l = makeLayout(text, style, maxWidth, opts);
    if (l) cache.emplace(std::move(key), l);
    return l;
}

} // namespace st::gfx
