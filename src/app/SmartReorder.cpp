#include "app/SmartReorder.h"

#include "app/AppContext.h"
#include "app/Bpm.h"
#include "app/Components.h"
#include "app/Display.h"
#include "app/SmartOrder.h"
#include "audio/KeyNotation.h"
#include "player/Player.h"
#include "core/Async.h"
#include "core/I18n.h"
#include "core/Utf.h"
#include "gfx/Theme.h"
#include "ui/Controls.h"
#include "ui/Layout.h"
#include "ui/Popups.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <memory>
#include <numeric>
#include <unordered_map>

namespace st::app::smartreorder {

using catalog::Track;
using gfx::accent;
using gfx::colors;
namespace type = gfx::type;

namespace {

constexpr float kColGap = 24;          // between the two orders
constexpr float kListMax = 330;        // the lists' height at most (they scroll)
constexpr float kChartH = 60;          // the energy lines with their label row
constexpr float kHeadH = 18;           // "ŞİMDİKİ SIRA" / "YENİ SIRA"
constexpr float kIndexW = 26, kKeyW = 56, kBpmW = 30;
constexpr int kSyncMax = 400;          // up to this many songs the order is computed at once, more on a worker
constexpr gfx::TextStyle kTitle{13, 600, 1.3f, 0};

uint64_t fnv(std::string_view s) {
    uint64_t h = 1469598103934665603ull;
    for (const unsigned char c : s) {
        h ^= c;
        h *= 1099511628211ull;
    }
    return h;
}

flow::Item itemOf(const bpm::Music& m, const Track& t) {
    flow::Item it;
    it.bpm = m.bpm;
    it.key = m.key;
    it.keyConfidence = m.keyConfidence;
    it.energy = m.energy;
    it.tie = fnv(t.id);
    return it;
}

bool sameFacts(const flow::Item& a, const flow::Item& b) {
    return a.bpm == b.bpm && a.key == b.key && a.keyConfidence == b.keyConfidence && a.energy == b.energy;
}

// Worth an analysis: the tempo unknown, or the key never looked for (a tempo tag alone).
bool incomplete(const bpm::Music& m) { return m.bpm <= 0 || (m.key < 0 && !m.keyLooked); }

// "16 MB" / "1,2 GB" (the units are texts of their own: "Mo", "МБ").
std::wstring sizeText(int64_t bytes) {
    const double mb = static_cast<double>(std::max<int64_t>(0, bytes)) / 1048576.0;
    wchar_t b[32];
    if (mb >= 1024) {
        swprintf(b, 32, L"%.1f", mb / 1024.0);
        std::wstring n = b;
        std::replace(n.begin(), n.end(), L'.', i18n::decimalSeparator());
        return i18n::format(tr(L"{} GB"), {n});
    }
    swprintf(b, 32, L"%.0f", std::max(1.0, mb));
    return i18n::format(tr(L"{} MB"), {b});
}

// What the dialog works on: the songs, what is known of them, the order it gives.
struct Model {
    std::vector<Track> tracks;
    std::optional<Track> anchor;
    std::vector<flow::Item> items;     // per track
    std::vector<bpm::Music> music;     // per track
    std::optional<flow::Item> anchorItem;
    std::vector<int> order;            // the new order (indexes into tracks); empty until the first result
    int known = 0;                     // order[0, known) are ordered, the rest the unknown songs in their order
    uint64_t factsRev = 0;             // bumps when items change (the rows' texts are made again)

    int keyAt(int t) const { return t == -2 ? (anchorItem ? anchorItem->key : -1) : t >= 0 ? items[t].key : -1; }
    // Transitions whose two keys are known, and how many of them go well together (the anchor before the first).
    std::pair<int, int> transitions(const std::vector<int>& seq) const {
        int good = 0, pairs = 0;
        int prev = anchorItem ? -2 : -1;
        for (const int t : seq) {
            const int a = keyAt(prev), b = keyAt(t);
            if (a >= 0 && b >= 0) {
                ++pairs;
                if (audio::key::compatible(a, b)) ++good;
            }
            prev = t;
        }
        return {good, pairs};
    }
};

std::vector<int> identity(size_t n) {
    std::vector<int> v(n);
    std::iota(v.begin(), v.end(), 0);
    return v;
}

// ---- the two orders side by side, one row per place (painted, only the rows in view) ----------------------------------
class OrderList : public ui::Widget {
public:
    explicit OrderList(std::shared_ptr<Model> m) : m_(std::move(m)) {}

