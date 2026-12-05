#include "app/StreamQuality.h"

#include "core/I18n.h"
#include "core/Utf.h"

namespace st::app::streamquality {

namespace {

bool startsWith(std::string_view s, std::string_view prefix) { return s.substr(0, prefix.size()) == prefix; }

} // namespace

std::wstring codecName(std::string_view codec) {
    if (codec.empty()) return {};
    if (codec == "opus") return L"OPUS";
    if (codec == "mp3" || codec == "mpeg" || startsWith(codec, "mp4a.6b") || startsWith(codec, "mp4a.69")) return L"MP3";
    if (startsWith(codec, "mp4a")) return L"AAC";
    if (codec == "vorbis") return L"VORBIS";
    return toUpperData(toWide(codec));
}

std::wstring badgeLabel(const Stream& s) {
    const std::wstring codec = codecName(s.codec);
    if (codec.empty()) return {};
    return s.bitrateKbps <= 0 ? codec : codec + L" · " + std::to_wstring(s.bitrateKbps) + L" kbps";
}

std::wstring sourceName(std::string_view source) {
    if (source == "youtube") return L"YouTube";
    if (source == "soundcloud") return L"SoundCloud";
    if (source == "cache") return tr(L"Önbellek");
    if (startsWith(source, "piped ") || startsWith(source, "invidious ")) {
        const auto host = source.substr(source.find(' ') + 1);
        return i18n::format(tr(L"Yedek kaynak · {}"), {toWide(host)});
    }
    return toWide(source);
}

std::wstring shortfall(const Stream& s, AudioQuality chosen, Session session) {
    if (chosen == AudioQuality::Normal) return {};
    if (s.source == "soundcloud") return tr(L"YouTube'da çalınamadı: SoundCloud'dan daha düşük kalitede çalıyor");
    if (s.bitrateKbps > 0 && s.bitrateKbps < kFullBitrateKbps) return tr(L"Bu şarkının daha yüksek kalitesi yok");
    if (chosen != AudioQuality::Max || isPremium(s)) return {};
    // Maksimum without YouTube Premium's stream: say why.
    if (session == Session::None) return tr(L"Maksimum için YouTube Music'e giriş yap (Ayarlar › Bağlantılar)");
    if (session == Session::Refused) return tr(L"YouTube Music oturumu kabul edilmedi: yeniden giriş yap");
    if (s.source != "youtube" && s.source != "cache") return tr(L"Yedek kaynaktan çalıyor: Maksimum kalite yok");
    if (session == Session::NoPremium) return tr(L"Bu hesapta YouTube Premium görünmüyor");
    return tr(L"Bu şarkının Maksimum sürümü yok");
}

std::wstring describe(const Stream& s) {
    std::wstring codec = codecName(s.codec);
    if (codec == L"OPUS") codec = L"Opus";
    if (codec == L"VORBIS") codec = L"Vorbis";
    std::wstring text = s.bitrateKbps > 0 ? codec + L" " + std::to_wstring(s.bitrateKbps) + L" kbps" : codec;
    if (isPremium(s)) text = levelName(AudioQuality::Max) + L" · " + text;
    if (!s.source.empty()) text += L" · " + sourceName(s.source);
    return text;
}

std::wstring tooltip(const Stream& s, AudioQuality chosen, Session session) {
    std::wstring text = describe(s);
    if (const std::wstring why = shortfall(s, chosen, session); !why.empty()) text += L" · " + why;
    return text;
}

std::wstring levelName(AudioQuality q) {
    switch (q) {
    case AudioQuality::Max: return tr(L"Maksimum");
    case AudioQuality::High: return tr(L"Yüksek");
    case AudioQuality::Normal: break;
    }
    return tr(L"Veri tasarrufu");
}

std::wstring levelHint(AudioQuality q) {
    switch (q) {
    case AudioQuality::Max: return L"AAC / Opus 256";
    case AudioQuality::High: return L"Opus 160 / AAC 128";
    case AudioQuality::Normal: break;
    }
    return L"AAC ≤ 128";
}

std::wstring tierTag(const Stream& s, AudioQuality chosen) {
    if (isPremium(s)) return tr(L"MAKS");
    return chosen == AudioQuality::Normal ? tr(L"TASARRUF") : tr(L"YÜKSEK");
}

} // namespace st::app::streamquality
