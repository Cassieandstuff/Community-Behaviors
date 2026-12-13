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
///        feet to the edge) and TR_HasHandHold (BOOL). Each hand's own: TR_HandHoldL / TR_HandHoldR (VECTOR3, kHandSpread
///        either way along the edge's path, so a bend or a slope sets each its own; the right hand is the right as the face is faced) and
///        TR_HandIkTargetL / R (VECTOR3: the hands' holds as the solve takes them, in HandTuning::space; by default world
///        game units, which the solve maps through the output's world-from-model. The controls set w themselves).
///        TR_HandIkRest / TR_HandIkReach (REAL, HandTuning's). AL's TR_GestureWeights expression turns them into the reach
///        weight (TR_HandHoldWeight and TR_GestureWeight: 1 within rest of the edge, 0 at reach). With no hold only
///        TR_HasHandHold changes: the last holds stay for a fade out.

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
        bool  sprint  = false;          ///< the sprint state
    };
    /// @brief One step of the place query (traversal plan 2d: locomotion::ReadFooting, FindPlace), after Survey. Reads the
    ///        shape underfoot, keeps the path she stands on, looks out level for other tops toward the stick, and shows the
    ///        place her input picks and the move there on the HUD (bDebugAffordances). Parkour takes its answer on Jump, or at a
    ///        sprint (CharRail.h); without it nothing follows.
    /// @note  Two steps a round: the shape and the query on one, the look out on the other.
    void Query(const Hull& hull, const Wish& wish, float facing);

    /// @brief TR_HandHoldWeight for a hold `distance` from the feet: 1 within HandTuning::rest, 0 at HandTuning::reach.
    float HoldWeight(float distance);

    /// @brief Hand IK's knobs, tuned live from the Debug page and written to AL's TR_HandIk* variables every frame (the
    ///        controls modifier's and the solve's bindings). Defaults are AL's declared values.
    /// @note  Left-hand vectors; the right hand's mirror x when `mirror*` is set (the rig is mirrored across x).
    struct HandTuning {
        float palm[3]   = { -0.16f, -0.04f, 3.8f };   ///< handOffsetLS: the palm in the hand bone's frame
        bool  mirrorPalm = true;
        float back[3]   = { 0.0f, 1.0f, 0.0f };       ///< backHandNormalLS, normalized when written
        bool  mirrorBack = false;
        float normal[3] = { 0.0f, 0.0f, 1.0f };       ///< targetNormal (world): where the back of the hand faces
        float normalOn  = 0.0f;                       ///< normalOnFraction
        float elbowMin  = 30.0f, elbowMax = 180.0f;   ///< min/maxElbowAngleDegrees
        float elbow[3]  = { -1.0f, 0.0f, 0.0f };      ///< elbowAxisLS: the hinge in the forearm's frame, normalized when written
        bool  mirrorElbow = false;
        float spread    = 14.0f;   ///< game units either way along the edge from the hold to each hand's
        float inset     = 4.0f;    ///< game units the hold sits back over the top from the lip
        float rest      = 26.0f;   ///< within this of the edge the hands hold fully: about as far as the arms get to a
                                   ///< hip-high edge with the gesture's lean
        float reach     = 50.0f;   ///< from this the hands do not reach (at most kReach: the ring is searched that far)
        int   space     = 1;       ///< the solve's targets: 0 model (the 3D root's frame, game units), 1 world (game units,
                                   ///< as measured: the output's world-from-model is the character's), 2 world (Havok units)
    };
    HandTuning GetHandTuning();
    void       SetHandTuning(const HandTuning& t);

    /// @brief A check another caller ran that found something, seen from a floor at `floorZ` (game units).
    void Note(const hky::locomotion::TraversalResult& r, float floorZ);

}  // namespace CB::feature::controller::affordance
