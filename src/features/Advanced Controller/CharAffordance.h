#pragma once

#include "CharDebugHud.h"
#include "CharGround.h"

#include <hky/locomotion/Affordance.h>

/// @file
/// @brief The player's affordance ring (traversal plan stage 3, locomotion::AffordanceRing): what the world offers near
///        the predicted path, fed by one traversal check per physics step along the path's legs in turn (from the
///        predictor) and by every check the launch probe runs. The HUD paints it orange (bDebugAffordances).
/// @note  Game units in the records, Havok units at the hull and the path. The physics thread writes, the render thread
///        reads a copy: every call locks.
/// @note  The player's hand hold goes to the graph every frame (the movement frame hook), for hand IK
///        (CBHandIkModifier's world-space target): TR_HandHold (VECTOR3, world, game units: locomotion::HoldPoint on the
///        record in reach), TR_HandHoldNormal (VECTOR3, horizontal, out of the face), TR_HandHoldDistance (REAL, the
///        feet to the edge) and TR_HasHandHold (BOOL). With none, only TR_HasHandHold changes: the last hold stays for a
///        fade out.

namespace CB::feature::controller::affordance {

    /// @brief Whether the ring runs: its own switch ([Character] bAffordances at launch, then SetOn), or solved launches
    ///        (their probe notes here).
    bool On();
    /// @brief The ring's own switch, without solved launches'.
    bool OwnOn();
    /// @brief Switch the ring's own switch from the next step and write [Character] bAffordances; the ring empties when
    ///        nothing runs it any more.
    void SetOn(bool on);

    /// @brief Whether the HUD paints the ring: [Character] bDebugAffordances (char_debug_affordances) at launch, then
    ///        SetPaint; with bDebugHud.
    bool PaintOn();
    /// @brief Switch the paint from the next frame and write [Character] bDebugAffordances.
    void SetPaint(bool on);

    /// @brief The traversal check from feet (x, y, z; game units) along `heading` at `speed` (game units/s), swept
    ///        `reach` ahead, with `hull`'s live shape and filter.
    hky::locomotion::TraversalResult Check(const Hull& hull, float x, float y, float z, float heading, float speed, float reach, bool measureEdge);

    /// @brief One step of the survey, from the predictor: one check along the next leg of the predicted path (`path`,
    ///        `count` points `legSeconds` apart, Havok world, starting from the feet), the edge followed; then the ring's
    ///        expiry around the feet, and the HUD's paint.
    /// @note A leg too short to survey (standing) checks the reach fan instead: one direction a step round `facing`
    ///       (a Skyrim heading), out to kReach, the facing itself every other step.
    void Survey(const Hull& hull, const hud::Point* path, int count, float legSeconds, float facing);

    /// @brief How far from the feet (game units) a record counts as in reach: the hull's radius and a step.
    inline constexpr float kReach = 80.0f;

    /// @brief The ring's nearest record within kReach of `hull`'s feet, in front of it and faced within 45 deg along
    ///        `facing`: copied to `out`, with the distance to its edge.
    bool InReach(const Hull& hull, float facing, hky::locomotion::Affordance& out, float& distance);

    /// @brief A check another caller ran that found something, seen from a floor at `floorZ` (game units).
    void Note(const hky::locomotion::TraversalResult& r, float floorZ);

}  // namespace CB::feature::controller::affordance
