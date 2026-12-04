#pragma once
// Sesli kitaplar: the pieces other screens use (implemented in app/AudiobooksPage.cpp).
#include "app/Podcasts.h"

#include <functional>
#include <string>

namespace st::ui {
class Column;
class Widget;
} // namespace st::ui

namespace st::app {

// The book a track is a section of ("" = not a book's section: a song, a station, a podcast episode).
std::string audiobookOf(const std::string& trackId);
// The track playing now is a book's section (the sleep timer says "Bölüm bitince", Discord shows nothing).
bool playingAudiobook();
// Opens a book's page.
void openAudiobook(const std::string& bookId);
// Plays a book from where its listener is (the book loaded first when this session hasn't seen it).
void resumeAudiobook(const std::string& bookId);
// Plays a book from one of its sections on, in order (a section's "Çal" in an episode menu).
void playAudiobookSection(const podcast::Episode& section);

// Dev (--play-episode "https://librivox.org/rss/<id>[#n]"): the book from section n (0 = the first) on, or without
// "#n" from where its listener is, through the same path as the book page's buttons.
void devPlayAudiobook(const std::string& bookId, int section);

// Search's "Sesli kitaplar" tab: LibriVox books for `query` as cards in `c` (the browse language's first), a link to the
// same search on Sesli kitaplar; placeholders while the search runs (one at a time, the answers kept for the session),
// then `landed` (UI thread) so the page rebuilds the tab. `nav`: each card, for the page's arrow keys.
void addAudiobookResults(ui::Column* c, const std::wstring& query, const std::function<void(ui::Widget*)>& nav,
                         std::function<void()> landed);

} // namespace st::app
