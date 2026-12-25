#pragma once

#include <algorithm>
#include <cmath>

/// @file
/// @brief What a face track's value means (game-free).

namespace CB::feature::face {

    /// @brief A track's value, 0 to 1 as ARKit writes it, in the whole percent MFEE takes.
    inline int Percent(float value) { return static_cast<int>(std::lround(std::clamp(value, 0.0f, 1.0f) * 100.0f)); }

    /// @brief One of the game's own face values with `share` of it left.
    inline float Shared(float value, float share) { return value * std::clamp(share, 0.0f, 1.0f); }

}  // namespace CB::feature::face
