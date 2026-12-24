#pragma once

/// @file
/// @brief The item each hand has just taken, still seen in it until the hand is behind her hip (item reach). It is in her inventory from the touch: what
///        she holds is a copy of its mesh on her hand bone, gone again when the pickup clip says it is stowed (Interact:Stow).
/// @note  Main thread only.

#include <hky/locomotion/Reach.h>
#include <hky/runtime/Physics.h>

namespace CB::feature::controller::helditem {

    /// @brief Whether `hand` holds the copy of what it took, seen or not yet.
    bool Holds(hky::locomotion::Hand hand);

    /// @brief Makes the copy, as the item lies now; what `hand` held before goes. Call right before it is taken: afterwards its mesh is gone.
    /// @param at   The place on it that goes to the palm, however far off it lies.
    /// @param for_ Seconds after which it goes whatever the clip says.
    /// @note  It shows only once the item itself has left the world (a book opened may be left lying); an item that never does shows no copy.
    void Take(RE::PlayerCharacter& player, RE::TESObjectREFR& item, hky::locomotion::Hand hand, const hky::physics::Vec3& at, double for_, double now);

    /// @brief No clip will say when it is stowed: what `hand` holds goes at `at`.
    void Leave(hky::locomotion::Hand hand, double at);

    /// @brief Once a frame while the game runs.
    void Tick(double now);

    /// @brief `gone` seconds passed while the game stood still: what is timed here waits too.
    void Skip(double gone);

}  // namespace CB::feature::controller::helditem
