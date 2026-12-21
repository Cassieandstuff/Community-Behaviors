#pragma once

#include "CharGround.h"

#include <hky/locomotion/MeshEdges.h>
#include <hky/locomotion/Places.h>

#include <span>

/// @file
/// @brief A test view (traversal plan 2q): her own collision shape wherever she could stand round her (locomotion::SpotField), in the colour
///        of what would come of it: somewhere she can go now, somewhere she fits but cannot go from here, and, in red, somewhere she does
///        not fit, with what is in the way. It moves nothing.
/// @note  And its proof: where each leap meant to come down against where it did, and any spot it calls red that she stands on. What is
///        worked out here is kept for the traversal itself only once those agree.
/// @note  Off at every launch; the Parkour page turns it on for the session. The HUD draws it (bDebugHud). It reads the mesh's edges
///        (CharMeshEdges.h), shown or not.

namespace CB::feature::controller::spots {

    bool On();
    void SetOn(bool on);

    /// @brief What the place query was last asked and answered, from it: where she can go now.
    void Asked(const hky::locomotion::PlaceQuery& q, const hky::locomotion::LaunchTunables& launch, const hky::locomotion::PlaceAnswer& a);

    /// @brief One step, after the mesh's: tries her on a few spots and shows them.
    void Look(const Hull& hull, std::span<const hky::locomotion::MeshLips::Spot> lips, std::span<const hky::locomotion::Post> posts);

    /// @brief A leap has left for (x, y, z), game units.
    void Leapt(const char* what, float x, float y, float z);
    /// @brief She is down again. `meant`: where the leap was for; false when she went on over it with Jump held, which is no miss.
    void Landed(const Hull& hull, bool meant);

}  // namespace CB::feature::controller::spots
