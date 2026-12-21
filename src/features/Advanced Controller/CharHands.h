#pragma once

#include "CharGround.h"

#include <hky/locomotion/Hands.h>

/// @file
/// @brief The player's hands on what is round her (traversal plan 2n, locomotion::HandSolver): each finds its own hold, is planted on it
///        and stays until its arm cannot keep it. Tops come from the affordance ring, faces from a few rays out of each shoulder.
/// @note  Written to Advanced Locomotion every frame, each hand its own (bound on TR_HandIkControls, L and R): TR_HandIkTarget (VECTOR4,
///        world, game units), TR_HandHoldWeight (REAL, eased here: the controls' own fades are 0), TR_HasHandHold (BOOL, while the weight
///        is above 0), TR_HandIkNormal (VECTOR3, where the back of the hand faces) and TR_HandIkNormalOn (REAL). TR_GestureWeight (REAL)
///        is how far she leans for them.
/// @note  None with a weapon drawn, sneaking, swimming, seated, mounted, in the air or on a beam; and not the hand that carries a torch.

namespace CB::feature::controller::hands {

    /// @brief One step of feeling for faces beside and in front of her, from the predictor. Does nothing while she could take no hold.
    void Look(const Hull& hull, float facing);

    /// @brief The knobs, tuned live from the Debug page for the session.
    struct Tuning {
        bool  on = true;
        hky::locomotion::HandTunables solver;
        float inset    = 4.0f;   ///< game units a hold on a top sits back over the lip
        float topOn    = 0.0f;   ///< how far the back of the hand is turned up on a top ...
        float faceOn   = 1.0f;   ///< ... and out of the face on a wall
    };
    Tuning Get();
    void   Set(const Tuning& t);

    /// @brief How far the palm of `actor`'s hand `side` (0 the left) is from `target` (world, game units) as it is drawn now; -1 without the bone.
    float PalmOff(RE::Actor* actor, std::size_t side, const RE::NiPoint3& target);

}  // namespace CB::feature::controller::hands
