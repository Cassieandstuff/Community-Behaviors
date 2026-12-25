#pragma once

#include <algorithm>
#include <cmath>

/// @file
/// @brief How much a fading layer shows: CBFadeModifier's arithmetic, free of Havok so that a test needs none.

namespace CB::nodes {

    /// @brief Most there is of a layer. @note At 1 a parametric blender lets go of its other child: the bones the mask leaves out would have no pose.
    inline constexpr float kFadeMost = 0.995f;

    /// @brief One update of a fade.
    /// @param along how far in, 0..1, before it is eased; moved on by this update
    /// @param in    whether it comes in (else it goes out)
    /// @param rise  seconds from out to in; 0, or no number: at once
    /// @param fall  seconds from in to out, likewise
    /// @param most  what it shows when all the way in; no number: nothing
    /// @return what it shows now
    inline float FadeStep(float& along, bool in, float rise, float fall, float most, float timestep)
    {
        const float time = in ? rise : fall;
        const float by   = std::isfinite(time) && time > 0.0f ? timestep / time : 1.0f;
        along            = std::clamp(along + (in ? by : -by), 0.0f, 1.0f);
        const float top  = std::isfinite(most) ? std::clamp(most, 0.0f, kFadeMost) : 0.0f;
        return top * along * along * (3.0f - 2.0f * along);
    }

}  // namespace CB::nodes
