#pragma once

#include <PCH.h>

/// @file
/// @brief Game functions of an actor's face, declared so features can call them and Override<&fn> them.

namespace CB::platform::game {

    /// @brief Shapes a head from its final face values (BSFaceGenAnimationData's phoneme3, modifier3, expression3 and
    ///        custom3): for each part of the head, the tri's shapes at those weights.
    /// @param reset the parts start over from their unshaped points
    /// @note  A head's flag 0x100 does the same as `reset` and is cleared at the end. BSFaceGenNiNode's update queues no
    ///        pass that has neither.
    /// @note  Phonemes show within fTalkingDistance:LOD and modifiers within fLodDistance:LOD, unless flag 0x100 is set.
    void BSFaceGenNiNode_ApplyMorphs(RE::BSFaceGenNiNode* head, bool reset);

}  // namespace CB::platform::game
