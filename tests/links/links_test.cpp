// links_test: checks for app/Links (pasted Spotify / YouTube / MusicBrainz links).
//
//   spotify     : open.spotify.com URLs (intl-xx, embed, legacy user playlists, query / fragment, http, no scheme,
//                 play.spotify.com) and spotify: URIs; shows and profiles (show/, user/<name>, spotify:show:, spotify:user:);
//                 invalid ids / usernames; episodes and short links as Unsupported
//   youtube     : watch?v= (any parameter order, &list= / &t=), youtu.be, shorts, embed, live, m. / music. hosts,
//                 youtube-nocookie; /playlist?list= (YouTube and YouTube Music); channels as Unsupported; invalid ids
//   musicbrainz : release-group, release, artist, recording (+ sub pages); upper-case MBIDs normalized
//   invites     : shadetube://jam/<token> listen-together invites and shadetube://blend/<token> Blend invites (case,
//                 trailing slash, brackets), broken ones
//   not links   : plain text, text around a link, other hosts, empty input, the UTF-16 overload
//   video song  : "Artist - Title (Official Video)" + channel -> artist / title
#include "app/Links.h"

#include <cstdio>
#include <string>

using namespace st;
using namespace st::app;
using links::Kind;
using links::Service;

static int g_failures = 0;
#define CHECK(cond)                                                                                                \
    do {                                                                                                           \
        if (!(cond)) {                                                                                             \
            std::printf("  FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond);                                          \
            ++g_failures;                                                                                          \
        }                                                                                                          \
    } while (0)

static void expect(const char* text, Kind kind, const char* id = nullptr) {
    const auto l = links::parse(std::string_view(text));
    const bool ok = l.kind == kind && (!id || l.id == id);
    if (!ok) {
        std::printf("  FAIL parse(\"%s\"): kind %d id \"%s\" (want kind %d id \"%s\")\n", text, static_cast<int>(l.kind),
                    l.id.c_str(), static_cast<int>(kind), id ? id : "");
        ++g_failures;
    }
}

static void testSpotify() {
    std::printf("spotify\n");
    const char* id = "5sWHDYs0csV6RS48xBl0tH";
    expect("https://open.spotify.com/track/5sWHDYs0csV6RS48xBl0tH", Kind::SpotifyTrack, id);
    expect("https://open.spotify.com/track/5sWHDYs0csV6RS48xBl0tH?si=abc123def456", Kind::SpotifyTrack, id);
    expect("https://open.spotify.com/intl-tr/track/5sWHDYs0csV6RS48xBl0tH?si=x&context=y", Kind::SpotifyTrack, id);
    expect("https://open.spotify.com/intl-pt-br/album/5sWHDYs0csV6RS48xBl0tH", Kind::SpotifyAlbum, id);
    expect("https://open.spotify.com/embed/playlist/5sWHDYs0csV6RS48xBl0tH?utm_source=generator", Kind::SpotifyPlaylist, id);
    expect("https://open.spotify.com/artist/5sWHDYs0csV6RS48xBl0tH#section", Kind::SpotifyArtist, id);
    expect("https://open.spotify.com/user/spotify/playlist/5sWHDYs0csV6RS48xBl0tH", Kind::SpotifyPlaylist, id);
    expect("http://open.spotify.com/album/5sWHDYs0csV6RS48xBl0tH", Kind::SpotifyAlbum, id);
    expect("open.spotify.com/album/5sWHDYs0csV6RS48xBl0tH", Kind::SpotifyAlbum, id);
    expect("HTTPS://OPEN.SPOTIFY.COM/album/5sWHDYs0csV6RS48xBl0tH", Kind::SpotifyAlbum, id);
    expect("https://play.spotify.com/track/5sWHDYs0csV6RS48xBl0tH", Kind::SpotifyTrack, id);
    expect("https://www.open.spotify.com/track/5sWHDYs0csV6RS48xBl0tH", Kind::SpotifyTrack, id);
    expect("  https://open.spotify.com/track/5sWHDYs0csV6RS48xBl0tH  \r\n", Kind::SpotifyTrack, id);
    expect("<https://open.spotify.com/track/5sWHDYs0csV6RS48xBl0tH>", Kind::SpotifyTrack, id);
    expect("\"spotify:track:5sWHDYs0csV6RS48xBl0tH\"", Kind::SpotifyTrack, id);
    expect("spotify:track:5sWHDYs0csV6RS48xBl0tH", Kind::SpotifyTrack, id);
    expect("spotify:album:5sWHDYs0csV6RS48xBl0tH", Kind::SpotifyAlbum, id);
    expect("SPOTIFY:Playlist:5sWHDYs0csV6RS48xBl0tH", Kind::SpotifyPlaylist, id);
    expect("spotify:artist:5sWHDYs0csV6RS48xBl0tH", Kind::SpotifyArtist, id);
    expect("spotify:user:someone:playlist:5sWHDYs0csV6RS48xBl0tH", Kind::SpotifyPlaylist, id);
    // Podcasts (opened through their public feed) and profiles.
    expect("https://open.spotify.com/show/5sWHDYs0csV6RS48xBl0tH?si=abc", Kind::SpotifyShow, id);
    expect("https://open.spotify.com/intl-tr/show/5sWHDYs0csV6RS48xBl0tH", Kind::SpotifyShow, id);
    expect("https://open.spotify.com/embed-podcast/show/5sWHDYs0csV6RS48xBl0tH", Kind::SpotifyShow, id);
    expect("spotify:show:5sWHDYs0csV6RS48xBl0tH", Kind::SpotifyShow, id);
    expect("https://open.spotify.com/user/someone", Kind::SpotifyUser, "someone");
    expect("https://open.spotify.com/user/31abcdefghijklmnopqrstuvwxy?si=1", Kind::SpotifyUser, "31abcdefghijklmnopqrstuvwxy");
    expect("https://open.spotify.com/user/some.one_2-x/playlists", Kind::SpotifyUser, "some.one_2-x");
    expect("spotify:user:spotify", Kind::SpotifyUser, "spotify");
    expect("spotify:user:some%2Bname", Kind::SpotifyUser, "some%2Bname");
    expect("spotify:user:bad%2", Kind::Unsupported);
    expect("https://open.spotify.com/user/bad!name", Kind::Unsupported);
    expect("https://open.spotify.com/show/tooShort", Kind::Unsupported);
    // Known service, nothing to open.
    expect("https://open.spotify.com/episode/5sWHDYs0csV6RS48xBl0tH", Kind::Unsupported);
    expect("https://open.spotify.com/", Kind::Unsupported);
    expect("https://open.spotify.com/track/tooShort", Kind::Unsupported);
    expect("https://open.spotify.com/track/5sWHDYs0csV6RS48xBl0t!", Kind::Unsupported);
    expect("https://spotify.link/AbCdEf123", Kind::Unsupported);
    expect("spotify:episode:5sWHDYs0csV6RS48xBl0tH", Kind::Unsupported);
    expect("spotify:track:", Kind::Unsupported);
    expect("spotify:track:5sWHDYs0csV6RS48xBl0tHXX", Kind::Unsupported);

    const auto l = links::parse(std::string_view("https://open.spotify.com/album/5sWHDYs0csV6RS48xBl0tH"));
    CHECK(l.service == Service::Spotify);
    CHECK(l.spotifyUri() == "spotify:album:5sWHDYs0csV6RS48xBl0tH");
    CHECK(static_cast<bool>(l));
    CHECK(links::parse(std::string_view("spotify:track:5sWHDYs0csV6RS48xBl0tH")).spotifyUri() ==
          "spotify:track:5sWHDYs0csV6RS48xBl0tH");
    CHECK(links::parse(std::string_view("https://youtu.be/dQw4w9WgXcQ")).spotifyUri().empty());
    CHECK(links::parse(std::string_view("https://open.spotify.com/show/5sWHDYs0csV6RS48xBl0tH")).spotifyUri() ==
          "spotify:show:5sWHDYs0csV6RS48xBl0tH");
    CHECK(links::parse(std::string_view("https://open.spotify.com/user/someone")).spotifyUri() == "spotify:user:someone");
    CHECK(links::isSpotifyUsername("a") && !links::isSpotifyUsername("") && !links::isSpotifyUsername(std::string(129, 'a')));
}

static void testYouTube() {
    std::printf("youtube\n");
    const char* id = "dQw4w9WgXcQ";
    expect("https://www.youtube.com/watch?v=dQw4w9WgXcQ", Kind::YouTubeVideo, id);
    expect("https://youtube.com/watch?v=dQw4w9WgXcQ&list=PL1234567890&index=3", Kind::YouTubeVideo, id);
    expect("https://www.youtube.com/watch?feature=share&v=dQw4w9WgXcQ&t=42s", Kind::YouTubeVideo, id);
    expect("https://m.youtube.com/watch?v=dQw4w9WgXcQ", Kind::YouTubeVideo, id);
    expect("https://music.youtube.com/watch?v=dQw4w9WgXcQ&si=abc", Kind::YouTubeVideo, id);
    expect("https://youtu.be/dQw4w9WgXcQ", Kind::YouTubeVideo, id);
    expect("https://youtu.be/dQw4w9WgXcQ?si=Share1234&t=10", Kind::YouTubeVideo, id);
    expect("youtu.be/dQw4w9WgXcQ", Kind::YouTubeVideo, id);
    expect("https://www.youtube.com/shorts/dQw4w9WgXcQ", Kind::YouTubeVideo, id);
    expect("https://www.youtube.com/embed/dQw4w9WgXcQ?autoplay=1", Kind::YouTubeVideo, id);
    expect("https://www.youtube.com/live/dQw4w9WgXcQ?feature=share", Kind::YouTubeVideo, id);
    expect("https://www.youtube-nocookie.com/embed/dQw4w9WgXcQ", Kind::YouTubeVideo, id);
    expect("https://www.youtube.com/watch?v=a-b_c-D_e1F", Kind::YouTubeVideo, "a-b_c-D_e1F");
    expect("https://www.youtube.com/watch?v=dQw4w9WgXcQ#t=30", Kind::YouTubeVideo, id);
    // Playlists (imported as local playlists).
    expect("https://www.youtube.com/playlist?list=PL1234567890", Kind::YouTubePlaylist, "PL1234567890");
    expect("https://music.youtube.com/playlist?list=OLAK5uy_kIhNTSEGnAyPZqWKFy0Li1Jrk0tyk0yAo&si=x",
           Kind::YouTubePlaylist, "OLAK5uy_kIhNTSEGnAyPZqWKFy0Li1Jrk0tyk0yAo");
    CHECK(links::isPlaylistId("PL1234567890") && !links::isPlaylistId("PL12") && !links::isPlaylistId("PL12345678!0"));
    // YouTube Music albums and artists (music.youtube.com only).
    expect("https://music.youtube.com/browse/MPREb_K8qWMWVqXGi", Kind::YtmAlbum, "MPREb_K8qWMWVqXGi");
    expect("music.youtube.com/browse/MPREb_K8qWMWVqXGi?si=abc", Kind::YtmAlbum, "MPREb_K8qWMWVqXGi");
    expect("https://music.youtube.com/channel/UCRr1xG_2WIDs18a6cIiCxeA", Kind::YtmArtist, "UCRr1xG_2WIDs18a6cIiCxeA");
    expect("https://music.youtube.com/channel/UCRr1xG_2WIDs18a6cIiCxe", Kind::Unsupported);   // too short
    expect("https://music.youtube.com/browse/FEmusic_home", Kind::Unsupported);
    expect("https://www.youtube.com/browse/MPREb_K8qWMWVqXGi", Kind::Unsupported);
    expect("https://www.youtube.com/channel/UCRr1xG_2WIDs18a6cIiCxeA", Kind::Unsupported);
    // Known service, nothing to open.
    expect("https://www.youtube.com/playlist?list=PL1", Kind::Unsupported);
    expect("https://www.youtube.com/@someone", Kind::Unsupported);
    expect("https://www.youtube.com/channel/UC1234567890", Kind::Unsupported);
    expect("https://www.youtube.com/", Kind::Unsupported);
    expect("https://www.youtube.com/watch?v=short", Kind::Unsupported);
    expect("https://www.youtube.com/watch?list=PL1234567890", Kind::Unsupported);
    expect("https://youtu.be/", Kind::Unsupported);
    expect("https://youtu.be/dQw4w9WgXc!", Kind::Unsupported);
    CHECK(links::parse(std::string_view("https://youtu.be/dQw4w9WgXcQ")).service == Service::YouTube);
}

static void testMusicBrainz() {
    std::printf("musicbrainz\n");
    const char* id = "a1b2c3d4-e5f6-4789-8abc-def012345678";
    expect("https://musicbrainz.org/release-group/a1b2c3d4-e5f6-4789-8abc-def012345678", Kind::MbReleaseGroup, id);
    expect("https://musicbrainz.org/release/a1b2c3d4-e5f6-4789-8abc-def012345678/cover-art", Kind::MbRelease, id);
    expect("https://beta.musicbrainz.org/artist/A1B2C3D4-E5F6-4789-8ABC-DEF012345678", Kind::MbArtist, id);
    expect("musicbrainz.org/recording/a1b2c3d4-e5f6-4789-8abc-def012345678?tab=x", Kind::MbRecording, id);
    expect("https://musicbrainz.org/label/a1b2c3d4-e5f6-4789-8abc-def012345678", Kind::Unsupported);
    expect("https://musicbrainz.org/release-group/not-an-mbid", Kind::Unsupported);
    expect("https://musicbrainz.org/", Kind::Unsupported);
    CHECK(links::isMbid("a1b2c3d4-e5f6-4789-8abc-def012345678"));
    CHECK(!links::isMbid("a1b2c3d4e5f64789-8abc-def012345678x"));
    CHECK(!links::isMbid("g1b2c3d4-e5f6-4789-8abc-def012345678"));
}

static void testNotLinks() {
    std::printf("not links\n");
    expect("", Kind::None);
    expect("   ", Kind::None);
    expect("Sezen Aksu", Kind::None);
    expect("tarkan şımarık", Kind::None);
    expect("spotify", Kind::None);
    expect("https://example.com/track/5sWHDYs0csV6RS48xBl0tH", Kind::None);
    expect("https://notyoutube.com/watch?v=dQw4w9WgXcQ", Kind::None);
    expect("https://open.spotify.com.evil.example/track/5sWHDYs0csV6RS48xBl0tH", Kind::None);
    expect("listen https://open.spotify.com/track/5sWHDYs0csV6RS48xBl0tH now", Kind::None);
    expect("ftp", Kind::None);
    expect("youtube", Kind::None);
    // user@host / port are not part of the host name.
    expect("https://user@open.spotify.com:443/track/5sWHDYs0csV6RS48xBl0tH", Kind::SpotifyTrack, "5sWHDYs0csV6RS48xBl0tH");
    // UTF-16 overload
    CHECK(links::parse(std::wstring_view(L"https://youtu.be/dQw4w9WgXcQ")).kind == Kind::YouTubeVideo);
    CHECK(links::parse(std::wstring_view(L"  spotify:album:5sWHDYs0csV6RS48xBl0tH ")).kind == Kind::SpotifyAlbum);
    CHECK(links::parse(std::wstring_view(L"şarkı")).kind == Kind::None);
    CHECK(links::parse(std::wstring_view(L"https://youtu.be/dQw4w9WgXcş")).kind == Kind::Unsupported);
    CHECK(links::isSpotifyId("5sWHDYs0csV6RS48xBl0tH"));
    CHECK(!links::isSpotifyId("5sWHDYs0csV6RS48xBl0t"));
    CHECK(links::isVideoId("dQw4w9WgXcQ"));
    CHECK(!links::isVideoId("dQw4w9WgXc"));
}

// "Birlikte dinle" invites (app/JamInvite decodes the token; here only the shape is recognized).
static void testJamInvites() {
    std::printf("shadetube invites\n");
    const std::string token = "AQDksWkBc3RhcnQtdGhlLXBhcnR5LW5vdy1wbGVhc2UtYW5kLXRoYW5rcy1tYW55LXRpbWVzYnJva2VyLmVtcXguaW86ODA4NC9tcXR0";
    const std::string link = "shadetube://jam/" + token;
    expect(link.c_str(), Kind::JamInvite, link.c_str());
    const auto l = links::parse(std::string_view(link + "/"));   // browsers add a slash
    CHECK(l.kind == Kind::JamInvite && l.service == Service::ShadeTube);
    CHECK(links::parse(std::string_view("  <" + link + ">  ")).kind == Kind::JamInvite);
    CHECK(links::parse(std::string_view("SHADETUBE://JAM/" + token)).kind == Kind::JamInvite);
    CHECK(links::parse(std::wstring_view(L"shadetube://jam/" + std::wstring(token.begin(), token.end()))).kind == Kind::JamInvite);
    expect("shadetube://jam/short", Kind::Unsupported);
    expect(("shadetube://jam/" + token + "$").c_str(), Kind::Unsupported);
    expect("shadetube://other/thing", Kind::Unsupported);
    CHECK(links::parse(std::string_view("shadetube://jam/x")).service == Service::ShadeTube);
    CHECK(links::parse(std::string_view("join " + link)).kind == Kind::None);   // text around it: searched
    // Blend invites: the same token shape under their own prefix.
    const std::string blend = "shadetube://blend/" + token;
    expect(blend.c_str(), Kind::BlendInvite, blend.c_str());
    CHECK(links::parse(std::string_view(blend + "/")).kind == Kind::BlendInvite);
    CHECK(links::parse(std::string_view("SHADETUBE://BLEND/" + token)).kind == Kind::BlendInvite);
    CHECK(links::parse(std::string_view("\"" + blend + "\"")).service == Service::ShadeTube);
    expect("shadetube://blend/short", Kind::Unsupported);
    expect(("shadetube://blend/" + token + "!").c_str(), Kind::Unsupported);
}

static void song(const char* title, const char* channel, const char* artist, const char* name) {
    const auto s = links::videoSong(title, channel);
    if (s.artist != artist || s.title != name) {
        std::printf("  FAIL videoSong(\"%s\", \"%s\") = {\"%s\", \"%s\"} (want {\"%s\", \"%s\"})\n", title, channel,
                    s.artist.c_str(), s.title.c_str(), artist, name);
        ++g_failures;
    }
}

static void testVideoSong() {
    std::printf("video song\n");
    song("Tarkan - Şımarık (Official Video)", "TarkanVEVO", "Tarkan", "Şımarık");
    song("Şımarık", "Tarkan - Topic", "Tarkan", "Şımarık");
    song("Never Gonna Give You Up", "Rick Astley", "Rick Astley", "Never Gonna Give You Up");
    song("Rick Astley - Never Gonna Give You Up (Official Music Video) [HD]", "Rick Astley", "Rick Astley",
         "Never Gonna Give You Up");
    song("Daft Punk - Get Lucky (feat. Pharrell Williams) [Official Audio]", "Daft Punk", "Daft Punk",
         "Get Lucky (feat. Pharrell Williams)");
    song("Artist - Song (Live)", "Channel", "Artist", "Song (Live)");
    song("Eclipse (Remix)", "Some Channel", "Some Channel", "Eclipse (Remix)");
    song("Artist \xE2\x80\x93 Song [Lyrics]", "Lyrics Channel", "Artist", "Song");
    song("Artist — Song (Lyric Video)", "Lyrics Channel", "Artist", "Song");
    song("Sezen Aksu - Gidiyorum (Klip)", "Sezen Aksu Official", "Sezen Aksu", "Gidiyorum");
    song("Müslüm Gürses - Nilüfer (Sözleri)", "Arşiv", "Müslüm Gürses", "Nilüfer");
    song("Song - With - Dashes (Official Video)", "Band", "Song", "With - Dashes");
    song("(Official Video)", "Band", "Band", "(Official Video)");
    song("Artist - 'Quoted Song' (Official Audio)", "Label", "Artist", "Quoted Song");
    song("Song Title - Topic Style", "Real Artist - Topic", "Real Artist", "Song Title - Topic Style");
    song("  Spaced   Out  -  Song  ", "  Chan  ", "Spaced Out", "Song");
    song("Artist - Title \xE3\x80\x90MV\xE3\x80\x91", "Label", "Artist", "Title");
    song("Artist - Title [4K Remaster]", "Label", "Artist", "Title [4K Remaster]");
    song("-Leading", "Chan", "Chan", "-Leading");
}

int main() {
    testSpotify();
    testYouTube();
    testMusicBrainz();
    testNotLinks();
    testJamInvites();
    testVideoSong();
    std::printf(g_failures ? "\n%d FAILURE(S)\n" : "\nall links checks passed\n", g_failures);
    return g_failures ? 1 : 0;
}
