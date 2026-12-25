#pragma once

#include <cstdint>

/// @file
/// @brief How often Jump and Sneak have been pressed, every device as mapped: the dragon and the new parkour count presses by the change
///        in these. Outside the old parkour, so its deletion leaves them (old-parkour-goes.md).

namespace CB::feature::controller::presses {

    /// @brief Starts the count (once; any thread). It counts from then: CharFacing calls it every frame of the player's.
    void          Register();
    std::uint32_t Jumps();
    std::uint32_t Sneaks();

}  // namespace CB::feature::controller::presses
