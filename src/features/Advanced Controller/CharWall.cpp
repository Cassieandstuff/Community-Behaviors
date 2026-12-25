#include "PCH.h"

#include "CharWall.h"
#include "CharIntent.h"
#include "CharLaunch.h"
#include "CharRail.h"
#include "CharSweep.h"

#include <platform/physics/GameWorld.h>

#include <hky/locomotion/Path.h>
#include <hky/locomotion/Places.h>
#include <hky/locomotion/Rail.h>

#include <Physics/Collide/Agent/Collidable/hkpCollidable.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <mutex>

namespace CB::feature::controller::wall {

    namespace {
        namespace ph = hky::physics;
        namespace lc = hky::locomotion;

        platform::physics::QueryTag kWallTag{ "char.wall" };

        constexpr float  k        = ph::kHavokToGame;
        /// @brief How far ahead of her hull it looks (units): more than a run needs to stop in (370 at kBraking: 49).
        constexpr float  kAhead   = 90.0f;
        constexpr float  kBraking = 1400.0f;
        /// @brief She is at it within this; and it is head on within about 30 deg, kept to 40 once she stands there, so the stick's wobble
        ///        does not set her off along it.
        constexpr float  kAt = 4.0f, kHeadOn = 0.87f, kStay = 0.77f;
        /// @brief Faces flatter than this (72 deg) are slopes, the ground's business.
        constexpr float  kFace  = 0.3f;
        constexpr double kFresh = 0.15;

        struct State {
            std::mutex lock;
            bool       ahead = false;
            float      left  = 0.0f;         ///< her hull to the face, along the stick (units)
            float      nx = 0.0f, ny = 0.0f; ///< out of the face
            double     at = -1.0e9;
            bool       standing = false;     ///< she stands against it (Steer)
        };
        State& S()
        {
            static State s;
            return s;
        }
        double Now() { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
    }

    void Look(const Hull& hull)
    {
        State& s       = S();
        bool   pushing = false;
        float  stick   = 0.0f;
        rail::Stick(pushing, stick);
        /// @note On a beam its own ends say where she stops.
        const bool look = pushing && hull.valid && hull.world && hull.collidable && !rail::Riding();
        bool       ahead = false;
        float      left = 0.0f, nx = 0.0f, ny = 0.0f;
        if (look) {
            const float x = std::sin(stick), y = std::cos(stick);
            const auto  sweep = [&](float up) {
                ::hkVector4 from = hull.collidable->getTransform().getTranslation(), to;
                from(2) += up / k;
                to.set(from(0) + x * kAhead / k, from(1) + y * kAhead / k, from(2), 0.0f);
                return SweepFrom(kWallTag, hull.world, hull.collidable, from, to, 0.0f, kFace, SceneryFilter(*hull.collidable).ignoreLayers);
            };
            SweepHit hit = sweep(0.0f);
            /// @note What is no higher than a fence is vaulted, stepped over or leapt once the stick has been held at it, at any gait (the
            ///       user's, 2026-12-21; once only at a sprint): then only what is still there above that stops her. Without solved launches
            ///       nothing vaults, and it all stops her.
            if (hit.hit && launch::On() && intent::Meant(stick)) hit = sweep(lc::HeightClasses{}.fence - hull.lift * k);
            if (hit.hit) {
                const ::hkVector4& n = hit.contact.getSeparatingNormal();
                const float        l = std::hypot(n(0), n(1));
                if (l > 1.0e-3f) nx = n(0) / l, ny = n(1) / l, ahead = true, left = hit.fraction * kAhead;
            }
        }
        std::scoped_lock lock(s.lock);
        ahead      = ahead && -(std::sin(stick) * nx + std::cos(stick) * ny) >= (s.standing ? kStay : kHeadOn);
        s.ahead    = ahead, s.left = left, s.nx = nx, s.ny = ny, s.at = Now();
        s.standing = s.standing && ahead;
    }

    void Steer(move::Input& in, move::Caps& caps)
    {
        State&           s = S();
        std::scoped_lock lock(s.lock);
        if (!in.haveStick || in.turnInPlace || in.airborne || !s.ahead || Now() - s.at > kFresh) {
            s.standing = false;
            return;
        }
        if (s.left > kAt) {
            s.standing   = false;
            caps.forward = (std::min)(caps.forward, (std::max)(30.0f, lc::RailSpeedCap(s.left - 0.5f * kAt, kBraking)));
            return;
        }
        s.standing     = true;
        in.turnInPlace = true;
        in.stickX = -s.nx, in.stickY = -s.ny;
        in.carve = false, in.stickRate = 0.0f, in.snap = false;
    }

}  // namespace CB::feature::controller::wall
