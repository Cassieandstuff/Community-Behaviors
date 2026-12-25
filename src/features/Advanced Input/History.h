#pragma once

#include "Timeline.h"

#include <hky/locomotion/ActionHistory.h>

#include <functional>
#include <limits>
#include <string>

namespace RE { class Actor; }

/// @file
/// @brief Every actor's action history (engine locomotion/ActionHistory.h): what each loaded actor did, with game-time
///        stamps, kept by moment id (Timeline.h). The player's is the timeline's own, a long record
///        (ActionHistory::kLong); every other actor gets a ring of ActionHistory::kCapacity entries while it is loaded.
/// @note  What is recorded, for every actor: the timeline's moments on their edges (Land, Jump, AttackStart, AttackEnd,
///        Block, Stagger), Hit and HitConfirm (the detail is the hit's TESHitEvent flags: power, sneak, bash, blocked),
///        and the graph events in kGraphEvents as moments of their own name. The move events sent to an actor's graph
///        (reach, leap, catch, grab, climb, vault, letGo, through) are recorded as Asked when sent (once while the same ask still waits), and as
///        Expired 0.2 s later unless the node that answers recorded Taken for one of that frame's asks. The player's asks and outcomes come from
///        the actions list (Actions.h), the stick's gestures from the controller.
/// @note  Thread-safe: graph events arrive on the graphs' update threads. Each actor records under its own lock; the
///        actor table is taken shared to find one, exclusively only to add or prune.
/// @note  Design: .sessions/plans/input-buffer.md (dragonbreak/controller), stage 3.

namespace CB::feature::input {

    /// @brief Records an entry for `actor` on the game clock. The player's goes to the timeline (RecordAction).
    /// @note  Nothing is recorded past kMaxActors actors at once (logged once).
    void RecordFor(const RE::Actor* actor, MomentId id, hky::locomotion::HistoryPhase phase, int detail = 0,
                   float heading = std::numeric_limits<float>::quiet_NaN());

    /// @brief Calls `read` with `actor`'s history and the game clock, under the history's lock.
    /// @return false, without calling it, when the actor has none.
    /// @note  `read` must not record (the lock is held).
    bool ReadHistory(const RE::Actor* actor, const std::function<void(const hky::locomotion::ActionHistory&, double now)>& read);

    /// @brief Actors kept apart from the player at once.
    inline constexpr int kMaxActors = 256;

    /// @brief "12 actors, 34 entries/s": what the histories hold and how fast they fill. Thread-safe.
    std::string ActorHistoryStatus();

    /// @brief Counts one recorded entry, for the rate. Thread-safe.
    void CountRecord();

    /// @brief The moment edges of every loaded actor, the player included, recorded on their rising edges; prunes the
    ///        histories of actors no longer loaded. Run by the timeline's poll, before it writes `fCBSince<Name>`.
    /// @pre   Main thread.
    void WatchActors(float dt);

}  // namespace CB::feature::input
