#pragma once
// The player bar's quality badge (app/Shell PlayerBar): what the playing song's audio really is ("OPUS · 160"), and
// whether that is less than the chosen Ses kalitesi gives (a song YouTube only has in a low bitrate, the SoundCloud
// stand-in, no YouTube Premium version for Maksimum). A click on the badge opens the quality menu; the choice applies
// from the next song on (Settings::quality, the same setting as Ayarlar › Oynatma › Ses kalitesi).
//
// Standalone (core only) so tests compile it directly: the caller passes the fields of youtube::StreamInfo and the
// state of Max's signed-in session (youtube::PremiumSession).
#include "core/Settings.h"

#include <string>
#include <string_view>

namespace st::app::streamquality {

// What the badge and the tooltip need of the playing stream (youtube::StreamInfo's fields).
struct Stream {
    std::string codec;    // "opus", "mp4a.40.2", "mp3", ...
    int bitrateKbps = 0;
    std::string source;   // "youtube" | "cache" | "piped <host>" | "invidious <host>" | "soundcloud" | ""
    int itag = 0;
};

// Maksimum's signed-in session (youtube::PremiumSession): none (not signed in to YouTube Music), in use, or refused
// by YouTube on the last try.
enum class Session { None, Active, Refused, NoPremium };

// Below this a YouTube stream is a low-bitrate one (itag 139 AAC 48, Opus 50 / 70): the song has nothing better.
inline constexpr int kFullBitrateKbps = 120;

// YouTube Premium's audio: itag 141 (AAC ~256 kbps), 774 (Opus ~256 kbps).
inline bool isPremium(const Stream& s) { return s.itag == 141 || s.itag == 774; }

// "OPUS", "AAC", "MP3", "VORBIS"; the codec uppercased for anything else; "" without a codec.
std::wstring codecName(std::string_view codec);
// The badge: "OPUS · 160 kbps"; "OPUS" without a bitrate; "" when nothing is known (a local file, nothing playing). A
// Premium stream gets the lists' MAX pill before it (PlayerBar).
std::wstring badgeLabel(const Stream& s);
// Where it comes from, for the tooltip: "YouTube", "Önbellek", "SoundCloud", "Yedek kaynak · <host>".
std::wstring sourceName(std::string_view source);
// Why the stream is less than the quality setting gives; "" when it is what that setting gives (Veri tasarrufu: never,
// its cap is the point).
std::wstring shortfall(const Stream& s, AudioQuality chosen, Session session = Session::None);
// "Opus 160 kbps · YouTube"; a Premium stream starts with "Maksimum · " (the quality menu's first row).
std::wstring describe(const Stream& s);
// The tooltip: describe(), then the shortfall when there is one.
std::wstring tooltip(const Stream& s, AudioQuality chosen, Session session = Session::None);
// The setting's name as Ayarlar shows it: "Maksimum" / "Yüksek" / "Veri tasarrufu".
std::wstring levelName(AudioQuality q);
// What the level gives, the quality menu's hint: "AAC / Opus 256", "Opus 160 / AAC 128", "AAC ≤ 128".
std::wstring levelHint(AudioQuality q);
// The badge's tag: the level the stream plays in, as a short mono tag in the track lists' badge style, before the
// label or alone where the label doesn't fit. A Premium stream: MAX (the accent); Veri tasarrufu chosen: the saver tag
// ("SAVER" in English); otherwise the high one ("HIGH").
std::wstring tierTag(const Stream& s, AudioQuality chosen);

} // namespace st::app::streamquality
