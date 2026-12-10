#pragma once

#include <string>

/// @file
/// @brief The player's action timeline (engine locomotion/ActionTimeline.h): what the character just did. Each moment
///        has a name; the graph reads it as the float `fCBSince<Name>`, seconds of game time since it was last marked,
///        held at kNeverSince, written each input dispatch. Chooser rows read it through `GraphVar("fCBSince<Name>")`,
///        conditions and expressions by name.
/// @note  Built in: Land (after a real fall: airborne at least 0.3 s), Jump, AttackStart, AttackEnd (the engine's
///        attack state leaving and reaching none), Block (IsBlocking rising), Stagger (IsStaggering rising), Hit (the
///        player was hit), HitConfirm (the player hit something). Every action on the actions list (Actions.h) is a
///        moment of its own name, marked when a graph answers it: `fCBSinceDodge`.
/// @note  A graph declares each `fCBSince<Name>` it reads (GraphSymbols.json); an undeclared one is not written.
/// @note  Main thread only, but TimelineStatus.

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

    /// @brief The latest entries, newest first, for the config page: "Dodge 0.4 s, Land 2.1 s". Thread-safe.
    std::string TimelineStatus();

}  // namespace CB::feature::input
