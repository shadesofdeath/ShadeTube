#pragma once
// "Ana sayfayı düzenle" (docs/DEVELOPMENT.md, "Customize Home"): which Home shelves the user hid, the order they put
// them in and the collections pinned to the "Sabitlenenler" shelf. One layout per Spotify account (app/Accounts:
// home-layout.json in its folder; the profile's own without an account). Standalone (core only) so tests compile it
// directly; the store functions are UI-thread only.
//
// Shelves are named by stable ids the page gives them ("pinned", "recent", "smart", "spotify:<section uri>",
// "ytm:<title>", "mb:artists"...). The page builds its shelves in their natural order and asks arrange() where each
// goes: the ones the user placed keep the user's order, a shelf the layout has never seen (a new feature's shelf, one of
// Spotify's personalized shelves with a new id) shows up right after its natural predecessor. Ids that are not on the
// page right now keep their place in the saved order, so a shelf that comes and goes (Yeni çıkanlar) returns where the
// user put it.
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace st::app::homelayout {

inline constexpr const char* kPinnedShelf = "pinned";   // "Sabitlenenler"
inline constexpr size_t kMaxOrder = 200;                // saved order entries (absent ones go first beyond it)
inline constexpr size_t kMaxHidden = 100;
inline constexpr size_t kMaxPins = 48;

// An item pinned to the "Sabitlenenler" shelf. What the card shows is kept with it, so it still shows when the item
// is no longer in the library (the page refreshes it from the library when it can).
struct Pin {
    std::string kind;      // "playlist" | "album" | "artist" | "liked" | "smart"
    std::string id;        // its id as the routes take it ("" for Liked Songs)
    std::string name;
    std::string subtitle;  // "Albüm · Sanatçı"..., as shown when it was pinned
    std::string image;     // a picture URL ("" = the placeholder)
    int64_t at = 0;        // unix seconds when it was pinned
    bool same(const std::string& k, const std::string& i) const { return kind == k && id == i; }
};

struct Layout {
    std::vector<std::string> order;    // shelf ids in the user's order ("" = never arranged: the natural order)
    std::vector<std::string> hidden;   // hidden shelf ids
    std::vector<Pin> pins;             // in the shelf's order (the newest first)
    bool isHidden(const std::string& id) const;
    bool isPinned(const std::string& kind, const std::string& id) const;
    bool customized() const { return !order.empty() || !hidden.empty(); }
};

// The order to show the shelves of `natural` (the page's own order) in; see the header comment.
std::vector<std::string> arrange(const std::vector<std::string>& natural, const Layout& l);
// `id` moved to index `to` of `shown` (the arranged ids on screen now): the layout's order becomes `shown` with that
// move, the saved ids that are not on screen kept after the same neighbours as before. Returns false when nothing moved.
bool move(Layout& l, const std::vector<std::string>& shown, const std::string& id, int to);
bool setHidden(Layout& l, const std::string& id, bool hidden);   // false: unchanged
bool pin(Layout& l, Pin p);                                      // newest first; false: already pinned / no room
bool unpin(Layout& l, const std::string& kind, const std::string& id);
void reset(Layout& l);   // the natural order, every shelf shown; the pins stay

// home-layout.json. A missing file is an empty layout; a damaged one is kept as .bad and read as empty.
std::string toJson(const Layout& l);
Layout fromJson(const std::string& text, bool* damaged = nullptr);
Layout load(const std::filesystem::path& file);
bool save(const Layout& l, const std::filesystem::path& file);

// ---- The store (UI thread) ---------------------------------------------------------------------------------------
const Layout& current();                          // loaded on first use
void update(const std::function<void(Layout&)>& change);   // applies, saves, bumps revision(), notifies
void setStoreFile(const std::filesystem::path& file);      // another account: reads that file (listeners notified)
uint64_t revision();
// Called after every change while `owner` lives (a Lifetime::Ref, core/Async.h): pages subscribe for their lifetime.
void subscribe(std::weak_ptr<const void> owner, std::function<void()> fn);

} // namespace st::app::homelayout
