#pragma once

#include <optional>
#include <string_view>

/// @file
/// @brief The player's animation float slots by name: numbers a clip authors (a float track on one of the skeleton's
///        float slots) and the graph blends, for features to read.
/// @note  Any bundle adds a slot by patching the skeleton's `floatSlots`; a skeleton without the asked name reads as
///        unwritten. Names are compared exactly.
/// @note  Third person only: a first-person graph of the player is ignored.

namespace CB::platform::anim {

    /// @brief An asked slot; kNoFloatSlot reads as unwritten.
    using FloatSlotId                  = int;
    inline constexpr FloatSlotId kNoFloatSlot = -1;

    /// @brief Asks for a slot by name; the same name gives the same id.
    /// @pre   Called during static initialization: the set is fixed once graphs run.
    /// @return kNoFloatSlot (and logs) when too many slots are asked for.
    FloatSlotId AskFloatSlot(std::string_view name);

    /// @return the slot's value in the player's last generated frame, or nothing when no clip wrote it. Any thread.
    /// @note  The engine eases a slot to 0 while its last writer fades out, but shows a new writer's value in full on
    ///        the first frame: a reader smooths a jump itself.
    /// @note  The camera updates before the player's graph each frame, so it reads the previous frame's value.
    std::optional<float> PlayerFloat(FloatSlotId id);

}  // namespace CB::platform::anim
