#pragma once

#include <algorithm>

/// @file
/// @brief What a face track's value means, and what is left of it once no clip writes it (game-free).

namespace CB::feature::face {

    /// @brief A value stands this long after its last write: a distant actor's graph does not run every frame.
    inline constexpr float kHoldSeconds = 0.25f;
    /// @brief Then it eases out over this long.
    inline constexpr float kEaseSeconds = 0.2f;

    /// @brief How much of a value is left `age` seconds after a clip last wrote it: 1, then down to 0.
    inline float Left(float age) { return std::clamp((kHoldSeconds + kEaseSeconds - age) / kEaseSeconds, 0.0f, 1.0f); }

    /// @brief A shape's weight from a track's value, 0 to 1.
    inline float Weight(float value, float age) { return std::clamp(value, 0.0f, 1.0f) * Left(age); }

    /// @brief The share of the game's own face from the track's value: back to all of it once unwritten.
    inline float GameShare(float value, float age) { return 1.0f - (1.0f - std::clamp(value, 0.0f, 1.0f)) * Left(age); }

}  // namespace CB::feature::face
