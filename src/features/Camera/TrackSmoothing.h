#pragma once

#include <algorithm>
#include <cmath>
#include <optional>

/// @file
/// @brief The math of the camera tracks (game-free): a jump in an authored value eases, a moving curve passes as it is.

namespace CB::feature::camera::tracks {

    /// @brief How one authored value is smoothed.
    struct SmoothParams {
        float settle  = 0.15f;  ///< seconds a jump takes to ease out, roughly; 0 = jumps show at once
        float maxRate = 1.0f;   ///< units per second a curve may move before a frame's change counts as a jump
    };

    struct SmoothState {
        bool  init    = false;
        bool  written = false;
        float last    = 0.0f;  ///< the authored value last frame
        float offset  = 0.0f;  ///< shown minus authored
        float rate    = 0.0f;  ///< the offset's, per second
    };

    /// @brief The value to show for an authored `value` (nothing = unwritten = 0).
    /// @note  Inertialization: a jump moves into an offset that decays critically damped, so the shown value neither
    ///        jumps nor lags behind a curve once the offset is gone. The offset keeps its own rate, so a second jump
    ///        during the decay stays smooth.
    /// @note  Why jumps exist: Havok's blends show a track in full on the first frame a writer appears (they ease only
    ///        toward unwritten), and CB's dead blends do not carry float slots.
    /// @note  The first call after a reset shows the authored value.
    inline float StepSmooth(const SmoothParams& p, SmoothState& s, std::optional<float> value, float dt)
    {
        const float now = value.value_or(0.0f);
        if (!s.init) {
            s = { true, value.has_value(), now, 0.0f, 0.0f };
            return now;
        }
        /// @note A short frame is judged as a 60 Hz one: the graph may have run between two close camera frames.
        const float moved = now - s.last;
        if (value.has_value() != s.written || std::fabs(moved) > p.maxRate * (std::max)(dt, 1.0f / 60.0f)) s.offset -= moved;
        s.written = value.has_value();
        s.last    = now;
        if (p.settle <= 0.0f) {
            s.offset = s.rate = 0.0f;
        } else if (dt > 0.0f) {
            /// @note Four time constants: about 9% of the offset is left at `settle`, when a critically damped decay looks done.
            const float omega = 4.0f / p.settle;
            const float grow  = s.rate + omega * s.offset;
            const float decay = std::exp(-omega * dt);
            s.offset          = (s.offset + grow * dt) * decay;
            s.rate            = (s.rate - omega * grow * dt) * decay;
        }
        return now + s.offset;
    }

    /// @brief The boom's length with an authored fraction laid on it: -0.3 = 30% closer, 0 = `length` itself.
    /// @param minimum,maximum the zoom's range; a length already outside it is never pushed further out.
    inline float BoomLength(float length, float fraction, float minimum, float maximum)
    {
        return std::clamp(length * (1.0f + (std::max)(fraction, -1.0f)), (std::min)(minimum, length), (std::max)(maximum, length));
    }

}  // namespace CB::feature::camera::tracks
