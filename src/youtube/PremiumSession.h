#pragma once
// Max quality (Settings::quality == Max): the signed-in YouTube Music session stream manifests are asked with
// (YoutubeClientOptions::signedInHeaders). With YouTube Premium that answer carries the 256 kbps audio (itag 141 AAC,
// 774 Opus); without a session, or when YouTube no longer accepts it, manifests stay anonymous as before.
//
// App sets the provider while Max is chosen and the YouTube Music sign-in (app/YtmHistory) holds a usable session, and
// clears it otherwise. Any thread: the provider is called on the workers that ask for manifests.
#include <YoutubeExplode/Http/HttpClient.hpp>

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <utility>

namespace st::youtube {

// The itags only a YouTube Premium session gets.
inline bool isPremiumItag(int itag) { return itag == 141 || itag == 774; }

class PremiumSession {
public:
    using Headers = YoutubeExplode::Http::Headers;
    // origin ("https://music.youtube.com") -> the session's Cookie + Authorization headers; never logged.
    using Provider = std::function<Headers(const std::string& origin)>;

    // Signed-in manifests in a row without a Premium itag after which the account is taken to have no YouTube
    // Premium (for this session): MatchService then stops asking other candidates for one (preferPremium).
    static constexpr int kNoPremiumAfter = 5;

    void set(Provider provider) {
        std::lock_guard lock(mutex_);
        provider_ = std::move(provider);
        active_ = static_cast<bool>(provider_);
        refused_ = false;
        seenPremium_ = false;
        misses_ = 0;
        ++generation_;
    }
    bool active() const { return active_; }
    // YouTube did not accept the session on the last try (it said "logged out"): Max plays the anonymous streams.
    bool refused() const { return refused_; }
    uint64_t generation() const { return generation_; }

    // Called once per signed-in request (YoutubeClientOptions::signedInHeaders); counted in requests().
    std::optional<Headers> headers(const std::string& origin) const {
        std::lock_guard lock(mutex_);
        if (!provider_) return std::nullopt;
        ++requests_;
        return provider_(origin);
    }
    // Signed-in requests sent so far (all of them, any thread): "Maksimum'u kontrol et" paces by it.
    uint64_t requests() const { return requests_; }
    // YoutubeClientOptions::onSignedInFallback: the reason a signed-in manifest went anonymous.
    void noteFallback(const std::string& why) {
        threadFellBack_ = true;
        if (why.find("did not accept the signed-in session") != std::string::npos) refused_ = true;
    }
    // Whether a signed-in manifest asked on this thread since the last reset fell back to the anonymous clients (the
    // client reports it on the requesting thread): an answer that cannot tell whether a song has a Premium stream.
    static void resetThreadFallback() { threadFellBack_ = false; }
    static bool threadFellBack() { return threadFellBack_; }
    void noteAccepted() { refused_ = false; }

    // A signed-in manifest came back with (`premium`) or without a Premium stream. True exactly when this one made the
    // account count as without Premium (log it once). One Premium stream, or setKnownPremium(), and it never does.
    bool noteStream(bool premium) {
        if (premium) {
            seenPremium_ = true;
            misses_ = 0;
            return false;
        }
        return !seenPremium_ && ++misses_ == kNoPremiumAfter;
    }
    // The account had Premium audio before (songs with a MAX mark): it is not judged by a run of songs without it.
    void setKnownPremium() { seenPremium_ = true; }
    // kNoPremiumAfter signed-in manifests in a row without a Premium stream, and none ever in this session.
    bool lacksPremium() const { return !seenPremium_ && misses_ >= kNoPremiumAfter; }

private:
    mutable std::mutex mutex_;
    Provider provider_;
    std::atomic<bool> active_{false};
    std::atomic<bool> refused_{false};
    std::atomic<uint64_t> generation_{0};
    std::atomic<bool> seenPremium_{false};
    std::atomic<int> misses_{0};
    mutable std::atomic<uint64_t> requests_{0};
    static inline thread_local bool threadFellBack_ = false;
};

} // namespace st::youtube
