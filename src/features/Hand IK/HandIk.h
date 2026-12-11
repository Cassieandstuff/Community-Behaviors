#pragma once

#include <platform/ik/Math.h>

/// @file
/// @brief Hand IK's frame hand-off: CBHandIkModifier states, during the graph, where each hand of a character reaches;
///        the arm solve after foot IK (HandIkSolve.cpp) consumes it and fades each hand in and out.

class hkbCharacter;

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

    /// @brief settings.ini [HandIk] bEnable.
    bool HandIkOn();

}  // namespace CB::feature::handik
