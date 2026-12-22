#pragma once

#include <hky/locomotion/ActionHistory.h>

#include <cstdint>
#include <functional>
#include <limits>
#include <string>

/// @file
/// @brief The player's action timeline (engine locomotion/ActionTimeline.h): what the character just did. Each moment
///        has a name; the graph reads it as the float `fCBSince<Name>`, seconds of game time since it was last marked,
///        held at kNeverSince, written each input dispatch. Chooser rows read it through `GraphVar("fCBSince<Name>")`,
///        conditions and expressions by name.
/// @note  Built in: Land (after a real fall: airborne at least 0.3 s), Jump, AttackStart, AttackEnd (the engine's
///        attack state leaving and reaching none), Block (IsBlocking rising), Stagger (IsStaggering rising), Hit (the
///        player was hit), HitConfirm (the player hit something), marked for every actor (History.h). So are the graph
///        events History.h lists, each a moment of its own name (`fCBSinceweaponSwing`), and the stick's StickSnap and
///        StickSpin (the player's). Every action on the actions list (Actions.h) is a moment of its own name, marked
///        when a graph answers it: `fCBSinceDodge`.
/// @note  A graph declares each `fCBSince<Name>` it reads (GraphSymbols.json); an undeclared one is not written.
/// @note  The timeline is a view over the player's action history (engine locomotion/ActionHistory.h): a moment is an
///        Event entry, and the actions list records each action's asks and outcomes into the same history under the
///        action's moment id (RecordAction). A Taken action counts as its moment, so `fCBSince<Name>` is unchanged.
/// @note  Main thread only, but MarkMoment, RecordAction, ReleaseMoment, ReadPlayerHistory, TimelineStatus and
///        HistoryStatus, which take the timeline's lock, and the clock.

namespace CB::feature::input {

    using MomentId = int;
    inline constexpr MomentId kNoMoment   = -1;
    /// @brief What `fCBSince<Name>` reads for a moment longer ago than this, or never.
    inline constexpr float    kNeverSince = 10.0f;

    /// @pre During static initialization. The same name gives the same id.
    MomentId RegisterMoment(const std::string& name);
    /// @brief The moment happened now. `detail` is the caller's (a dodge's direction).
    void     MarkMoment(MomentId id, int detail = 0);
    /// @brief Seconds of game time since the moment, at most kNeverSince.
    float    SinceMoment(MomentId id);

    /// @brief Records an ask or an outcome of the action whose moment is `id`, on the timeline's game clock and frame.
    ///        `detail` is the phase's: RefuseReason for Refused, ExpireReason for Expired, else the caller's.
    /// @param heading the world heading it was asked or done along, radians; NaN for none.
    void RecordAction(MomentId id, hky::locomotion::HistoryPhase phase, int detail = 0,
                      float heading = std::numeric_limits<float>::quiet_NaN());
    /// @brief The action's button came up: its newest held ask keeps the release time, so its hold reads back
    ///        (light against power: ActionHistory::HeldFor).
    void ReleaseMoment(MomentId id);
    /// @brief Calls `read` with the player's history and the game clock, under the timeline's lock. `read` must not
    ///        record. Other actors: ReadHistory (History.h).
    void ReadPlayerHistory(const std::function<void(const hky::locomotion::ActionHistory&, double now)>& read);

    /// @brief Game seconds: the frame time summed while the game runs, the clock of every history. Thread-safe.
    double        GameClock();
    /// @brief Frames the game clock has counted. Thread-safe.
    std::uint64_t GameFrame();

    /// @brief Why an ask was refused, as a Refused entry's detail. Recorded once per ask, for the first wait.
    enum RefuseReason : int {
        kRefusedByRule = 1,   ///< the action's `refusal`: the actor cannot at all now
        kRefusedBusy   = 2,   ///< its `busy` rule, or a `Cancel:<name>` track below -0.5
        kUnanswered    = 3,   ///< sent and no graph (or the engine) took it
        kOutranked     = 4,   ///< dropped at the press: a higher-priority request held the slot
    };
    /// @brief Why an ask expired, as an Expired entry's detail.
    enum ExpireReason : int {
        kWindowRanOut = 0,
        kReplaced     = 1,   ///< a newer press took its place
    };

    /// @brief The latest entries, newest first, for the config page: "Dodge 0.4 s, Land 2.1 s". Thread-safe.
    std::string TimelineStatus();
    /// @brief The latest history entries with their phases, newest first, and the combo chain: "Dodge taken 0.2 s,
    ///        Dodge asked 0.3 s (held 0.1 s), Land 2.1 s; chain 1". Thread-safe.
    std::string HistoryStatus();

}  // namespace CB::feature::input
