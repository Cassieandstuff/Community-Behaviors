#include "PCH.h"

#include "CharStick.h"
#include "CharItemReach.h"
#include "CharMovementModel.h"

#include <algorithm>
#include <cmath>
#include <mutex>

namespace CB::feature::controller::stick {

    namespace {
        struct State {
            std::mutex lock;
            bool       pushing = false;
            float      heading = 0.0f, x = 0.0f, y = 0.0f;
        };
        State& S()
        {
            static State s;
            return s;
        }
    }

    void Note(const hky::locomotion::Input& in, float deflection)
    {
        const bool       hers = in.haveStick && !itemreach::Leads();
        State&           s    = S();
        std::scoped_lock lock(s.lock);
        s.pushing = hers && !in.turnInPlace;
        if (s.pushing) s.heading = std::atan2(in.stickX, in.stickY);
        const float length = deflection >= 0.0f ? (std::min)(deflection, 1.0f) : (std::min)(std::hypot(in.stickX, in.stickY), 1.0f);
        s.x = s.pushing ? std::sin(s.heading) * length : 0.0f, s.y = s.pushing ? std::cos(s.heading) * length : 0.0f;
    }

    bool Held(float& heading)
    {
        State&           s = S();
        std::scoped_lock lock(s.lock);
        heading = s.heading;
        return s.pushing;
    }

    bool Axes(float& x, float& y)
    {
        State&           s = S();
        std::scoped_lock lock(s.lock);
        x = s.x, y = s.y;
        return s.pushing;
    }

}  // namespace CB::feature::controller::stick
