/// @file
/// @brief cb-tests over the camera tracks' math (features/Camera/TrackSmoothing.h).

#include "TestSupport.h"

#include <features/Camera/TrackSmoothing.h>

#include <algorithm>
#include <cmath>
#include <optional>

namespace CB::config::tests {

void RunTrackSmoothingTests()
{
    namespace tr = CB::feature::camera::tracks;
    constexpr float       dt = 1.0f / 60.0f;
    const tr::SmoothParams p{ 0.15f, 3.0f };

    {
        tr::SmoothState s;
        Check(tr::StepSmooth(p, s, 0.3f, dt) == 0.3f, "the first value shows at once");
    }
    {
        tr::SmoothState s;
        tr::StepSmooth(p, s, std::nullopt, dt);
        float shown = 0.0f, biggest = 0.0f;
        bool  rising = true;
        for (int i = 0; i < 30; ++i) {
            const float v = tr::StepSmooth(p, s, 0.3f, dt);
            rising        = rising && v >= shown && v <= 0.3f + 1e-5f;
            biggest       = (std::max)(biggest, v - shown);
            shown         = v;
        }
        Check(rising, "a jump eases to its value without overshoot");
        Check(biggest < 0.12f, "no frame shows most of a jump");
        Check(std::fabs(shown - 0.3f) < 1e-3f, "a jump arrives");
    }
    {
        tr::SmoothState s;
        bool            exact = true;
        for (int i = 0; i < 60; ++i) {
            const float v = std::sin(static_cast<float>(i) * dt * 3.0f) * 0.5f;
            exact         = exact && tr::StepSmooth(p, s, v, dt) == v;
        }
        Check(exact, "a moving curve passes as it is");
    }
    {
        tr::SmoothState s;
        tr::StepSmooth(p, s, std::nullopt, dt);
        float off = 1.0f;
        for (int i = 0; i < 60; ++i) {
            const float v = 0.3f + static_cast<float>(i) * 0.002f;
            off           = tr::StepSmooth(p, s, v, dt) - v;
        }
        Check(std::fabs(off) < 1e-3f, "a curve that began with a jump is followed without lag once the jump has eased");
    }
    {
        tr::SmoothState s;
        tr::StepSmooth(p, s, 0.3f, dt);
        Check(tr::StepSmooth(p, s, std::nullopt, dt) > 0.15f, "a value cut off at once eases to zero");
    }
    {
        /// @note The engine's own fade-out, w(2-w), over 0.3 s, then unwritten.
        tr::SmoothState s;
        tr::StepSmooth(p, s, 0.3f, dt);
        float before = 0.3f, step = 0.0f, shown = 0.3f;
        for (int i = 1; i <= 48; ++i) {
            const float                w = 1.0f - static_cast<float>(i) * dt / 0.3f;
            const std::optional<float> v = w > 0.0f ? std::optional(0.3f * w * (2.0f - w)) : std::nullopt;
            shown  = tr::StepSmooth(p, s, v, dt);
            step   = (std::max)(step, std::fabs(shown - before));
            before = shown;
        }
        Check(step < 0.06f && std::fabs(shown) < 1e-3f, "the engine's fade-out ends at zero without a step");
    }
    {
        tr::SmoothState s;
        tr::StepSmooth({ 0.0f, 3.0f }, s, std::nullopt, dt);
        Check(tr::StepSmooth({ 0.0f, 3.0f }, s, 0.3f, dt) == 0.3f, "no settle time shows a jump at once");
    }

    Check(tr::BoomLength(182.0f, 0.0f, 155.0f, 600.0f) == 182.0f && tr::BoomLength(700.0f, 0.0f, 155.0f, 600.0f) == 700.0f &&
              tr::BoomLength(100.0f, 0.0f, 155.0f, 600.0f) == 100.0f,
          "no authored boom leaves the length alone, in and out of the zoom's range");
    Check(std::fabs(tr::BoomLength(200.0f, 0.25f, 155.0f, 600.0f) - 250.0f) < 1e-3f, "a boom fraction lengthens the boom");
    Check(tr::BoomLength(200.0f, -0.9f, 155.0f, 600.0f) == 155.0f && tr::BoomLength(500.0f, 1.0f, 155.0f, 600.0f) == 600.0f,
          "an authored boom stays in the zoom's range");
}

}  // namespace CB::config::tests
