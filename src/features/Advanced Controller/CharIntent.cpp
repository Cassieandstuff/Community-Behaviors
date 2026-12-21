#include "PCH.h"

#include "CharIntent.h"

#include <hky/locomotion/Footing.h>

#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <mutex>

namespace CB::feature::controller::intent {

    namespace {
        namespace lc = hky::locomotion;

        /// @brief Readings older than this (seconds) are no longer about now: the ground steps stopped (in the air, on a hold).
        constexpr double kFresh = 0.1;
        /// @brief Readings kept: more than kHold at the fastest physics step the game runs (some 240 Hz).
        constexpr std::size_t kKept = 96;

        struct Sample {
            double t       = 0.0;
            bool   pushing = false;
            float  stick = 0.0f, moving = 0.0f, speed = 0.0f;
        };
        struct State {
            std::mutex                  lock;
            std::array<Sample, kKept>   ring{};
            std::size_t                 head = 0, size = 0;   ///< `head` is where the next Note writes
        };
        State& S()
        {
            static State s;
            return s;
        }
        double Now() { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); }

        bool At(const Sample& o, float heading)
        {
            if (!o.pushing || std::fabs(lc::HeadingDelta(o.stick, heading)) > kCone) return false;
            return o.speed < kSlowest || std::fabs(lc::HeadingDelta(o.moving, heading)) <= kMoving;
        }
    }

    void Note(bool pushing, float stick, float vx, float vy)
    {
        State&           s = S();
        std::scoped_lock lock(s.lock);
        const float      speed = std::hypot(vx, vy);
        s.ring[s.head] = { Now(), pushing, stick, speed > 1.0f ? std::atan2(vx, vy) : stick, speed };
        s.head         = (s.head + 1) % kKept;
        if (s.size < kKept) ++s.size;
    }

    float HeldAt(float heading)
    {
        State&           s = S();
        std::scoped_lock lock(s.lock);
        if (s.size == 0) return 0.0f;
        const auto   back   = [&](std::size_t i) -> const Sample& { return s.ring[(s.head + kKept - 1 - i) % kKept]; };
        const Sample latest = back(0);
        if (Now() - latest.t > kFresh || !At(latest, heading)) return 0.0f;
        double since = latest.t;
        for (std::size_t i = 1; i < s.size; ++i) {
            const Sample& o = back(i);
            /// @note A gap in the readings is a break in the hold.
            if (since - o.t > kFresh || !At(o, heading)) break;
            since = o.t;
        }
        return static_cast<float>(latest.t - since);
    }

    bool Toward(float heading)
    {
        State&           s = S();
        std::scoped_lock lock(s.lock);
        if (s.size == 0) return false;
        const Sample& latest = s.ring[(s.head + kKept - 1) % kKept];
        return Now() - latest.t <= kFresh && latest.pushing && std::fabs(lc::HeadingDelta(latest.stick, heading)) <= kCone;
    }

}  // namespace CB::feature::controller::intent
