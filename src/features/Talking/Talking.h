#pragma once

#include <hky/locomotion/PoseSearch.h>

namespace RE { class Actor; }

/// @file
/// @brief Talking gestures: the log of what AL's `TK_Talking` node picks. The gestures themselves are the graph's (AL's Talking.hkx
///        and its layer in 0_master); nothing here changes a pick.

namespace CB::feature::talking {

    /// @brief Logs the gesture `step` switched to and why, when `node` is the talking node and `logs.talking` is on.
    /// @pre   `step.switched`.
    /// @note  Called from the character's graph update, on any of Havok's graph threads. At most 400 lines a session.
    void Picked(const RE::Actor& actor, const char* node, const hky::locomotion::Database& db, const hky::locomotion::MatchStep& step);

}  // namespace CB::feature::talking
