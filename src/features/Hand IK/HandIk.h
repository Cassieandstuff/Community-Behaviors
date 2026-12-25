#pragma once

#include <hky/locomotion/Arms.h>
#include <platform/ik/Math.h>

#include <array>

/// @file
/// @brief Hand IK's frame hand-off: CBHandIkModifier states, during the graph, where each hand of a character reaches;
///        the arm solve after foot IK (HandIkSolve.cpp) consumes it and fades each hand in and out.

class hkbCharacter;
class hkbGeneratorOutput;

namespace CB::feature::handik {

    /// @brief One hand's reach, as a modifier stated it this frame.
    struct HandRequest {
        platform::ik::Vec3 targetWS;             ///< world space, game units
        float              onFraction = 1.0f;    ///< 0..1, before the fade
        float              fadeInDuration  = 0.0f;
        float              fadeOutDuration = 0.0f;
    };

    /// @brief The most hands a character's hand IK data may name (Havok's own limit, the four control tracks).
    inline constexpr int kMaxHands = 4;

    /// @brief States `request` for hand `handIndex` of `character` this frame; `timestep` is the graph's.
    /// @note  A hand no modifier states in a frame fades out from where it last reached, over the last fade-out duration
    ///        it was given.
    void Submit(const ::hkbCharacter* character, int handIndex, const HandRequest& request, float timestep);

    /// @brief The solve inside the graph, for a character the post-graph pass (doFootIk) has not run for in the last
    ///        kFootIkStale: fades and solves `character`'s stated hands on `output` now, in the modifier's modify.
    /// @note  Why: vanilla runs doFootIk only while the animation update asks for foot IK (BSAnimationUpdateData +0x2E,
    ///        copied to the graph's +0x249 in BShkbAnimationGraph_Update; AE 1.6.1170), so a moving player got no arm
    ///        solve at all. In the graph the pose is the one the engine copies out after it; foot IK, when it does run,
    ///        solves after it as before.
    void SolveInGraph(const ::hkbCharacter* character, ::hkbGeneratorOutput& output);

    /// @brief How an arm goes round her (hky locomotion Arms.h), live from the Debug page for the session.
    struct ArmTuning {
        bool  on   = true;
        float body = 1.0f;   ///< her body's size, against her own ragdoll's: more for heavy armour
        /// @brief The least bend an elbow keeps while its hand holds something, radians from straight (the user: climbers keep a little
        ///        bend, and it reads as effort). 12 degrees: plainly bent on a ledge or a dragon, and the hand comes up at most some 1.5
        ///        units short of a hold at full stretch, within the palm's own thickness.
        float leastBend = 0.2094395f;
        hky::locomotion::ArmTunables arm;
    };
    ArmTuning Arms();
    void      SetArms(const ArmTuning& t);

    /// @brief What the last arms driven came to, left then right: the elbow's swing, the collarbone's turn (degrees), and how far the arm's
    ///        bone is inside her body (game units; below 0 it is out).
    struct ArmReport {
        std::array<float, 2> swing{}, collar{}, depth{ -99.0f, -99.0f }, before{ -99.0f, -99.0f };
    };
    ArmReport LastArms();

}  // namespace CB::feature::handik