    static float rowHeight() { return display::compactLists() ? 36.f : 42.f; }
    float preferredHeight(float) override { return static_cast<float>(m_->tracks.size()) * rowHeight(); }

    void paint(Canvas& c) override {
        const Rect r = rect();
        const int n = static_cast<int>(m_->tracks.size());
        syncTexts();
        const float rowH = rowHeight();
        const Rect vis = c.clip();
        const int first = std::max(0, static_cast<int>((vis.y - r.y) / rowH));
        const int last = std::min(n - 1, static_cast<int>((vis.bottom() - r.y) / rowH));
        const float colW = std::floor((r.w - kColGap) * 0.5f);
        const float rightX = r.x + colW + kColGap, rightW = r.w - colW - kColGap - 8;   // the scrollbar's lane
        const int start = m_->anchorItem ? -2 : -1;
        for (int i = first; i <= last; ++i) {
            const float y = r.y + static_cast<float>(i) * rowH;
            cell(c, {r.x, y, colW, rowH}, i, i, i > 0 ? i - 1 : start, 1.f);
            if (i >= static_cast<int>(m_->order.size())) continue;
            if (i == m_->known && i > 0) c.hline(rightX, rightX + rightW, y + 0.5f, colors().hairDefault);
            cell(c, {rightX, y, rightW, rowH}, i, m_->order[i], i > 0 ? m_->order[i - 1] : start, i >= m_->known ? 0.5f : 1.f);
        }
    }

private:
    struct Texts {
        gfx::Text title, artist, key, bpm;
        bool hasKey = false, hasBpm = false;
    };

    void syncTexts() {
        if (rev_ == m_->factsRev && texts_.size() == m_->tracks.size()) return;
        rev_ = m_->factsRev;
        gfx::TextOptions right;
        right.align = gfx::TextAlign::Trailing;
        texts_.resize(m_->tracks.size());
        for (size_t i = 0; i < m_->tracks.size(); ++i) {
            const Track& t = m_->tracks[i];
            Texts& x = texts_[i];
            if (x.title.empty()) {
                x.title = gfx::Text(toWide(t.name), kTitle);
                x.artist = gfx::Text(toWide(t.artistLine()), type::caption);
            }
            const flow::Item& it = m_->items[i];
            x.hasKey = it.key >= 0;
            x.hasBpm = it.bpm > 0;
            x.key = gfx::Text(x.hasKey ? bpm::keyText(it.key) : std::wstring(), type::monoBadge);
            x.bpm = gfx::Text(x.hasBpm ? std::to_wstring(static_cast<int>(std::lround(it.bpm))) : std::wstring(L"—"),
                              type::monoMeta, right);
        }
        if (index_.size() != m_->tracks.size()) {
            index_.clear();
            for (size_t i = 0; i < m_->tracks.size(); ++i) index_.emplace_back(std::to_wstring(i + 1), type::monoMeta, right);
        }
    }

