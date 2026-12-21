#pragma once

#include <hky/locomotion/LimbHold.h>

#include <cstdint>
#include <optional>

class hkbCharacter;

/// @file
/// @brief The limb hold's driver (traversal plan 2bbb): a limb the playing clip has down is drawn where it came down, within what the graph's
///        CBLimbHoldControlsModifier allows, its two bones bent to reach and the body brought down where they are too short.
/// @note  After the drawn root has its offset, which moves the limbs with it, and before the hands and the game's foot IK: that one finds the
///        ground under where the foot now is.
/// @note  Held in the world: on a cart or a lift a foot is dragged along at the limit.

namespace CB::feature::limbhold {

    /// @brief Who says which limbs are down: LimbHoldSource. One so far; another is a case in the driver's Downs.
    enum class Source : std::int8_t { PoseSearch };

    struct Allowance {
        hky::locomotion::LimbHold::Leave leave;
        float                            drop   = 0.0f;   ///< units the body may come down
        Source                           source = Source::PoseSearch;
    };
    /// @brief What `character`'s graph allows this frame; `timestep` is the graph's. Not said in a frame, nothing is held.
    void Allow(const ::hkbCharacter* character, const Allowance& allowance, float timestep);

    /// @brief How far a limb that stayed down went all the same, as it was drawn: units along the ground and radians about the upright, in a frame.
    struct Stray {
        float moved = 0.0f, turned = 0.0f;
    };
    /// @brief `bone`'s in the last frame drawn, once; none when it was not down through it, or nothing is held for `character`.
    /// @note  For the node's update, which comes before this frame's pose: what it hears is a frame old.
    std::optional<Stray> TakeStray(const ::hkbCharacter* character, int bone);

}  // namespace CB::feature::limbhold
