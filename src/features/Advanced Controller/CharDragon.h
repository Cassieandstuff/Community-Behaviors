#pragma once

#include "CharGround.h"

#include <hky/runtime/Physics.h>

/// @file
/// @brief The player on a dragon (dragon-climb.md, the narrow version for the user's video): falling past one, Jump catches the
///        nearest hold in reach; hung there she goes where its bone goes, flying included; the stick takes her to the next hold;
///        Jump leaps off and Sneak lets go, each with the hold's own speed.
/// @note  The holds are traversal's (hky/locomotion/SkinHolds.h), found once per dragon model from its .nif. Their pose is the
///        dragon's drawn bones, a frame old, led on by each hold's own velocity.
/// @note  Shortcuts (written down as the orchestrator asked; none is in the way of moving-holds.md): only the player, only dragons
///        (ActorTypeDragon), one bone per hold, a fixed grip (she never lets go by herself), she stays upright to the world while
///        it rolls, her body at a fixed offset from the hold, no clip of its own yet (moves').
/// @note  With no dragon within kNear of her, Step returns None at once and nothing behaves differently.
/// @note  Game units throughout.

namespace CB::feature::controller::dragon {

    /// @brief What the step asks of the controller this step.
    enum class Does : std::uint8_t {
        None,    ///< not on a dragon: the usual step runs
        Holds,   ///< on it: move at `velocity`, in the air to the engine, no gravity and no fall counted
        Off,     ///< she left it this step at `velocity`: in the air, falling from here
    };

    struct Out {
        Does               does = Does::None;
        hky::physics::Vec3 velocity;
    };

    /// @brief One step of the player's controller. `velocity` is hers now; `falling` she is in the air of her own (not hanging, not
    ///        on a leap the hang flies), so a Jump may catch a hold.
    /// @note  Sets and clears the controller's kNoCharacterCollisions while she is on, so her capsule and the dragon's don't push.
    Out Step(::bhkCharacterController& c, const Hull& hull, const hky::physics::Vec3& velocity, bool falling, float dt);

    /// @brief Whether she is on a dragon now.
    bool On();

}  // namespace CB::feature::controller::dragon