    // A song at a place: its number, title over artists, the key (accent: it goes well with the song before), BPM.
    void cell(Canvas& c, const Rect& rc, int place, int t, int prev, float alpha) {
        const auto& col = colors();
        Texts& x = texts_[static_cast<size_t>(t)];
        c.text(index_[static_cast<size_t>(place)], {rc.x, rc.y, kIndexW, rc.h}, col.fgTertiary.mulAlpha(alpha), gfx::VAlign::Center);
        const float right = rc.right();
        c.text(x.bpm, {right - kBpmW, rc.y, kBpmW, rc.h}, (x.hasBpm ? col.fgSecondary : col.fgTertiary).mulAlpha(alpha),
               gfx::VAlign::Center);
        const float keyRight = right - kBpmW - 10;
        if (x.hasKey) {
            const int a = m_->keyAt(prev), b = m_->items[static_cast<size_t>(t)].key;
            const bool good = a >= 0 && audio::key::compatible(a, b);
            const float bw = badge::width(x.key);
            badge::draw(c, keyRight - bw, rc.cy(), x.key, good ? badge::Tone::Accent : badge::Tone::Neutral);
        } else {
            c.hline(keyRight - 10, keyRight - 4, std::round(rc.cy()) + 0.5f, col.fgTertiary.mulAlpha(0.6f * alpha));
        }
        const float tx = rc.x + kIndexW + 12, tw = keyRight - kKeyW - 8 - tx;
        if (tw <= 20) return;
        const float lineA = kTitle.size * kTitle.lineHeight;
        const float lineB = x.artist.empty() ? 0.f : type::caption.size * type::caption.lineHeight;   // a file: no artist
        const float top = std::round(rc.y + (rc.h - lineA - lineB) * 0.5f);
        c.text(x.title, {tx, top, tw, lineA}, col.fgPrimary.mulAlpha(alpha));
        if (lineB > 0) c.text(x.artist, {tx, top + lineA, tw, lineB}, col.fgSecondary.mulAlpha(alpha));
    }

    std::shared_ptr<Model> m_;
    std::vector<Texts> texts_;
    std::vector<gfx::Text> index_;
    uint64_t rev_ = ~0ull;
};

// ---- the dialog's body ---------------------------------------------------------------------------------------------
class Preview : public ui::Widget {
public:
    Preview(Target target, std::shared_ptr<bool> started) : m_(std::make_shared<Model>()), started_(std::move(started)) {
        m_->tracks = std::move(target.tracks);
        m_->anchor = std::move(target.anchor);
        summary_ = add<ui::Label>(std::wstring(), type::secondary, ui::Tone::Secondary);
        summary_->setWrap(true);
        scroll_ = add<ui::ScrollView>();
        list_ = scroll_->setContent<OrderList>(m_);
        line1_ = add<ui::Label>(std::wstring(), type::secondary, ui::Tone::Primary);
        line1_->setWrap(true);
        line2_ = add<ui::Label>(std::wstring(), type::caption, ui::Tone::Tertiary);
        line2_->setWrap(true);
        fetch_ = add<ui::Toggle>();
        fetch_->setOn(true, false);
        fetch_->onChange = [this](bool) { updateTexts(); };
        fetchLabel_ = add<ui::Label>(tr(L"Bu bilgisayarda olmayanları indir"), type::secondary, ui::Tone::Secondary);
        action_ = add<ui::Button>(ui::ButtonKind::Secondary, tr(L"Analiz et"));
        action_->onClick = [this] { running() ? stop() : analyse(); };
        chartLabel_ = gfx::Text(tr(L"Enerji"), type::monoLabel);
        nowLabel_ = gfx::Text(tr(L"Şimdiki sıra"), type::monoLabel);
        newLabel_ = gfx::Text(tr(L"Yeni sıra"), type::monoLabel);
        gfx::TextOptions right;
        right.align = gfx::TextAlign::Trailing;
        nowStat_ = gfx::Text({}, type::monoLabel, right);
        newStat_ = gfx::Text({}, type::monoLabel, right);
        onPc_ = bpm::onThisPc(m_->tracks);
        bpm::subscribe(life_.ref(), [this] { refresh(); });
        refresh();
    }

    std::function<void()> onStateChanged;   // canApply() may have changed

    bool canApply() const {
        return m_->known >= 2 && !m_->order.empty() && m_->order != identity(m_->tracks.size());
    }
    const std::vector<int>& order() const { return m_->order; }

    // The lists take what the window leaves: the dialog shows at most its height - 160 DIP, of which its title, the
    // line under it, the gaps and the footer take about 250 (the body is laid out at this height, not clipped to it).
    float preferredHeight(float w) override {
        const float rowH = OrderList::rowHeight();
        float list = std::min(kListMax, static_cast<float>(m_->tracks.size()) * rowH);
        const float fixed = fixedHeight(w);
        for (const ui::Widget* p = parent(); p; p = p->parent())
            if (dynamic_cast<const ui::Dialog*>(p)) {
                list = std::min(list, std::max(rowH * 2, p->rect().h - 250 - fixed));
                break;
            }
        return fixed + list;
    }

