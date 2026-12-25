#pragma once

/// @file
/// @brief Whether her own feet have the player, for what may only lead, turn or reach with her while they do.

namespace CB::feature::controller {

    /// @brief Whether something else has her: a move or a hold of her parkour, or a dragon. A plain jump or fall is not that. Any thread.
    bool OffFeet();

}  // namespace CB::feature::controller
