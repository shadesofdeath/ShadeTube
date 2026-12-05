#include "app/MaxCheck.h"

#include "app/AppContext.h"
#include "app/CatalogJson.h"
#include "app/InternetRadio.h"
#include "app/MaxTracks.h"
#include "audio/AudioEngine.h"
#include "catalog/TrackKind.h"
#include "core/Async.h"
#include "core/Dispatcher.h"
#include "core/I18n.h"
#include "core/Log.h"
#include "core/Paths.h"
#include "core/SafeFile.h"
#include "core/Settings.h"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <memory>
#include <unordered_set>

namespace st::app::maxcheck {

namespace {

namespace yte = YoutubeExplode;

struct Job {
    std::vector<catalog::Track> songs;
    size_t next = 0;
    size_t found = 0, none = 0, unknown = 0;
    std::shared_ptr<yte::CancellationTokenSource> cts = std::make_shared<yte::CancellationTokenSource>();
    uint64_t timer = 0;
};

Lifetime g_life;
std::unique_ptr<Job> g_job;

int64_t unixNow() {
    return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
}

std::filesystem::path jobFile() { return paths::appData() / L"max-check.json"; }

// The songs still to check (from the one in flight on), for resume() after a restart.
void saveJob() {
    if (!g_job) return;
    nlohmann::json j = {{"v", 1}, {"songs", nlohmann::json::array()}};
    for (size_t i = g_job->next; i < g_job->songs.size(); ++i) j["songs"].push_back(toJson(g_job->songs[i]));
    if (!safefile::write(jobFile(), j.dump(), {.keepOld = false})) ST_LOG_WARN("maxcheck", "could not keep the check for a restart");
}

void dropJob() {
    std::error_code ec;
    std::filesystem::remove(jobFile(), ec);
}

bool checkable(const catalog::Track& t) {
    return !t.id.empty() && t.playable && t.id.rfind("local:", 0) != 0 && !catalog::isPodcastId(t.id) &&
           !radio::isStationId(t.id);
}

void finish(const std::wstring& message, bool error = false) {
    if (!g_job) return;
    if (g_job->timer) Dispatcher::cancelDelayed(g_job->timer);
    g_job->cts->cancel();
    ST_LOG_INFO("maxcheck", "stopped after {} of {}: {} with Max, {} without, {} unknown", g_job->next, g_job->songs.size(),
                g_job->found, g_job->none, g_job->unknown);
    g_job.reset();
    g_life.renew();
    dropJob();
    maxtracks::save();
    toast(message, error);
}

std::wstring summary() {
    return i18n::format(tr(L"Maksimum kontrolü bitti · MAX: {} · yok: {}"),
                        {std::to_wstring(g_job->found), std::to_wstring(g_job->none)});
}

void step() {
    if (!g_job) return;
    g_job->timer = 0;
    if (!available()) return finish(tr(L"Maksimum kontrolü durduruldu"));
    if (g_job->next >= g_job->songs.size()) return finish(summary());
    const catalog::Track track = g_job->songs[g_job->next];
    auto* matcher = ctx().matcher;
    if (!matcher) return finish(tr(L"Maksimum kontrolü durduruldu"));
    const bool webm = audio::AudioEngine::supportsWebm();
    const uint64_t sentBefore = matcher->premium() ? matcher->premium()->requests() : 0;
    async(
        Priority::Low, g_life.ref(),
        [matcher, track, webm, ct = g_job->cts->token()] { return matcher->premiumAvailable(track, webm, ct); },
        [track, sentBefore](Result<std::optional<youtube::MatchService::PremiumAnswer>> r) {
            if (!g_job) return;
            ++g_job->next;
            if (!r) {
                const std::string why = r.errorMessage();
                if (why.find("rate limit") != std::string::npos || why.find("429") != std::string::npos)
                    return finish(tr(L"YouTube çok fazla istek bildirdi: Maksimum kontrolü durduruldu"), true);
                ++g_job->unknown;   // no match, unplayable, offline: left unchecked
                ST_LOG_INFO("maxcheck", "\"{}\" not checked: {}", track.name, why);
            } else if (!r->has_value()) {
                ++g_job->unknown;
            } else if ((*r)->has) {
                ++g_job->found;
                maxtracks::note(track.id, (*r)->videoId);
            } else {
                ++g_job->none;
                maxtracks::noteNone(track.id, unixNow());
            }
            if (g_job->next % kSaveEvery == 0) saveJob();
            if (g_job->next < g_job->songs.size() && g_job->next % kToastEvery == 0)
                toast(i18n::format(tr(L"Maksimum kontrolü: {} / {} · MAX: {}"),
                                   {std::to_wstring(g_job->next), std::to_wstring(g_job->songs.size()),
                                    std::to_wstring(g_job->found)}));
            // The next song after kRequestPaceMs per signed-in request this one took (any played meanwhile count too).
            const auto* premium = ctx().matcher ? ctx().matcher->premium() : nullptr;
            const uint64_t sent = premium ? premium->requests() - sentBefore : 0;
            const auto pause = std::chrono::milliseconds(kRequestPaceMs * std::max<uint64_t>(1, std::min<uint64_t>(sent, 5)));
            g_job->timer = Dispatcher::postDelayed(pause, [] { step(); });
        });
}

std::wstring stopLabel() {
    return i18n::format(tr(L"Maksimum kontrolünü durdur ({} / {})"),
                        {std::to_wstring(g_job ? g_job->next : 0), std::to_wstring(g_job ? g_job->songs.size() : 0)});
}

} // namespace

bool available() {
    const auto* matcher = ctx().matcher;
    return Settings::get().quality == AudioQuality::Max && matcher && matcher->premiumActive() &&
           !(matcher->premium() && matcher->premium()->refused());
}

bool running() { return g_job != nullptr; }

std::optional<Progress> progress() {
    if (!g_job) return std::nullopt;
    return Progress{g_job->next, g_job->songs.size(), g_job->found};
}

ui::MenuItem stopMenuItem() { return {stopLabel(), "stop", L"", [] { cancel(); }}; }

void cancel() { finish(tr(L"Maksimum kontrolü durduruldu")); }

namespace {

void startImpl(std::vector<catalog::Track> tracks, bool resumed) {
    if (running() || !available()) return;
    const int64_t now = unixNow();
    auto job = std::make_unique<Job>();
    std::unordered_set<std::string> seen;
    for (auto& t : tracks)
        if (checkable(t) && seen.insert(t.id).second && !maxtracks::known(t.id, now)) job->songs.push_back(std::move(t));
    if (job->songs.empty()) {
        if (resumed) dropJob();
        else toast(tr(L"Bu şarkılar zaten kontrol edildi"));
        return;
    }
    const size_t minutes = (job->songs.size() * kRequestPaceMs / 1000 + 59) / 60;   // at least: one request a song
    ST_LOG_INFO("maxcheck", "checking {} songs for Max", job->songs.size());
    toast(i18n::format(resumed ? tr(L"Maksimum kontrolü sürüyor · kalan şarkı: {} · yaklaşık {} dk")
                               : tr(L"Maksimum kontrolü başladı · şarkı: {} · yaklaşık {} dk"),
                       {std::to_wstring(job->songs.size()), std::to_wstring(minutes)}));
    g_job = std::move(job);
    saveJob();
    step();
}

} // namespace

void start(std::vector<catalog::Track> tracks) { startImpl(std::move(tracks), false); }

void resume() {
    if (running() || !available()) return;
    const auto j = safefile::readJson(jobFile(), [](const nlohmann::json& v) { return v.is_object() && v.contains("songs"); });
    if (!j || !(*j)["songs"].is_array()) return;
    std::vector<catalog::Track> tracks;
    for (const auto& t : (*j)["songs"]) tracks.push_back(trackFromJson(t));
    ST_LOG_INFO("maxcheck", "resuming the check left by the last run ({} songs)", tracks.size());
    startImpl(std::move(tracks), true);
}

void persist() { saveJob(); }

std::optional<ui::MenuItem> listMenuItem(transfer::What what, const std::string& id, const std::string& name) {
    if (running()) return stopMenuItem();
    if (!available()) return std::nullopt;
    return ui::MenuItem{tr(L"Maksimum'u kontrol et"), "sparkle", L"", [what, id, name] {
                            transfer::listTracks(what, id, name,
                                                 [](const std::string&, std::vector<catalog::Track> tracks) { start(std::move(tracks)); });
                        }};
}

std::optional<ui::MenuItem> tracksMenuItem(const std::vector<catalog::Track>& tracks) {
    if (running()) return stopMenuItem();
    if (!available() || tracks.empty()) return std::nullopt;
    return ui::MenuItem{tr(L"Maksimum'u kontrol et"), "sparkle", L"", [tracks] { start(tracks); }};
}

} // namespace st::app::maxcheck
