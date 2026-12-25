#pragma once

/// @file
/// @brief The player's stick as she holds it, before anything steers it: its way and its length, in the world. The dragon and the new
///        parkour read it. Outside the old parkour, so its deletion leaves it (old-parkour-goes.md).

namespace hky::locomotion {
    struct Input;
}

namespace CB::feature::controller::stick {

    /// @brief This frame's stick, from the movement model's input before any steering, with its real length (`deflection`, 0 to 1; below 0:
    ///        the input's own). Led to an item (itemreach::Leads) the stick is not hers and reads as let go. CharFacing calls it.
    void Note(const hky::locomotion::Input& in, float deflection);
    /// @return whether she pushes it; `heading` its way (radians, the world's yaw), kept from the last push when she doesn't. Any thread.
    bool Held(float& heading);
    /// @return whether she pushes it; `x`, `y` the world vector, length 0 to 1. Any thread.
    bool Axes(float& x, float& y);

}  // namespace CB::feature::controller::stick