    void layout() override {
        const float w = rect().w;
        float y = 0;
        const float sh = summary_->preferredHeight(w);
        summary_->setRect({0, y, w, sh});
        y += sh;
        chart_ = {};
        if (chartShown()) {
            chart_ = {0, y + 16, w, kChartH};
            y += 16 + kChartH;
        }
        headY_ = y + 18;
        y += 18 + kHeadH + 6;
        const float box = boxShown() ? 16 + boxHeight(w) : 0.f;
        const float listH = std::max(OrderList::rowHeight() * 2, rect().h - y - box);
        scroll_->setRect({0, y, w, listH});
        scroll_->contentChanged();
        y += listH;
        box_ = {};
        const bool shown = boxShown();
        for (ui::Widget* x : {static_cast<ui::Widget*>(line1_), static_cast<ui::Widget*>(line2_)}) x->setVisible(shown);
        if (!shown) {
            for (ui::Widget* x : {static_cast<ui::Widget*>(fetch_), static_cast<ui::Widget*>(fetchLabel_),
                                  static_cast<ui::Widget*>(action_)})
                x->setVisible(false);
            return;
        }
        box_ = {0, y + 16, w, boxHeight(w)};
        const float inner = w - 28;
        float by = box_.y + 12;
        const float h1 = line1_->preferredHeight(inner);
        line1_->setRect({14, by, inner, h1});
        by += h1;
        if (!line2_->text().empty()) {
            const float h2 = line2_->preferredHeight(inner);
            line2_->setRect({14, by + 2, inner, h2});
            by += 2 + h2;
        }
        const bool controls = controlsShown();
        action_->setVisible(controls);
        const bool toggle = controls && !running() && remote_ > 0;
        fetch_->setVisible(toggle);
        fetchLabel_->setVisible(toggle);
        if (!controls) return;
        by += 10;
        const float bw = std::max(96.f, action_->naturalWidth());
        action_->setRect({w - 14 - bw, by, bw, 36});
        if (toggle) {
            fetch_->setRect({14, by + 7, 40, 22});
            const float lx = 14 + 40 + 10;
            fetchLabel_->setRect({lx, by, std::max(0.f, w - 14 - bw - 12 - lx), 36});
        }
    }

    void paint(Canvas& c) override {
        const Rect r = rect();
        const auto& col = colors();
        if (!chart_.empty()) paintChart(c, chart_.offset(r.x, r.y));
        // The column heads, each with its count of key transitions that go well together.
        const float colW = std::floor((r.w - kColGap) * 0.5f);
        const float hy = r.y + headY_;
        c.text(nowLabel_, {r.x, hy, colW * 0.5f, kHeadH}, col.fgTertiary, gfx::VAlign::Center);
        c.text(nowStat_, {r.x + colW * 0.4f, hy, colW * 0.6f, kHeadH}, col.fgTertiary, gfx::VAlign::Center);
        const float rx = r.x + colW + kColGap, rw = r.w - colW - kColGap - 8;
        c.text(newLabel_, {rx, hy, rw * 0.5f, kHeadH}, col.fgTertiary, gfx::VAlign::Center);
        c.text(newStat_, {rx + rw * 0.4f, hy, rw * 0.6f, kHeadH}, better_ ? accent().base : col.fgTertiary, gfx::VAlign::Center);
        c.hline(r.x, r.right(), hy + kHeadH + 3.5f, col.hairSubtle);
        if (!box_.empty()) {
            const Rect b = box_.offset(r.x, r.y);
            c.strokeRounded(b.inset(0.5f), gfx::radii().surface, col.hairDefault);
            if (const auto p = bpm::nowProgress(); running() && p.total > 0) {   // a 2 DIP line along the bottom
                const float f = std::clamp(static_cast<float>(p.done) / static_cast<float>(p.total), 0.f, 1.f);
                c.fillRect({b.x + 1, b.bottom() - 3, (b.w - 2) * f, 2}, accent().base);
            }
        }
        paintChildren(c);
    }

private:
    bool running() const { return *started_ && bpm::nowProgress().running; }

