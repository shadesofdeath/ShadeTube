#include "app/CoverBackdrop.h"

#ifdef ST_NATIVE_MAC
#include "app/MacMeshBackdrop.h"
#endif
#include "core/Settings.h"
#include "gfx/ImageCache.h"
#include "gfx/Theme.h"
#include "ui/Micro.h"
#include "ui/Window.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <random>

namespace st::app {

namespace {

#ifdef ST_NATIVE_MAC
constexpr float kDipPerTexel = 6;
#else
constexpr float kDipPerTexel = 10;
#endif
constexpr double kFadeMs = 1200;      // a new cover's colors cross-fade in
constexpr double kFadeStepMs = 30;    // field updates during the cross-fade (~33 fps)

// The last cover's palette, shared by the views (the full-screen lyrics over Now Playing, Now Playing opened again):
// the same cover shows its colours at once instead of decoding and fading in again.
struct LastPalette {
    std::string url;
    cover::Palette palette;
};
LastPalette g_last;

cover::Fitted groundOf(Color bgBase) {
    const cover::Palette flat{{bgBase, bgBase, bgBase, bgBase, bgBase}, 1};
    // The ground is already the theme's own: fitting changes nothing it doesn't have to.
    return cover::fit(flat, cover::textBand(gfx::colors().fgPrimary, gfx::colors().fgSecondary, bgBase), bgBase);
}

} // namespace

// The micro-interactions' gate (ui/Micro): reduce motion off and Windows' animation effects on (SHADETUBE_CLIENT_ANIM
// overrides the system value).
bool CoverBackdrop::animationsAllowed() { return ui::motion::micro(); }

void CoverBackdrop::setPalette(const cover::Palette& p) {
    // From what is on screen now (mid-fade: the mix), to the new colors.
    from_ = cover::mix(from_, to_, mix_.value());
    toRaw_ = p;
    hasPalette_ = true;
    to_ = cover::fit(p, band_, gfx::colors().bgBase);
    mix_.snap(0);
    mix_.to(1, ui::motion::reduced() ? 0 : kFadeMs, ui::Ease::Standard);
    dirty_ = true;
}

void CoverBackdrop::refit() {
    const Color base = gfx::colors().bgBase;
    to_ = hasPalette_ ? cover::fit(toRaw_, band_, base) : groundOf(base);
    from_ = to_;   // a theme switch mid-fade lands on the new colors at once
    mix_.snap(1);
    dirty_ = true;
}

void CoverBackdrop::ensureGrain(Canvas& c) {
    const uint64_t gen = gfx::Device::get().generation();
    if (grainTile_ && grainGen_ == gen) return;
    grainTile_.Reset();
    // 64 x 64 texels of fine noise, half lighter and half darker (premultiplied white / black at a few percent):
    // dithers the stretched gradient's 8-bit steps (the design's "noise" overlay).
    constexpr int kTile = 64;
    std::vector<uint32_t> px(kTile * kTile);
    std::mt19937 rng(0x5EED);
    std::uniform_real_distribution<float> u(0.f, 1.f);
    for (auto& p : px) {
        const bool light = u(rng) < 0.5f;
        const float a = u(rng) * (light ? 0.022f : 0.034f);
        const uint32_t alpha = static_cast<uint32_t>(std::lround(a * 255.f));
        const uint32_t v = light ? alpha : 0;   // premultiplied: white * a
        p = alpha << 24 | v << 16 | v << 8 | v;
    }
    grainTile_ = gfx::createBitmap(reinterpret_cast<const uint8_t*>(px.data()), kTile, kTile, kTile * 4);
    if (!grainTile_) return;
    grainGen_ = gen;
}

double CoverBackdrop::paint(Canvas& c, const Rect& r, const catalog::Track* t, bool drift) {
    if (r.empty()) return 0;
    const auto& col = gfx::colors();
    // Theme: the band, the readable label color and the fitted palettes follow a live switch.
    if (const uint64_t gen = gfx::Theme::get().generation(); gen != themeGen_) {
        themeGen_ = gen;
        band_ = cover::textBand(col.fgPrimary, col.fgSecondary, col.bgBase);
        label_ = cover::readable(col.fgTertiary, col.fgPrimary, band_, 3.f);
        refit();
    }
    // The cover: once its 128 px thumbnail is there (the player bar's; its bytes are then in the disk cache) a 48 px
    // decode on a worker gives the palette.
    std::string url;
    if (t)
        if (const auto* img = catalog::pickImage(t->album.images, 300)) url = img->url;
    if (url != url_ || (url.empty() && !hasPalette_)) {
        url_ = url;
        requested_ = false;
        life_.renew();
        if (url_.empty()) {
            setPalette(cover::paletteFrom(gfx::Theme::get().accentTarget()));
        } else if (url_ == g_last.url) {   // known colours: shown at once
            setPalette(g_last.palette);
            from_ = to_;
            mix_.snap(1);
            requested_ = true;
        }
    }
    if (!url_.empty() && !requested_) {
        auto& images = gfx::ImageCache::get();
        if (images.request(url_, 128, Priority::High)) {
            requested_ = true;
            async(
                Priority::Normal, life_.ref(),
                [u = url_] {
                    const auto px = gfx::ImageCache::decodePixels(u, 48);
                    return cover::extractPalette(px.bgra.data(), px.width, px.height, px.stride);
                },
                [this, u = url_](Result<cover::Palette> p) {
                    if (p) g_last = {u, *p};
                    setPalette(p ? *p : cover::paletteFrom(gfx::Theme::get().accentTarget()));
                    if (auto* w = ctx().window) w->invalidate();
                });
        } else if (images.isFailed(url_, 128)) {
            requested_ = true;
            setPalette(cover::paletteFrom(gfx::Theme::get().accentTarget()));
        }
    }

    // Drift clock: advances only while drifting, by the frame time since the last paint (capped, so a pause in
    // painting never jumps the blobs).
    const double now = ui::frame::now();
#ifdef __ANDROID__
    // A phone keeps it still: every drift step is a whole frame of Now Playing, most of what it cost a phone's CPU.
    const bool drifting = false;
    (void)drift;
#else
    const bool drifting = drift && animationsAllowed();
#endif
    if (drifting && lastPaint_ > 0) driftT_ += std::clamp(now - lastPaint_, 0.0, 150.0) / 1000.0;
    lastPaint_ = now;
    const bool fading = mix_.running();   // (reading it keeps frames coming while it runs)

    const int tw = std::clamp(static_cast<int>(std::ceil(r.w / kDipPerTexel)) + 1, 8, 400);
    const int th = std::clamp(static_cast<int>(std::ceil(r.h / kDipPerTexel)) + 1, 8, 300);
    const uint64_t devGen = gfx::Device::get().generation();
    const bool resized = tw != texW_ || th != texH_ || !field_ || fieldGen_ != devGen;
    if (resized || dirty_ || (fading && now - lastRender_ >= kFadeStepMs) || (drifting && now - lastRender_ >= kDriftStepMs - 4)) {
        const auto t0 = std::chrono::steady_clock::now();
        if (tw != texW_ || th != texH_) {
            texW_ = tw;
            texH_ = th;
            texels_.assign(static_cast<size_t>(tw) * th, 0);
        }
        const cover::Fitted mixed = cover::mix(from_, to_, mix_.value());
#ifdef ST_NATIVE_MAC
        if (!mac::renderMeshBackdrop(texels_.data(), texW_, texH_, mixed, driftT_, Settings::get().grain))
            cover::renderField(texels_.data(), texW_, texH_, mixed, driftT_);
#else
        cover::renderField(texels_.data(), texW_, texH_, mixed, driftT_);
#endif
        const auto* texels = reinterpret_cast<const uint8_t*>(texels_.data());
        if (resized) {
            field_ = gfx::createBitmap(texels, texW_, texH_, texW_ * 4);
            fieldGen_ = devGen;
        } else {
            gfx::updateBitmap(field_.Get(), texels, texW_ * 4);
        }
        lastRender_ = now;
        dirty_ = false;
        ++fieldRenders_;
        ++stats_.renders;
        stats_.renderMs += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        stats_.texelsW = texW_;
        stats_.texelsH = texH_;
    }
    const double next = drifting ? std::max(1.0, kDriftStepMs - (now - lastRender_)) : 0.0;
    const bool grain = Settings::get().grain;
    if (grain) ensureGrain(c);
#if !defined(_WIN32) && !defined(ST_SKIA)
    if (field_ && paintPlate(c, r, grain)) return next;
#endif
    if (field_) {
        // The texel centers span the view (the outer half texels are clamped by the filter).
        const auto sz = field_->GetSize();
        const Rect src{0.5f, 0.5f, sz.width - 1.f, sz.height - 1.f};
        c.drawBitmap(field_.Get(), r, 1.f, gfx::Interp::Linear, &src);
    } else {
        c.fillRect(r, col.bgBase);
    }
    if (grain && grainTile_) c.fillTiled(r, grainTile_.Get());   // one grain texel per physical pixel
    return next;
}

#if !defined(_WIN32) && !defined(ST_SKIA)
bool CoverBackdrop::paintPlate(Canvas& c, const Rect& r, bool grain) {
    const float s = c.scale();
    const int pw = static_cast<int>(std::lround(r.w * s)), ph = static_cast<int>(std::lround(r.h * s));
    if (pw <= 0 || ph <= 0 || s <= 0) return false;
    if (!plate_ || plate_->width() != pw || plate_->height() != ph || plateScale_ != s) {
        plate_ = std::make_unique<gfx::Offscreen>(pw, ph, s);
        plateScale_ = s;
        plateRenders_ = ~0ull;
    }
    const bool withGrain = grain && grainTile_;
    if (plateRenders_ != fieldRenders_ || plateGrain_ != withGrain || (withGrain && plateGrainGen_ != grainGen_)) {
        Canvas* pc = plate_->begin();   // drawn again in place (nothing holds its last bitmap)
        if (!pc) {
            plate_.reset();
            return false;
        }
        const Rect local{0, 0, pw / s, ph / s};
        const auto sz = field_->GetSize();
        const Rect src{0.5f, 0.5f, sz.width - 1.f, sz.height - 1.f};
        pc->drawBitmap(field_.Get(), local, 1.f, gfx::Interp::Linear, &src);
        if (withGrain) pc->fillTiled(local, grainTile_.Get());
        if (!plate_->end()) {
            plate_.reset();
            return false;
        }
        plateRenders_ = fieldRenders_;
        plateGrain_ = withGrain;
        plateGrainGen_ = grainGen_;
    }
    const gfx::BitmapPtr bmp = plate_->bitmap();
    if (!bmp) return false;
    c.drawBitmap(bmp.Get(), {r.x, r.y, pw / s, ph / s}, 1.f, gfx::Interp::Nearest);   // device pixel for pixel
    return true;
}
#endif

void CoverBackdrop::release() {
    life_.renew();
    field_.Reset();
    grainTile_.Reset();
#if !defined(_WIN32) && !defined(ST_SKIA)
    plate_.reset();
#endif
    texels_.clear();
    texels_.shrink_to_fit();
    texW_ = texH_ = 0;
    url_.clear();
    requested_ = false;
    hasPalette_ = false;
    themeGen_ = ~0ull;   // refit (to the plain ground) at the next paint
    lastPaint_ = 0;
    lastRender_ = -1e9;
    dirty_ = true;
}

CoverBackdrop::Stats CoverBackdrop::takeStats() {
    Stats s = stats_;
    stats_ = {};
    stats_.texelsW = texW_;
    stats_.texelsH = texH_;
    return s;
}

} // namespace st::app
