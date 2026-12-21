#pragma once

#include "CharGround.h"

#include <hky/locomotion/EdgeTrace.h>
#include <hky/locomotion/MeshEdges.h>

#include <span>

/// @file
/// @brief A test view (traversal plan 2p): the edges round her read out of the collision's triangles (locomotion::MeshLips), drawn beside
///        the ring's, which rays find. It moves nothing: no hand, foot or leap asks it.
/// @note  Off at every launch; the Parkour page turns it on for the session. The HUD draws it (bDebugHud).

namespace CB::feature::controller::mesh {

    bool On();
    void SetOn(bool on);

    /// @brief The edges as last read and asked about, for the spots on them (CharSpots.h). The physics step's.
    std::span<const hky::locomotion::MeshLips::Spot> Lips();

    /// @brief One step: reads the triangles round her again when she has moved or a while has passed, asks about a few of their edges, and
    ///        shows them, with how far `ring` (the ring's edges) and they agree. Runs for the spots too, and then shows nothing of its own.
    void Look(const Hull& hull, std::span<const std::span<const hky::locomotion::EdgePoint>> ring);

}  // namespace CB::feature::controller::mesh