    void refresh() {
        if (bpm::revision() != rev_ || m_->items.empty()) {
            rev_ = bpm::revision();
            const size_t n = m_->tracks.size();
            std::vector<flow::Item> items(n);
            std::vector<bpm::Music> music(n);
            for (size_t i = 0; i < n; ++i) {
                music[i] = bpm::music(m_->tracks[i]);
                items[i] = itemOf(music[i], m_->tracks[i]);
            }
            std::optional<flow::Item> anchor;
            if (m_->anchor) anchor = itemOf(bpm::music(*m_->anchor), *m_->anchor);
            const bool changed = items.size() != m_->items.size() ||
                                 !std::equal(items.begin(), items.end(), m_->items.begin(), sameFacts) ||
                                 anchor.has_value() != m_->anchorItem.has_value() ||
                                 (anchor && !sameFacts(*anchor, *m_->anchorItem));
            m_->music = std::move(music);
            if (changed) {
                m_->items = std::move(items);
                m_->anchorItem = anchor;
                ++m_->factsRev;
                reorder();
            }
        }
        // A round that ended: the song cache may hold more now.
        const bool run = running();
        if (wasRunning_ && !run) onPc_ = bpm::onThisPc(m_->tracks);
        wasRunning_ = run;
        updateTexts();
    }

    void reorder() {
        flow::Options opts;
        opts.anchor = m_->anchorItem;
        const int gen = ++gen_;
        auto land = [this, gen](flow::Result res) {
            if (gen != gen_) return;
            m_->order = std::move(res.order);
            m_->known = res.known;
            const auto now = m_->transitions(identity(m_->tracks.size()));
            const auto next = m_->transitions(std::vector<int>(m_->order.begin(), m_->order.begin() + m_->known));
            // Only where keys are known (else no count at all).
            nowStat_.setText(now.second > 0 ? i18n::plural(L"{} uyumlu geçiş", now.first) : std::wstring());
            newStat_.setText(next.second > 0 ? i18n::plural(L"{} uyumlu geçiş", next.first) : std::wstring());
            better_ = next.first > now.first;
            makeCurves();
            list_->invalidate();
            updateTexts();
            if (onStateChanged) onStateChanged();
        };
        if (static_cast<int>(m_->items.size()) <= kSyncMax) {
            land(flow::order(m_->items, opts));
            return;
        }
        async(Priority::High, life_.ref(), [items = m_->items, opts] { return flow::order(items, opts); },
              [land](Result<flow::Result> r) {
                  if (r) land(std::move(*r));
              });
    }

    // The energy of both orders, smoothed over a few places (the trend, not each song).
    void makeCurves() {
        const size_t n = m_->tracks.size();
        auto curveOf = [&](const std::vector<int>& seq) {
            std::vector<float> raw(seq.size(), -1.f), out(seq.size(), -1.f);
            for (size_t k = 0; k < seq.size(); ++k) raw[k] = flow::energyOf(m_->items[static_cast<size_t>(seq[k])]);
            const int half = std::max(1, static_cast<int>(seq.size()) / 24);
            for (size_t k = 0; k < seq.size(); ++k) {
                if (raw[k] < 0) continue;
                double sum = 0;
                int cnt = 0;
                for (int j = std::max(0, static_cast<int>(k) - half); j <= std::min(static_cast<int>(seq.size()) - 1, static_cast<int>(k) + half); ++j)
                    if (raw[static_cast<size_t>(j)] >= 0) {
                        sum += raw[static_cast<size_t>(j)];
                        ++cnt;
                    }
                out[k] = static_cast<float>(sum / cnt);
            }
            return out;
        };
        nowCurve_ = curveOf(identity(n));
        newCurve_ = m_->order.size() == n ? curveOf(m_->order) : std::vector<float>{};
        lo_ = 1;
        hi_ = 0;
        int count = 0;
        for (const auto* v : {&nowCurve_, &newCurve_})
            for (const float e : *v)
                if (e >= 0) {
                    lo_ = std::min(lo_, e);
                    hi_ = std::max(hi_, e);
                    ++count;
                }
        curves_ = n >= 4 && count >= 6 && hi_ > lo_;
    }

    bool chartShown() const { return curves_; }

