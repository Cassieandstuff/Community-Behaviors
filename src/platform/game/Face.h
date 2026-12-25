#pragma once

#include <PCH.h>

/// @file
/// @brief Game functions of an actor's face, declared so features can call them and Override<&fn> them.

namespace CB::platform::game {

    /// @brief Shapes a head from its final face values (BSFaceGenAnimationData's phoneme3, modifier3, expression3 and
    ///        custom3): for each part of the head, the tri's shapes at those weights.
    /// @param reset the parts start over from their unshaped vertices
    /// @note  Phonemes show within fTalkingDistance:LOD and modifiers within fLodDistance:LOD, whatever the values say.
    /// @note  Callers: Main::Update for the heads queued this frame, and one more (AE 0x1404334e0).
    void BSFaceGenNiNode_ApplyMorphs(RE::BSFaceGenNiNode* head, bool reset);

}  // namespace CB::platform::game
