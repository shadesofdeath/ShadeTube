#include "gfx/Text.h"

#include "core/Utf.h"

#include <algorithm>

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

} // namespace st::gfx