    void paintChart(Canvas& c, const Rect& cr) {
        const auto& col = colors();
        c.text(chartLabel_, {cr.x, cr.y, 200, 14}, col.fgTertiary, gfx::VAlign::Center);
        // The legend at the right: a short line of each colour before its order's name.
        float lx = cr.right();
        for (int k = 1; k >= 0; --k) {
            gfx::Text& t = k == 0 ? nowLabel_ : newLabel_;
            const float tw = std::ceil(t.measure().w);
            lx -= tw;
            c.text(t, {lx, cr.y, tw + 1, 14}, col.fgTertiary, gfx::VAlign::Center);
            lx -= 20;
            c.hline(lx, lx + 14, cr.y + 7.5f, k == 0 ? col.fgTertiary : accent().base, k == 0 ? 1.25f : 2.f);
            lx -= 16;
        }
        const Rect plot{cr.x, cr.y + 22, cr.w, cr.h - 22};
        c.hline(plot.x, plot.right(), plot.bottom() - 0.5f, col.hairSubtle);
        auto series = [&](const std::vector<float>& v, const Color& ink, float width) {
            if (v.size() < 2) return;
            std::vector<gfx::Point> run;
            auto flush = [&] {
                if (run.size() >= 2) c.polyline(run.data(), run.size(), ink, width);
                run.clear();
            };
            const float span = hi_ - lo_;
            for (size_t k = 0; k < v.size(); ++k) {
                if (v[k] < 0) {
                    flush();
                    continue;
                }
                const float x = plot.x + plot.w * static_cast<float>(k) / static_cast<float>(v.size() - 1);
                const float y = plot.bottom() - 3 - (v[k] - lo_) / span * (plot.h - 6);
                run.push_back({x, y});
            }
            flush();
        };
        series(nowCurve_, col.fgTertiary, 1.25f);
        series(newCurve_, accent().base, 2.f);
    }

    // ---- the analysis box: what isn't known, and "Analiz et" ----------------------------------------------------------
    void updateTexts() {
        const int n = static_cast<int>(m_->tracks.size());
        std::wstring s = tr(L"Ton uyumuna, tempoya ve enerjiye göre: sakin başlar, yükselir, yumuşak biter.");
        if (m_->order.empty()) s += L" " + std::wstring(tr(L"Sıralanıyor…"));
        else if (m_->known < 2) s += L" " + std::wstring(tr(L"Sıralamak için en az iki şarkının tonu ya da temposu bilinmeli."));
        else if (!canApply()) s += L" " + std::wstring(tr(L"Liste zaten bu sırada."));
        summary_->setText(s);

        // Songs worth an analysis, and where their audio would come from.
        missing_ = local_ = remote_ = 0;
        for (size_t i = 0; i < m_->music.size(); ++i) {
            if (!incomplete(m_->music[i])) continue;
            ++missing_;
            if (onPc_[i]) ++local_;
            else if (bpm::fetchable(m_->tracks[i])) ++remote_;
        }
        const int unknown = m_->order.empty() ? 0 : n - m_->known;
        std::wstring l1, l2;
        if (unknown > 0) l1 = i18n::plural(L"Tonu ve temposu bilinmeyen {} şarkı sona, eski sıralarıyla eklenir.", unknown);
        else if (missing_ > 0) l1 = i18n::plural(L"{} şarkının tonu ya da temposu eksik.", missing_);
        const auto p = bpm::nowProgress();
        if (running()) {
            l2 = i18n::format(tr(L"Analiz ediliyor: {} / {}"), {std::to_wstring(p.done), std::to_wstring(p.total)});
            if (p.fetched > 0) l2 += L" · " + i18n::format(tr(L"{} indirildi"), {sizeText(p.bytes)});
            if (l1.empty()) l1 = tr(L"Şarkılar analiz ediliyor.");
        } else if (*started_ && p.total > 0) {   // the round this dialog started is over
            if (p.gaveUp) l2 = tr(L"YouTube istekleri geri çeviriyor; kalanlar indirilmedi. Biraz sonra yeniden dene.");
            else if (p.failed > 0) l2 = i18n::plural(L"Analiz bitti; {} şarkı analiz edilemedi.", p.failed);
            else l2 = tr(L"Analiz bitti.");
            if (l1.empty()) l1 = tr(L"Bütün şarkıların tonu ve temposu biliniyor.");
        } else if (missing_ > 0) {
            std::vector<std::wstring> parts;
            if (local_ > 0) parts.push_back(i18n::plural(L"{} şarkı bu bilgisayarda analiz edilir", local_));
            if (remote_ > 0)
                parts.push_back(i18n::plural(L"{} şarkının sesi YouTube'dan indirilir: şarkı başına ~{}, toplam ~{}", remote_,
                                             {std::to_wstring(remote_), sizeText(bpm::kFetchBytesEstimate),
                                              sizeText(bpm::kFetchBytesEstimate * remote_)}));
            if (local_ + remote_ < missing_)
                parts.push_back(i18n::plural(L"{} şarkı analiz edilemez", missing_ - local_ - remote_));
            for (const auto& x : parts) l2 += (l2.empty() ? L"" : L" · ") + x;
            if (!l2.empty()) l2 += L".";
        }
        line1_->setText(l1);
        line2_->setText(l2);
        action_->setLabel(running() ? tr(L"Durdur") : tr(L"Analiz et"));
        action_->setEnabled(running() || local_ > 0 || (remote_ > 0 && fetch_->on()));
        requestLayout();   // up to the dialog: it fits its body again
        invalidate();
    }

