#pragma once

#include "CharGround.h"
#include "CharMovementModel.h"

/// @file
/// @brief The player pushing at something she cannot pass (traversal plan 2m): it is a beam's end over again. She is slowed to stop at
///        it, so motion matching has a stand to play and not a run on the spot. Her hands find it themselves (CharHands.h).
/// @note  Head on only: at a slant she slides along it, as the collision has always had it. With solved launches on, nothing up to a
///        fence's height stops her once the stick has been held at it (CharIntent.h), at any gait: it is vaulted or strided over, and
///        slowed to a stand short of it she would be too slow to.
/// @note  Read by a sweep of her hull along the stick, not from the predicted path: once she is slowed the path no longer runs into
///        anything, and the wall would come and go.

namespace CB::feature::controller::wall {

    /// @brief One step of looking: what stands in the way the stick points, from the predictor, beside the place query.
    void Look(const Hull& hull);

    /// @brief The player's frame: caps the model's speed to stop at what Look found, and once there has her stand and face it.
    void Steer(move::Input& in, move::Caps& caps);

}  // namespace CB::feature::controller::wall
