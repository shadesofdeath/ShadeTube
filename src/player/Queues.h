#pragma once
// Several named queues ("Sıra 1", "Çalışma", "Parti"; docs/DEVELOPMENT.md "Several queues"). The player plays the active
// queue: its items / play order / slot / context are the Player's own members. This set keeps the other queues exactly
// as they were left (songs, play order, the slot that played, its position, the context, shuffle and repeat), their
// names and which one is active, and writes / reads them as part of session.json. Pure bookkeeping (core + catalog):
// the Player adapts it, tests compile it with the Player.
#include "catalog/Models.h"
#include "core/Settings.h"

#include <nlohmann/json.hpp>

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace st::player {

using catalog::Track;

struct PlayContext {
    std::string uri;          // "album:<mbid>", "artist:<mbid>", "playlist:local:<id>", "liked", "search", ...
    std::wstring name;        // shown in the queue header ("Gece Sürüşü")
};

// One queue's content and place.
struct QueueState {
    std::vector<Track> items;
    std::vector<int> order;   // play order: indices into items
    int pos = -1;             // the slot that plays / was playing (-1: an empty queue)
    PlayContext context;
    int64_t positionMs = 0;   // where its song was left (0 for a station: it resumes live)
    bool shuffle = false;
    RepeatMode repeat = RepeatMode::Off;

    bool empty() const { return pos < 0 || pos >= static_cast<int>(order.size()); }
    // A broken state (an order that isn't a permutation of the items, a slot outside it) becomes the items in their
    // order, the slot clamped; items without a name go. Returns false when nothing playable is left (an empty queue).
    bool normalize();
};

class QueueSet {
public:
    static constexpr int kMax = 10;            // queues in all
    static constexpr int kMaxName = 40;        // characters of a name
    static constexpr int kSavedItems = 500;    // per queue in session.json: a window of the play order ...
    static constexpr int kSavedBack = 100;     // ... reaching this far back from its slot

    struct Entry {
        uint64_t id = 0;       // stable within the profile (never reused)
        int number = 0;        // "Sıra <number>" while unnamed
        std::wstring name;     // the user's name; "" = "Sıra <number>"
        QueueState state;      // an inactive queue's content (the active entry's lives in the Player)
    };

    QueueSet();   // one empty queue, "Sıra 1", active

    int size() const { return static_cast<int>(entries_.size()); }
    int active() const { return active_; }
    bool full() const { return size() >= kMax; }
    const Entry& at(int i) const { return entries_[static_cast<size_t>(i)]; }
    int indexOf(uint64_t id) const;            // -1 = none
    // The name as shown: the user's, else "Sıra <n>" in the UI language.
    std::wstring displayName(int i) const;
    // The number a new queue would get (the smallest one not in use).
    int nextNumber() const;

    // A new inactive queue holding `state`, after the others. Returns its index, -1 when kMax queues exist.
    int add(std::wstring name, QueueState state = {});
    // Trimmed, at most kMaxName characters; "" gives back "Sıra <n>". False for a bad index.
    bool rename(int i, std::wstring name);
    // Makes queue i the active one: `current` (the active queue as the player holds it) is stored in the entry being
    // left and the new active entry's state is handed out (moved: the set keeps none of it). nullopt, and nothing
    // changes, for a bad index or the queue already active.
    std::optional<QueueState> activate(int i, QueueState current);
    // Removes an inactive queue (the active one must be left first). False for the active one, a bad index or the last.
    bool remove(int i);

    // ---- session.json --------------------------------------------------------------------------------------------------
    // {"active": <id>, "nextId": n, "list": [{"id", "num", "name", "state"}]}: "state" only for inactive queues.
    nlohmann::json toJson() const;
    // Tolerant: anything unusable leaves the default set (one queue). The active entry's state is not read (it is the
    // session's top-level queue). Returns false when it fell back to the default.
    bool fromJson(const nlohmann::json& j);

    // One queue in the session format: the active queue's top-level keys ("pos", "curId", "positionMs", "contextUri",
    // "contextName", "items" in play order, each with "o" = its rank in the item order so an unshuffle after a restart
    // gives the context's order back) plus "shuffle" / "repeat". At most kSavedItems slots around `pos` are written.
    static nlohmann::json stateToJson(const std::vector<Track>& items, const std::vector<int>& order, int pos,
                                      const PlayContext& context, int64_t positionMs, bool shuffle, RepeatMode repeat);
    static nlohmann::json stateToJson(const QueueState& s) {
        return stateToJson(s.items, s.order, s.pos, s.context, s.positionMs, s.shuffle, s.repeat);
    }
    // Reads it back (older files: no "o", no shuffle / repeat). An empty or unreadable state gives an empty queue.
    static QueueState stateFromJson(const nlohmann::json& j);
    static nlohmann::json trackToJson(const Track& t);
    static Track trackFromJson(const nlohmann::json& j);

private:
    std::vector<Entry> entries_;
    int active_ = 0;
    uint64_t nextId_ = 2;
};

} // namespace st::player