    bool boxShown() const { return !line1_->text().empty() || !line2_->text().empty(); }
    bool controlsShown() const { return running() || local_ + remote_ > 0; }

    float boxHeight(float w) {
        const float inner = w - 28;
        float h = 12 + line1_->preferredHeight(inner);
        if (!line2_->text().empty()) h += 2 + line2_->preferredHeight(inner);
        if (controlsShown()) h += 10 + 36;
        return h + 12;
    }

    float fixedHeight(float w) {
        float h = summary_->preferredHeight(w);
        if (chartShown()) h += 16 + kChartH;
        h += 18 + kHeadH + 6;
        if (boxShown()) h += 16 + boxHeight(w);
        return h;
    }

    void analyse() {
        std::vector<Track> songs;
        for (size_t i = 0; i < m_->music.size(); ++i)
            if (incomplete(m_->music[i]) && (onPc_[i] || (fetch_->on() && bpm::fetchable(m_->tracks[i]))))
                songs.push_back(m_->tracks[i]);
        if (songs.empty()) return;
        *started_ = true;
        bpm::analyseNow(songs, fetch_->on() && remote_ > 0);
        updateTexts();
    }

    void stop() {
        bpm::cancelNow();
        *started_ = false;
        updateTexts();
    }

    std::shared_ptr<Model> m_;
    std::shared_ptr<bool> started_;   // this dialog started an analysis (closing it stops it)
    ui::Label *summary_, *line1_, *line2_, *fetchLabel_;
    ui::ScrollView* scroll_;
    OrderList* list_;
    ui::Toggle* fetch_;
    ui::Button* action_;
    gfx::Text chartLabel_, nowLabel_, newLabel_, nowStat_, newStat_;
    std::vector<float> nowCurve_, newCurve_;
    float lo_ = 0, hi_ = 1;
    bool curves_ = false, better_ = false, wasRunning_ = false;
    std::vector<bool> onPc_;
    int missing_ = 0, local_ = 0, remote_ = 0;
    Rect chart_{}, box_{};
    float headY_ = 0;
    uint64_t rev_ = ~0ull;
    int gen_ = 0;
    Lifetime life_;
};

// The queue's slots Akıllı sırala works on: the last run of songs from the playing list (not user-queued), else the
// user-queued ones. As play-order slots [from, to).
struct QueueRun {
    int from = 0, to = 0;
};
std::optional<QueueRun> queueRun() {
    auto* p = ctx().player;
    if (!p || p->commandFilter || p->currentOrderIndex() < 0) return std::nullopt;
    const int cur = p->currentOrderIndex(), n = static_cast<int>(p->order().size());
    auto queuedAt = [p](int slot) { return p->items()[static_cast<size_t>(p->order()[static_cast<size_t>(slot)])].queued; };
    QueueRun run{n, n};
    while (run.from > cur + 1 && !queuedAt(run.from - 1)) --run.from;
    if (run.from == run.to) {   // nothing from the list: the queued songs
        run.from = cur + 1;
        while (run.to > run.from && !queuedAt(run.to - 1)) --run.to;
    }
    if (run.to - run.from < 2) return std::nullopt;
    return run;
}

} // namespace

bool queueAvailable() { return queueRun().has_value(); }

void openQueue() {
    const auto run = queueRun();
    auto* p = ctx().player;
    if (!run || !p) return;
    Target t;
    t.title = p->context().name.empty() ? std::wstring(tr(L"Sıradaki")) : p->context().name;
    std::vector<int> slots;     // items() indexes of the run's slots, in play order
    std::vector<std::string> ids;
    for (int s = run->from; s < run->to; ++s) {
        const int item = p->order()[static_cast<size_t>(s)];
        slots.push_back(item);
        ids.push_back(p->items()[static_cast<size_t>(item)].id);
        t.tracks.push_back(p->items()[static_cast<size_t>(item)]);
    }
    t.anchor = p->items()[static_cast<size_t>(p->order()[static_cast<size_t>(run->from - 1)])];
    t.apply = [slots, ids](const std::vector<int>& order, std::function<void(bool)> done) {
        auto* pl = ctx().player;
        const int cur = pl ? pl->currentOrderIndex() : -1;
        if (cur < 0 || order.size() != slots.size()) {
            done(false);
            return;
        }
        // The same songs still (a new list playing since may have as many), next to each other after the playing one
        // in any order (as before, or as the last apply left them).
        std::vector<int> upcoming(pl->order().begin() + cur + 1, pl->order().end());
        std::unordered_map<int, size_t> at;
        for (size_t k = 0; k < upcoming.size(); ++k) at.emplace(upcoming[k], k);
        size_t lo = upcoming.size(), hi = 0;
        for (size_t k = 0; k < slots.size(); ++k) {
            const auto it = at.find(slots[k]);
            if (it == at.end() || static_cast<size_t>(slots[k]) >= pl->items().size() ||
                pl->items()[static_cast<size_t>(slots[k])].id != ids[k]) {
                done(false);
                return;
            }
            lo = std::min(lo, it->second);
            hi = std::max(hi, it->second);
        }
        if (hi - lo + 1 != slots.size()) {
            done(false);
            return;
        }
        for (size_t k = 0; k < order.size(); ++k) upcoming[lo + k] = slots[static_cast<size_t>(order[k])];
        done(pl->reorderUpcoming(upcoming));
    };
    open(std::move(t));
}

void open(Target target) {
    if (!ctx().window || target.tracks.size() < 2 || !target.apply) return;
    const size_t n = target.tracks.size();
    std::wstring sub = target.title;
    sub += (sub.empty() ? L"" : L" · ") + i18n::plural(L"{} şarkı", static_cast<long long>(n));
    auto* d = ui::Dialog::open(ctx().window, tr(L"Akıllı sırala"), sub, 760);
    if (!d) return;
    auto started = std::make_shared<bool>(false);
    auto apply = target.apply;
    auto* preview = d->body()->add<Preview>(std::move(target), started);
    d->addButton(tr(L"Vazgeç"), ui::ButtonKind::Ghost, {});
    auto* ok = d->addButton(tr(L"Uygula"), ui::ButtonKind::Primary, [preview, apply, n] {
        const std::vector<int> order = preview->order();
        if (order.size() != n) return;
        apply(order, [apply, n](bool done) {
            if (!done) {
                toast(tr(L"Yeni sıra uygulanamadı"), true);
                return;
            }
            ui::Toasts::show(ctx().window, tr(L"Yeni sıra uygulandı"), ui::ToastKind::Info, tr(L"Eski sıraya dön"), [apply, n] {
                apply(identity(n), [](bool back) {
                    if (!back) toast(tr(L"Eski sıra geri getirilemedi"), true);
                });
            });
        });
    });
    ok->setEnabled(preview->canApply());
    preview->onStateChanged = [ok, preview] { ok->setEnabled(preview->canApply()); };
    d->onClosed = [started] {
        if (*started) bpm::cancelNow();   // what was measured stays; the rest isn't fetched
        *started = false;
    };
}

} // namespace st::app::smartreorder
