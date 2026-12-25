#pragma once

#include <optional>
#include <span>
#include <string_view>

namespace RE {
    class Actor;
}

/// @file
/// @brief The animation float slots by name: numbers a clip authors (a float track on one of the skeleton's float slots)
///        and the graph blends, for features to read. The player's single slots (AskFloatSlot), or a whole scope of them
///        for any actor (ReadSlotScope).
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

    /// @brief One slot of a scope a clip wrote this frame.
    struct ScopedFloat {
        std::string_view name;   ///< what follows the scope's colon; valid during the call only
        float            value = 0.0f;
    };

    /// @brief Takes the slots of a scope an actor's clips wrote in one generated frame, in the skeleton's order.
    /// @note  Called for every generated frame of every actor's graph, with an empty span when nothing was written.
    /// @note  On the graph's update thread: several actors at once, one actor on one thread at a time.
    using ScopeReader = void (*)(RE::Actor& actor, std::span<const ScopedFloat> written);

    /// @brief Has `reader` called with the written slots named `<scope>:<name>`, for any actor (the player: third person).
    /// @note  The names are the skeleton's, so a bundle that adds slots to a scope needs no code.
    /// @pre   Called during static initialization, `scope` a string literal.
    void ReadSlotScope(std::string_view scope, ScopeReader reader);

}  // namespace CB::platform::anim
