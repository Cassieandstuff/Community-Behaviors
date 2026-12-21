#include "PCH.h"

#include "CharLaunch.h"

#include "CharAffordance.h"

#include <core/debug/Settings.h>

#include <algorithm>
#include <atomic>
#include <cmath>

namespace CB::feature::controller::launch {

    namespace {
        namespace ph = hky::physics;
        namespace lc = hky::locomotion;

        /// @brief Seconds of the run the probe reaches ahead.
        constexpr float kReachSeconds = 1.0f;
        /// @brief The steepest ground a launch leaves from: its normal's z (about 20 deg).
        constexpr float kMaxSlope = 0.94f;
    }

    namespace {
        std::atomic<bool>& OnFlag()
        {
            static std::atomic<bool> on{ core::debug::FlagOn("char_solved_launch") };
            return on;
        }
    }

    bool On() { return OnFlag().load(std::memory_order_relaxed); }

    void SetOn(bool on)
    {
        if (OnFlag().exchange(on, std::memory_order_relaxed) == on) return;
        core::debug::SetValue("Character", "bSolvedLaunch", on ? "true" : "false");
        LOG_INFO("config: solved launches are {}", on ? "on" : "off");
    }

    lc::LaunchTunables Tunables(const ::bhkCharacterController& ctrl, const Hull& hull, float jumpSpeed, float pressWindow)
    {
        constexpr float    k = ph::kHavokToGame;
        lc::LaunchTunables t;
        float              g = lc::kGravity;
        if (hull.world) {
            const ::hkVector4& w = hull.world->GetGravity();
            g                    = std::sqrt(w(0) * w(0) + w(1) * w(1) + w(2) * w(2)) * ctrl.m_gravity * k;
        }
        static const float falling   = IniFloat("fInAirFallingCharGravityMult:HAVOK", 1.35f);
        static const float clearance = (std::max)(0.0f, SettingFloat("fLaunchClearance", t.clearance));
        static const float autoSpeed = (std::max)(0.0f, SettingFloat("fLaunchAutoSpeed", t.autoSpeed));
        t.riseGravity = g;
        t.fallGravity = g * falling;
        t.maxSpeed    = jumpSpeed * k;
        t.radius      = hull.radius * k;
        t.clearance   = clearance;
        t.autoSpeed   = autoSpeed;
        t.pressWindow = pressWindow;
        return t;
    }

    Ahead Probe(const Hull& hull, const FloorVerdict& ground, float vx, float vy)
    {
        Ahead a;
        if (!hull.valid || !hull.world || !hull.collidable) return a;
        constexpr float k     = ph::kHavokToGame;
        const float     speed = std::hypot(vx, vy) * k;
        if (speed <= 1.0f) return a;
        const float               feetZ = hull.feetZ * k;
        const lc::TraversalResult r     = affordance::Check(hull, hull.cx * k, hull.cy * k, feetZ, std::atan2(vx, vy), speed, speed * kReachSeconds, false);
        if (!r.found) return a;
        affordance::Note(hull, r, feetZ);
        a.seen     = true;
        a.height   = r.obstacleHeight;
        a.depth    = r.hasBackLedge ? r.obstacleDepth : 0.0f;
        a.distance = r.distanceToLedge;
        a.body     = r.obstacleBody;
        a.hasBack  = r.hasBackLedge;
        a.front[0] = r.frontLedge.x, a.front[1] = r.frontLedge.y, a.front[2] = r.frontLedge.z;
        a.back[0] = r.backLedge.x, a.back[1] = r.backLedge.y, a.back[2] = r.backLedge.z;
        a.normal[0] = r.frontNormal.x, a.normal[1] = r.frontNormal.y, a.normal[2] = r.frontNormal.z;
        const float h = std::hypot(vx, vy);
        a.aboveSlope  = r.obstacleHeight - SlopeRise(ground, vx / h, vy / h) * r.distanceToLedge;
        if (ground.groundNz < kMaxSlope) {
            a.refused = "on a slope";
            return a;
        }
        if (a.aboveSlope < lc::TraversalTunables{}.minHeight) {
            a.refused = "the slope's own rise";
            return a;
        }
        lc::LaunchObstacle o;
        o.distance   = r.distanceToLedge;
        o.height     = r.obstacleHeight;
        o.overTop    = r.hasBackLedge;
        o.depth      = r.hasBackLedge ? r.obstacleDepth : 0.0f;
        /// @note No floor found behind (a drop deeper than the floor sweep): counted as level, which only shortens the
        ///       landing the plan reports.
        o.landHeight = !o.overTop ? o.height : r.hasBackFloor ? r.backFloorZ - feetZ : 0.0f;
        o.square     = std::clamp(-(vx * r.frontNormal.x + vy * r.frontNormal.y) / h, 0.2f, 1.0f);
        a.obstacle   = o;
        return a;
    }

}  // namespace CB::feature::controller::launch
