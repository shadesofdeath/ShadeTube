#include "core/Settings.h"

#include "core/Log.h"
#include "core/Paths.h"
#include "core/SafeFile.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cmath>
#include <filesystem>

namespace st {

using json = nlohmann::json;

Settings& Settings::get() {
    static Settings instance;
    return instance;
}

int Settings::cornerRadiusFromStyle(const std::string& style) {
    return style == "sharp" ? 0 : style == "round" ? 8 : 2;
}

template <class T>
static void read(const json& j, const char* key, T& out) {
    if (auto it = j.find(key); it != j.end() && !it->is_null()) {
        try { out = it->get<T>(); } catch (...) {}
    }
}

void Settings::load() {
    // A damaged file is set aside as settings.json.corrupt and the previous copy (.old) loaded; with none the defaults
    // stay, and the next save writes them next to the kept file instead of over it (core/SafeFile).
    const auto loaded = safefile::readJson(paths::settingsFile());
    if (!loaded) return;
    const json& j = *loaded;
    read(j, "volume", volume);
    read(j, "shuffle", shuffle);
    int repeatI = static_cast<int>(repeat), qualityI = static_cast<int>(quality), accentI = static_cast<int>(accentMode);
    read(j, "repeat", repeatI);
    read(j, "quality", qualityI);
    read(j, "accentMode", accentI);
    repeat = static_cast<RepeatMode>(std::clamp(repeatI, 0, 2));
    quality = static_cast<AudioQuality>(std::clamp(qualityI, 0, 2));
    accentMode = static_cast<AccentMode>(std::clamp(accentI, 0, 2));
    read(j, "normalizeVolume", normalizeVolume);
    read(j, "loudnessTarget", loudnessTarget);
    loudnessTarget = std::clamp(loudnessTarget, -23, -7);
    read(j, "preloadNext", preloadNext);
    read(j, "fixedAccent", fixedAccent);
    // Theme: "theme" string; older files only have the bool "lightTheme" (migrated, then no longer written).
    if (auto t = j.find("theme"); t != j.end() && t->is_string()) {
        const auto v = t->get<std::string>();
        theme = v == "light" ? ThemeMode::Light : v == "system" ? ThemeMode::System : ThemeMode::Dark;
    } else {
        bool light = false;
        read(j, "lightTheme", light);
        theme = light ? ThemeMode::Light : ThemeMode::Dark;
    }
    read(j, "grain", grain);
    read(j, "reduceMotion", reduceMotion);
    read(j, "seekWave", seekWave);
    read(j, "edgeLight", edgeLight);
    read(j, "pageTransitions", pageTransitions);
    read(j, "uiZoom", uiZoom);
    read(j, "compactLists", compactLists);
    read(j, "micaBackdrop", micaBackdrop);
    read(j, "themeDark", themeDark);
    read(j, "themeLight", themeLight);
    // "Köşe yuvarlaklığı": older files have the three-way "cornerStyle" (read as 0 / 2 / 8, then no longer written).
    if (auto c = j.find("cornerRadius"); c != j.end() && c->is_number()) {
        read(j, "cornerRadius", cornerRadius);
    } else if (auto old = j.find("cornerStyle"); old != j.end() && old->is_string()) {
        cornerRadius = cornerRadiusFromStyle(old->get<std::string>());
    }
    cornerRadius = std::clamp(cornerRadius, 0, 16);
    read(j, "uiFont", uiFont);
    read(j, "downloadsDir", downloadsDir);
    read(j, "downloadMp3Kbps", downloadMp3Kbps);
    read(j, "syncPaused", syncPaused);
    read(j, "syncOnMetered", syncOnMetered);
    read(j, "syncRemoveDropped", syncRemoveDropped);
    read(j, "syncCapGb", syncCapGb);
    syncCapGb = std::clamp(syncCapGb, 0, 1024);
    read(j, "lyricsEnabled", lyricsEnabled);
    read(j, "lyricsInDownloads", lyricsInDownloads);
    read(j, "lyricsTranslate", lyricsTranslate);
    read(j, "lyricsTranslateTo", lyricsTranslateTo);
    read(j, "lyricsRomanize", lyricsRomanize);
    read(j, "lyricsSources", lyricsSources);
    read(j, "scrobbleEnabled", scrobbleEnabled);
    read(j, "ytmHistoryEnabled", ytmHistoryEnabled);
    read(j, "discordEnabled", discordEnabled);
    read(j, "discordAppId", discordAppId);
    read(j, "sponsorBlockEnabled", sponsorBlockEnabled);
    read(j, "endlessPlayback", endlessPlayback);
    read(j, "smartShuffle", smartShuffle);
    read(j, "tasteModel", tasteModel);
    read(j, "enhancedCollections", enhancedCollections);
    read(j, "altSource", altSource);
    read(j, "altSourceInstance", altSourceInstance);
    read(j, "altSoundCloud", altSoundCloud);
    read(j, "openCatalog", openCatalog);
    if (openCatalog != "ytmusic") openCatalog = "musicbrainz";
    read(j, "localFolders", localFolders);
    read(j, "localView", localView);
    read(j, "localFolder", localFolder);
    read(j, "expandedFolders", expandedFolders);
    read(j, "libraryView", libraryView);
    read(j, "librarySort", librarySort);
    read(j, "listSort", listSort);
    read(j, "friendActivityOpen", friendActivityOpen);
    read(j, "sidebarWidth", sidebarWidth);
    sidebarWidth = std::isfinite(sidebarWidth) ? std::clamp(sidebarWidth, 200.f, 420.f) : 240.f;
    read(j, "sidebarCollapsed", sidebarCollapsed);
    read(j, "sidebarMore", sidebarMore);
    sidebarMore = std::clamp(sidebarMore, -1, 1);
    read(j, "jamName", jamName);
    read(j, "jamBroker", jamBroker);
    read(j, "newReleaseNotifications", newReleaseNotifications);
    read(j, "artistEvents", artistEvents);
    read(j, "concertCities", concertCities);
    read(j, "remoteEnabled", remoteEnabled);
    read(j, "remotePort", remotePort);
    read(j, "remoteAddress", remoteAddress);
    read(j, "castDevice", castDevice);
    read(j, "castDeviceName", castDeviceName);
    read(j, "castDeviceAddress", castDeviceAddress);
    read(j, "castDeviceKind", castDeviceKind);
    if (remotePort < 1024 || remotePort > 65535) remotePort = 48484;
    read(j, "updateCheck", updateCheck);
    read(j, "lastUpdateCheck", lastUpdateCheck);
    read(j, "skippedVersion", skippedVersion);
    read(j, "eqEnabled", eqEnabled);
    read(j, "eqPreset", eqPreset);
    read(j, "eqGains", eqGains);
    if (!eqGains.empty() && eqGains.size() != 10) eqGains.clear();
    read(j, "eqPreampDb", eqPreampDb);
    read(j, "crossfadeSec", crossfadeSec);
    crossfadeSec = std::clamp(crossfadeSec, 0, 12);
    read(j, "transition", transition);
    if (transition != "crossfade" && transition != "smart" && transition != "automix") transition = "smart";
    read(j, "outputDeviceId", outputDeviceId);
    read(j, "outputDeviceName", outputDeviceName);
    read(j, "exclusiveAudio", exclusiveAudio);
    read(j, "crossfeed", crossfeed);
    if (crossfeed != "light" && crossfeed != "medium" && crossfeed != "strong") crossfeed = "off";
    read(j, "musicSpeed", musicSpeed);
    read(j, "podcastSpeed", podcastSpeed);
    read(j, "podcastTrimSilence", podcastTrimSilence);
    read(j, "podcastVoiceBoost", podcastVoiceBoost);
    musicSpeed = std::clamp(musicSpeed, 0.5f, 3.f);
    podcastSpeed = std::clamp(podcastSpeed, 0.5f, 3.f);
    read(j, "startWithWindows", startWithWindows);
    read(j, "startInTray", startInTray);
    read(j, "trayIconMono", trayIconMono);
    read(j, "shortcuts", shortcuts);
    read(j, "closeToTray", closeToTray);
    read(j, "language", language);
    read(j, "region", region);
    if (auto w = j.find("window"); w != j.end() && w->is_object()) {
        read(*w, "x", window.x);
        read(*w, "y", window.y);
        read(*w, "width", window.width);
        read(*w, "height", window.height);
        read(*w, "maximized", window.maximized);
    }
    read(j, "miniX", miniX);
    read(j, "miniY", miniY);
    read(j, "miniMode", miniMode);
    read(j, "miniOnTop", miniOnTop);
    read(j, "miniPlaces", miniPlaces);
    read(j, "taskbarProgress", taskbarProgress);
    read(j, "songNotifications", songNotifications);
    read(j, "previewMode", previewMode);
    if (previewMode != "hold" && previewMode != "menu" && previewMode != "off") previewMode = "hold";
    read(j, "videoQuality", videoQuality);
    if (videoQuality != 480 && videoQuality != 1080) videoQuality = 720;
    read(j, "rememberVideoMode", rememberVideoMode);
    read(j, "videoMode", videoMode);
    read(j, "videoOfficial", videoOfficial);
    read(j, "videoOnTop", videoOnTop);
    read(j, "videoX", videoX);
    read(j, "videoY", videoY);
    read(j, "videoW", videoW);
    read(j, "videoH", videoH);
    read(j, "audioCacheMb", audioCacheMb);
    read(j, "bpmAnalysis", bpmAnalysis);
    read(j, "keyNotation", keyNotation);
    audioCacheMb = std::clamp(audioCacheMb, 0, 100 * 1024);
    read(j, "trackColumns", trackColumns);
    read(j, "visualizerMode", visualizerMode);
    read(j, "visualizerLyrics", visualizerLyrics);
    read(j, "proxyMode", proxyMode);
    if (proxyMode != "off" && proxyMode != "http" && proxyMode != "socks5") proxyMode = "system";
    read(j, "proxyHost", proxyHost);
    read(j, "proxyPort", proxyPort);
    if (proxyPort < 0 || proxyPort > 65535) proxyPort = 0;
    read(j, "proxyUser", proxyUser);
    read(j, "proxyBypassLocal", proxyBypassLocal);
    read(j, "pauseOnDeviceLoss", pauseOnDeviceLoss);
    read(j, "resumeOnDeviceReturn", resumeOnDeviceReturn);
    read(j, "callAction", callAction);
    read(j, "privateSessionEnds", privateSessionEnds);
    read(j, "privateSessionUntil", privateSessionUntil);
    read(j, "supportCardHiddenAt", supportCardHiddenAt);
    read(j, "aiFilter", aiFilter);
    if (aiFilter != "mark" && aiFilter != "hide") aiFilter = "off";
    read(j, "skipExplicit", skipExplicit);
    read(j, "genreLookup", genreLookup);
    volume = std::clamp(volume, 0.0f, 1.0f);
}

void Settings::save() const {
    json j{
        {"volume", volume},
        {"shuffle", shuffle},
        {"repeat", static_cast<int>(repeat)},
        {"quality", static_cast<int>(quality)},
        {"normalizeVolume", normalizeVolume},
        {"loudnessTarget", loudnessTarget},
        {"preloadNext", preloadNext},
        {"accentMode", static_cast<int>(accentMode)},
        {"fixedAccent", fixedAccent},
        {"theme", theme == ThemeMode::Light ? "light" : theme == ThemeMode::System ? "system" : "dark"},
        {"grain", grain},
        {"reduceMotion", reduceMotion},
        {"seekWave", seekWave},
        {"edgeLight", edgeLight},
        {"pageTransitions", pageTransitions},
        {"uiZoom", uiZoom},
        {"compactLists", compactLists},
        {"micaBackdrop", micaBackdrop},
        {"themeDark", themeDark},
        {"themeLight", themeLight},
        {"cornerRadius", cornerRadius},
        {"uiFont", uiFont},
        {"downloadsDir", downloadsDir},
        {"downloadMp3Kbps", downloadMp3Kbps},
        {"syncPaused", syncPaused},
        {"syncOnMetered", syncOnMetered},
        {"syncRemoveDropped", syncRemoveDropped},
        {"syncCapGb", syncCapGb},
        {"lyricsEnabled", lyricsEnabled},
        {"lyricsInDownloads", lyricsInDownloads},
        {"lyricsTranslate", lyricsTranslate},
        {"lyricsTranslateTo", lyricsTranslateTo},
        {"lyricsRomanize", lyricsRomanize},
        {"lyricsSources", lyricsSources},
        {"scrobbleEnabled", scrobbleEnabled},
        {"ytmHistoryEnabled", ytmHistoryEnabled},
        {"discordEnabled", discordEnabled},
        {"discordAppId", discordAppId},
        {"sponsorBlockEnabled", sponsorBlockEnabled},
        {"endlessPlayback", endlessPlayback},
        {"smartShuffle", smartShuffle},
        {"tasteModel", tasteModel},
        {"enhancedCollections", enhancedCollections},
        {"altSource", altSource},
        {"altSourceInstance", altSourceInstance},
        {"altSoundCloud", altSoundCloud},
        {"openCatalog", openCatalog},
        {"localFolders", localFolders},
        {"localView", localView},
        {"localFolder", localFolder},
        {"expandedFolders", expandedFolders},
        {"libraryView", libraryView},
        {"librarySort", librarySort},
        {"listSort", listSort},
        {"friendActivityOpen", friendActivityOpen},
        {"sidebarWidth", sidebarWidth},
        {"sidebarCollapsed", sidebarCollapsed},
        {"sidebarMore", sidebarMore},
        {"jamName", jamName},
        {"jamBroker", jamBroker},
        {"newReleaseNotifications", newReleaseNotifications},
        {"artistEvents", artistEvents},
        {"concertCities", concertCities},
        {"remoteEnabled", remoteEnabled},
        {"remotePort", remotePort},
        {"remoteAddress", remoteAddress},
        {"castDevice", castDevice},
        {"castDeviceName", castDeviceName},
        {"castDeviceAddress", castDeviceAddress},
        {"castDeviceKind", castDeviceKind},
        {"updateCheck", updateCheck},
        {"lastUpdateCheck", lastUpdateCheck},
        {"skippedVersion", skippedVersion},
        {"eqEnabled", eqEnabled},
        {"eqPreset", eqPreset},
        {"eqGains", eqGains},
        {"eqPreampDb", eqPreampDb},
        {"crossfadeSec", crossfadeSec},
        {"transition", transition},
        {"outputDeviceId", outputDeviceId},
        {"outputDeviceName", outputDeviceName},
        {"exclusiveAudio", exclusiveAudio},
        {"crossfeed", crossfeed},
        {"musicSpeed", musicSpeed},
        {"podcastSpeed", podcastSpeed},
        {"podcastTrimSilence", podcastTrimSilence},
        {"podcastVoiceBoost", podcastVoiceBoost},
        {"startWithWindows", startWithWindows},
        {"startInTray", startInTray},
        {"trayIconMono", trayIconMono},
        {"shortcuts", shortcuts},
        {"closeToTray", closeToTray},
        {"language", language},
        {"region", region},
        {"window", {{"x", window.x}, {"y", window.y}, {"width", window.width}, {"height", window.height},
                    {"maximized", window.maximized}}},
        {"miniX", miniX},
        {"miniY", miniY},
        {"miniMode", miniMode},
        {"miniOnTop", miniOnTop},
        {"miniPlaces", miniPlaces},
        {"taskbarProgress", taskbarProgress},
        {"songNotifications", songNotifications},
        {"previewMode", previewMode},
        {"videoQuality", videoQuality},
        {"rememberVideoMode", rememberVideoMode},
        {"videoMode", videoMode},
        {"videoOfficial", videoOfficial},
        {"videoOnTop", videoOnTop},
        {"videoX", videoX},
        {"videoY", videoY},
        {"videoW", videoW},
        {"videoH", videoH},
        {"audioCacheMb", audioCacheMb},
        {"bpmAnalysis", bpmAnalysis},
        {"keyNotation", keyNotation},
        {"trackColumns", trackColumns},
        {"visualizerMode", visualizerMode},
        {"visualizerLyrics", visualizerLyrics},
        {"proxyMode", proxyMode},
        {"proxyHost", proxyHost},
        {"proxyPort", proxyPort},
        {"proxyUser", proxyUser},
        {"proxyBypassLocal", proxyBypassLocal},
        {"pauseOnDeviceLoss", pauseOnDeviceLoss},
        {"resumeOnDeviceReturn", resumeOnDeviceReturn},
        {"callAction", callAction},
        {"privateSessionEnds", privateSessionEnds},
        {"privateSessionUntil", privateSessionUntil},
        {"supportCardHiddenAt", supportCardHiddenAt},
        {"aiFilter", aiFilter},
        {"skipExplicit", skipExplicit},
        {"genreLookup", genreLookup},
    };
    // Flushed .tmp + rename, the previous file kept as .old: a crash or a power cut never leaves a truncated file.
    if (!safefile::write(paths::settingsFile(), j.dump(2, ' ', false, json::error_handler_t::replace)))
        ST_LOG_WARN("settings", "settings.json not saved");
}

void Settings::markDirty() { dirty_ = true; }

bool Settings::consumeDirty() {
    const bool d = dirty_;
    dirty_ = false;
    return d;
}

} // namespace st
