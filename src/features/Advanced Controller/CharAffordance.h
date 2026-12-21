#pragma once

#include "CharDebugHud.h"
#include "CharGround.h"

#include <hky/locomotion/Affordance.h>
#include <hky/locomotion/Hands.h>

#include <vector>

/// @file
/// @brief The player's affordance ring (traversal plan stage 3, locomotion::AffordanceRing): what the world offers near
///        the predicted path, fed by one traversal check per physics step along the path's legs in turn (from the
///        predictor) and by every check the launch probe runs. The HUD paints it orange (bDebugAffordances).
/// @note  Game units in the records, Havok units at the hull and the path. The physics thread writes, the render thread
///        reads a copy: every call locks.
/// @note  Her hands take their holds on tops from here (CharHands.h).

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
    /// @note Every other step, and every step while standing, it checks the reach fan instead: one direction round `facing`
    ///       (a Skyrim heading), out to kSurveyReach, the facing itself every other time. So a run still sees the fence beside it.
    /// @note Then the nearest edge not yet known to end is followed a few points on (AffordanceRing::Grow).
    void Survey(const Hull& hull, const hud::Point* path, int count, float legSeconds, float facing);

    /// @brief How far from the feet (game units) a record counts as in reach: the hull's radius and a step.
    inline constexpr float kReach = 80.0f;
    /// @brief How far the reach fan looks for an edge (game units). Once one is found it is followed far beyond this.
    inline constexpr float kSurveyReach = 160.0f;

    /// @brief The ring's nearest record within `reach` (game units) of `hull`'s feet, in front of it and faced within 45
    ///        deg along `facing`: copied to `out`, with the distance to its edge. kReach is what a hand or a route takes;
    ///        the HUD looks further, to show what lies past it.
    bool InReach(const Hull& hull, float facing, float reach, hky::locomotion::Affordance& out, float& distance, hky::locomotion::EdgeSpot& spot);

    /// @brief What the player asks for this step, for Query.
    struct Wish {
        bool  pushing = false;          ///< the stick is held
        float stick   = 0.0f;           ///< its heading in the world
        float vx = 0.0f, vy = 0.0f;     ///< her velocity, game units/s
    };
    /// @brief One step of the place query (traversal plan 2d: locomotion::ReadFooting, FindPlace), after Survey. Reads the
    ///        shape underfoot, keeps the path she stands on, looks out level for other tops toward the stick, and shows the
    ///        place her input picks and the move there on the HUD (bDebugAffordances). Parkour takes its answer on Jump, or once
    ///        the stick has been held at it (CharRail.h, CharIntent.h); without it nothing follows.
    /// @note  Two steps a round: the shape and the query on one, the look out on the other.
    void Query(const Hull& hull, const Wish& wish, float facing);

    /// @brief The tops near `body`'s hands, added to `out` (locomotion::HoldsOf).
    void HandHolds(const hky::locomotion::HandBody& body, float inset, const hky::locomotion::HandTunables& t, std::vector<hky::locomotion::HandHold>& out);

    /// @brief One step of the mesh edge and spot test views (CharMeshEdges.h, CharSpots.h). Nothing while both are off.
    void LookAtMesh(const Hull& hull);

    /// @brief How the HUD colours an edge `distance` from the feet: 1 well within reach of her hands, 0 past it.
    float HoldWeight(float distance);

    /// @brief A check another caller ran that found something, seen from a floor at `floorZ` (game units).
    void Note(const Hull& hull, const hky::locomotion::TraversalResult& found, float floorZ);

}  // namespace CB::feature::controller::affordance
