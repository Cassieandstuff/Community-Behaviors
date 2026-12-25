#pragma once

#include <RE/B/BSCoreTypes.h>

/// @file
/// @brief Human NPCs going round people in their way instead of through them (N4c). The game works out the way round itself
///        (MovementPlanner_StepRound); this knows when it does, so CB's path following leaves that way alone.
/// @note  Following the path (travel::Pursue) aims at a point on it, whatever the planner asked for within 90 degrees: it
///        took a step round someone back onto the line they stand on.

namespace CB::feature::controller::people {

    /// @brief Whether the game has `npc` step round someone now, or did a moment ago: its own way goes before its path's.
    /// @note  Any thread's.
    bool SteppingRound(RE::FormID npc);

}  // namespace CB::feature::controller::people
