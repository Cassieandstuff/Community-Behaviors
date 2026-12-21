#pragma once

#include "CharGround.h"

#include <hky/locomotion/Footfalls.h>

#include <span>

/// @file
/// @brief A test view (traversal plan 2r): where each of her feet comes down next (locomotion::NextFootfalls), and the place it would take
///        there (SettleFoot). It moves nothing: her legs are the clip's and the game's foot IK's, as they were.
/// @note  And its proof: the place told a fifth of a second before against where the foot bone is when the clip plants it, and how far the
///        foot then slides while it is down. Legs are aimed by this only once the first is small.
/// @note  Off at every launch; the Parkour page turns it on for the session. The HUD draws it (bDebugHud). The player's alone, while motion
///        matching plays.

namespace CB::feature::controller::feet {

    bool On();
    void SetOn(bool on);

    /// @brief What her feet's sliding is counted under: her drawn root's limit (units) and, from the pose search, how soon it is to be back
    ///        (seconds) and whether it changed clips. A change of either number tells the log what was counted under the old ones and counts
    ///        afresh.
    /// @note  Counted whenever the HUD is on, the view or no: a comparison must not hang on a switch.
    void Allowed(float most);
    void Played(float catchUp, bool switched);

    /// @brief One physics step: `path` is her root from now on (game units, Skyrim headings, ascending times).
    void Look(const Hull& hull, std::span<const hky::locomotion::RootAhead> path);

}  // namespace CB::feature::controller::feet
