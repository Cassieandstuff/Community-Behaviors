/// @file
/// @brief CBFadeModifier's arithmetic (common/nodes/FadeCurve.h), the half that needs no Havok. The node itself runs in Behavior
///        Kit's bk-live-fade, from the same source file.

#include "TestSupport.h"

#include <nodes/FadeCurve.h>

#include <cmath>
#include <limits>
#include <string>

namespace CB::config::tests {

    namespace {

        using CB::nodes::FadeStep;
        using CB::nodes::kFadeMost;

        bool Near(float a, float b) { return std::fabs(a - b) < 1.0e-4f; }

    }  // namespace

    void RunFadeTests()
    {
        constexpr float kStep = 1.0f / 64.0f;   ///< a sum of these is exact
        float           along = 0.0f, shown = 0.0f, last = 0.0f;

        /// @note 0.25 s in, 0.125 s out: 16 and 8 steps.
        for (int i = 1; i <= 16; ++i) {
            shown = FadeStep(along, true, 0.25f, 0.125f, 1.0f, kStep);
            Check(shown > last, "fade: it only grows while it comes in (step " + std::to_string(i) + ")");
            if (i == 4) Check(Near(shown, kFadeMost * 0.15625f), "fade: a quarter of the way in time shows 0.15625, eased");
            if (i == 8) Check(Near(shown, kFadeMost * 0.5f), "fade: half way in time shows half");
            last = shown;
        }
        Check(along == 1.0f && shown == kFadeMost, "fade: all the way in after riseTime, and never quite 1");
        Check(FadeStep(along, true, 0.25f, 0.125f, 1.0f, kStep) == kFadeMost, "fade: it stays there");

        for (int i = 1; i <= 8; ++i) shown = FadeStep(along, false, 0.25f, 0.125f, 1.0f, kStep);
        Check(along == 0.0f && shown == 0.0f, "fade: out after fallTime");

        for (int i = 0; i < 8; ++i) FadeStep(along, true, 0.25f, 0.125f, 1.0f, kStep);
        const float half = along;
        FadeStep(along, false, 0.25f, 0.125f, 1.0f, kStep);
        Check(half == 0.5f && along == 0.375f, "fade: turned round half way, it goes back from where it was");

        along = 0.0f;
        Check(FadeStep(along, true, 0.0f, 0.0f, 0.4f, kStep) == 0.4f, "fade: no riseTime is at once, up to most");
        Check(FadeStep(along, false, 0.0f, 0.0f, 0.4f, kStep) == 0.0f, "fade: no fallTime is at once");
        const float nan = std::numeric_limits<float>::quiet_NaN();
        Check(FadeStep(along, true, nan, 0.1f, 1.0f, kStep) == kFadeMost, "fade: a riseTime that is no number is at once");
        Check(FadeStep(along, true, 0.1f, 0.1f, nan, kStep) == 0.0f, "fade: a most that is no number shows nothing");
        Check(FadeStep(along, true, 0.1f, 0.1f, -2.0f, kStep) == 0.0f, "fade: a most below 0 shows nothing");
        Check(FadeStep(along, true, 0.1f, 0.1f, 5.0f, kStep) == kFadeMost, "fade: a most above 1 is the most there is");
    }

}  // namespace CB::config::tests
