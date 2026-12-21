#include "PCH.h"

#include "CharStride.h"
#include "CharIntent.h"
#include "CharMovementModel.h"
#include "CharNodes.h"
#include "CharThrough.h"
#include "CharTravel.h"

#include <core/debug/DebugFlags.h>
#include <core/debug/Settings.h>
#include <hky/locomotion/Movement.h>
#include <hky/locomotion/Stride.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <optional>
#include <vector>

namespace CB::feature::controller::stride {

    namespace {
        namespace ph = hky::physics;
        namespace lc = hky::locomotion;

        constexpr float k = ph::kHavokToGame;

        std::atomic<bool>& OnFlag()
        {
            static std::atomic<bool> on{ core::debug::FlagOn("char_run_over") };
            return on;
        }
        double Now() { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); }

        /// @note The ground states' step's alone.
        struct State {
            ph::Vec3                  feet;
            float                     heading = 0.0f, stick = 0.0f, speed = 0.0f;
            bool                      pushing = false;
            float                     stepUp  = 0.0f;        ///< what her body walks up by itself (units)
            lc::Limb                  foot    = lc::Limb::None;
            ph::Vec3                  at;                    ///< the top she left for last
            double                    downAt  = -1.0e9;      ///< when she was to come down on it
            int                       run     = 0;           ///< tops touched on end
            std::optional<lc::Stride> next;
            bool                      asked   = false;       ///< `next` is this step's
        };
        State& S()
        {
            static State s;
            return s;
        }

        /// @brief She is on a top she touched a moment ago, or going over it.
        bool OnTop(const State& s)
        {
            constexpr double kSince = 0.6;
            constexpr float  kLevel = 14.0f;
            return Now() - s.downAt < kSince && std::fabs(s.feet.z - s.at.z) < kLevel;
        }

        const std::optional<lc::Stride>& Ask(State& s, bool on)
        {
            if (s.asked) return s.next;
            s.asked = true, s.next.reset();
            const auto known = nodes::Known();
            if (!known) return s.next;
            static std::vector<ph::Vec3> others;
            travel::Taken(move::kPlayerId, others);
            lc::StrideAsk ask;
            ask.feet = s.feet, ask.heading = s.heading, ask.stick = s.stick, ask.speed = s.speed, ask.on = on, ask.foot = on ? s.foot : lc::Limb::None, ask.launch = rail::Launch();
            ask.others = &others, ask.graph = &known->graph, ask.places = rail::Rules(), ask.through = through::On();
            s.next     = lc::FindStride(known->field, ask);
            return s.next;
        }
    }

    bool On() { return OnFlag().load(std::memory_order_relaxed); }
    void SetOn(bool on)
    {
        if (OnFlag().exchange(on, std::memory_order_relaxed) == on) return;
        core::debug::SetValue("Character", "bRunOver", on ? "true" : "false");
        LOG_INFO("config: running over things is {}", on ? "on" : "off");
    }

    void Going(const Hull& hull, float vx, float vy, bool pushing, float stick, float stepUp)
    {
        State& s = S();
        s.feet = { hull.cx * k, hull.cy * k, hull.feetZ * k }, s.speed = hull.valid ? std::hypot(vx, vy) : 0.0f, s.pushing = pushing, s.stepUp = stepUp, s.asked = false;
        if (s.speed > 1.0f) s.heading = std::atan2(vx, vy);
        s.stick = pushing ? stick : s.heading;
        if (s.run && Now() - s.downAt > 1.0) {
            if (s.run > 1) LOG_INFO("stride: ran over {} of them, {:.0f}/s after it", s.run, s.speed);
            s.run = 0, s.foot = lc::Limb::None;
        }
    }

    bool Passes()
    {
        const lc::StrideTunables t;
        State&                   s = S();
        if (!On() || !s.pushing || s.speed < t.slowest || std::fabs(lc::HeadingDelta(s.heading, s.stick)) > t.cone) return false;
        const auto known = nodes::Known();
        if (!known) return false;
        /// @note Where it goes on the way she goes it is a way along, and a rail. Where it ends she goes off, as long as that is nothing to her.
        const float drop = lc::DropPast(known->field, s.feet, s.stick);
        if (drop <= 0.0f) return false;
        return drop <= t.down || Ask(s, true).has_value();
    }

    Does Next(rail::Leap& leap, float& seconds)
    {
        State& s = S();
        if (!On() || !s.pushing) return Does::Nothing;
        const bool  on   = OnTop(s);
        const auto& next = Ask(s, on);
        if (!next) return Does::Nothing;
        if (next->by == lc::StrideBy::Through || next->by == lc::StrideBy::Over) return Does::Other;
        /// @note From the ground, a top no higher than her step is walked up by her body, never hopped (the user's, 2026-12-21: hops on to
        ///       ankle high tops, and stuck on them). From a top every next one is a stride: there is a gap between.
        if (!on && next->at.z - s.feet.z <= s.stepUp) return Does::Nothing;
        /// @note At any gait, the stick held at it a moment (CharIntent.h); before that the run up to it is not started either.
        const float to = std::atan2(next->at.x - s.feet.x, next->at.y - s.feet.y);
        if (!intent::Toward(to)) return Does::Nothing;
        constexpr float kStep = 1.0f / 60.0f;
        seconds = next->wait / s.speed;
        leap    = {};
        leap.what = next->by == lc::StrideBy::Place ? "stride on to a place" : "stride", leap.aimed = true, leap.x = next->at.x, leap.y = next->at.y, leap.z = next->at.z, leap.vz = next->vz, leap.airTime = next->airTime;
        const float d = std::hypot(next->at.x - s.feet.x, next->at.y - s.feet.y);
        if (seconds > kStep || d < 1.0f || !intent::Meant(to)) return Does::Nears;
        leap.vx = (next->at.x - s.feet.x) / d * next->speed, leap.vy = (next->at.y - s.feet.y) / d * next->speed;
        ++s.run;
        static int lines = 0;
        if (lines++ < 200)
            LOG_INFO("stride: {} at {:.0f}/s, {:.0f} off and {:+.0f} high, {:.0f}/s and {:.2f} s in the air, {} more seen, {} foot", s.run, s.speed, d, next->at.z - s.feet.z, next->speed,
                     next->airTime, next->then, lc::Name(next->foot));
        s.foot = next->foot, s.at = next->at, s.downAt = Now() + next->airTime;
        return Does::Leaves;
    }

}  // namespace CB::feature::controller::stride
