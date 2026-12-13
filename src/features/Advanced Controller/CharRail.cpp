#include "PCH.h"

#include "CharRail.h"

#include <core/debug/Settings.h>
#include <features/Camera/Camera.h>
#include <platform/physics/GameWorld.h>

#include <Physics/Collide/Agent/Collidable/hkpCollidable.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <mutex>
#include <optional>
#include <vector>

namespace CB::feature::controller::rail {

    namespace {
        namespace ph = hky::physics;
        namespace lc = hky::locomotion;

        platform::physics::QueryTag kRailTag{ "char.rail" };

        constexpr float  k        = ph::kHavokToGame;
        constexpr float  kPi      = 3.14159265f;
        /// @brief An answer or a footing older than this (seconds) is not about where she is now.
        constexpr double kFresh   = 0.12;
        /// @brief How hard she brakes toward an end (units/s^2): the model's braking without input.
        constexpr float  kBraking = 1400.0f;
        /// @brief She has left a rail once she is this far off its middle, or this far above or below it (units).
        constexpr float  kOff = 30.0f, kOffHeight = 40.0f;

        struct State {
            std::mutex              lock;
            std::optional<lc::Rail> rail;
            double                  since = 0.0, notBefore = 0.0;
            lc::RailSides           deep;             ///< which of its sides drop away, where she is
            int                     was   = 0;        ///< the way along it she last walked
            bool                    pushing = false;  ///< the stick as held (Steer)
            float                   stick   = 0.0f;
            double                  outSince = -1.0;  ///< since when the stick has asked to leave it sideways, -1 = it does not
            lc::Footing             under;
            double                  underAt = -1.0e9;
            lc::PlaceAnswer         answer;
            double                  answerAt = -1.0e9;
            lc::LaunchTunables      launch;
            std::optional<Flight>   flight;           ///< in the air toward a foothold, and what is there
            bool                    chained = false;  ///< she came down here with the stick still held: the next step needs no second asking
            /// @brief The last step on it, for the log: along, its length, how steep the ground read, and how far off its middle and above it she was.
            float                   s = 0.0f, length = 0.0f, degrees = 0.0f, off = 0.0f, above = 0.0f;
        };
        State& S()
        {
            static State s;
            return s;
        }
        /// @brief `State::rail`'s presence, for Riding without the lock.
        std::atomic<bool> g_riding{ false };
        std::atomic<bool> g_roomy{ false };
        /// @brief The speed the stick asks for, as the query last heard it (SetPace).
        std::atomic<float> g_pace{ 0.0f };

        double Now() { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); }

        std::atomic<bool>& OnFlag()
        {
            static std::atomic<bool> on{ core::debug::FlagOn("char_parkour") };
            return on;
        }

        ph::Vec3 Feet(const Hull& h) { return { h.cx * k, h.cy * k, h.feetZ * k }; }

        ph::QueryFilter FilterOf(const Hull& h) { return SceneryFilter(*h.collidable); }

        /// @pre The lock is held.
        void Drop(State& s, const char* why, float seconds)
        {
            if (!s.rail) return;
            LOG_INFO("parkour: off the {} ({}) after {:.1f} s - {:.0f} along its {:.0f} ({} to {}), on {:.0f} deg, {:.1f} off its middle, {:+.1f} above it",
                     s.rail->points.size() > 1 ? "beam" : "post", why, Now() - s.since, s.s, s.length, lc::Name(s.rail->from), lc::Name(s.rail->to), s.degrees, s.off, s.above);
            s.rail.reset();
            g_riding.store(false, std::memory_order_release);
            g_roomy.store(false, std::memory_order_relaxed);
            s.notBefore = Now() + seconds;
            s.was = 0, s.outSince = -1.0;
        }

        bool HasRoom(const lc::RailSpot& at) { return at.width > lc::RailTunables{}.thin; }

        /// @pre The lock is held, and she is on a rail.
        void ReadSides(State& s, const lc::RailTracer& tracer, const lc::RailSpot& at, float& right, float& left)
        {
            const float along = std::atan2(at.dirX, at.dirY);
            right = tracer.DropBeside(at, along + 0.5f * kPi), left = tracer.DropBeside(at, along - 0.5f * kPi);
            s.deep = { right > tracer.Tunables().stepOff, left > tracer.Tunables().stepOff };
            g_roomy.store(HasRoom(at), std::memory_order_relaxed);
        }

        /// @brief The time a launch at `vz` takes to come down through `rise`.
        float AirTime(float vz, float rise, const lc::LaunchTunables& l)
        {
            const float peak = vz * vz / (2.0f * l.riseGravity);
            return vz / l.riseGravity + std::sqrt(2.0f * (std::max)(0.0f, peak - rise) / l.fallGravity);
        }

        /// @brief The leap to `to` from where she stands, at `vz`.
        Leap To(const ph::Vec3& from, const ph::Vec3& to, float vz, const lc::LaunchTunables& l, const char* what)
        {
            Leap o;
            o.what = what, o.aimed = true, o.x = to.x, o.y = to.y, o.z = to.z, o.vz = vz;
            o.airTime = (std::max)(0.1f, AirTime(vz, to.z - from.z, l));
            o.vx = (to.x - from.x) / o.airTime, o.vy = (to.y - from.y) / o.airTime;
            return o;
        }

        /// @brief The next step as a launch from `from`: to the query's place by its arc, or off to nowhere.
        Leap StepOf(const lc::PlaceOption& o, float heading, const ph::Vec3& from, const lc::LaunchTunables& l)
        {
            if (o.move == lc::MoveKind::Leap) return To(from, o.place.at, o.vz, l, "step");
            Leap off;
            off.what = "jump off", off.vz = o.vz, off.airTime = o.airTime;
            off.vx = std::sin(heading) * o.speed, off.vy = std::cos(heading) * o.speed;
            return off;
        }

        /// @brief The next step, when there is one about where she is now.
        /// @pre The lock is held.
        const lc::PlaceOption* Next(const State& s)
        {
            return s.pushing && s.answer.step && Now() - s.answerAt <= kFresh ? &*s.answer.step : nullptr;
        }

        /// @brief Whether `o` leaves from an end of the rail, ahead of her, and not from where she stands.
        /// @pre The lock is held.
        bool FromEnd(const State& s, const lc::PlaceOption& o)
        {
            if (!s.rail || s.rail->points.size() < 2) return false;
            const auto at = [&](const ph::Vec3& p) { return std::hypot(p.x - o.from.x, p.y - o.from.y) < 6.0f; };
            return at(s.rail->points.front().at) || at(s.rail->points.back().at);
        }

        /// @brief The query's Leap or Off as a launch from `from`.
        Leap Away(const lc::PlaceAnswer& a, const ph::Vec3& from, const lc::LaunchTunables& l)
        {
            if (a.move == lc::MoveKind::Leap) return To(from, a.place.at, a.vz, l, "leap");
            Leap o;
            o.what = "jump off", o.vz = a.vz, o.airTime = a.airTime;
            o.vx = std::sin(a.heading) * a.speed, o.vy = std::cos(a.heading) * a.speed;
            return o;
        }
    }

    bool On()
    {
        static const bool states = core::debug::FlagOn("char_ground_states");
        return states && OnFlag().load(std::memory_order_relaxed);
    }

    void SetOn(bool on)
    {
        if (OnFlag().exchange(on, std::memory_order_relaxed) == on) return;
        core::debug::SetValue("Character", "bParkour", on ? "true" : "false");
        LOG_INFO("config: parkour is {}", on ? "on" : "off");
        if (!on) Leave("switched off");
    }

    bool Riding() { return g_riding.load(std::memory_order_acquire); }
    bool Roomy() { return Riding() && g_roomy.load(std::memory_order_relaxed); }

    bool Current(lc::Rail& out)
    {
        if (!Riding()) return false;
        State&           s = S();
        std::scoped_lock lock(s.lock);
        if (!s.rail) return false;
        out = *s.rail;
        return true;
    }

    void NoteFooting(const lc::Footing& under)
    {
        State&           s = S();
        std::scoped_lock lock(s.lock);
        s.under = under, s.underAt = Now();
    }

    bool Enter(const Hull& hull, float facing, bool landed)
    {
        if (!On() || Riding() || !hull.valid || !hull.world || !hull.collidable) return false;
        State&           s   = S();
        const double     now = Now();
        std::scoped_lock lock(s.lock);
        const ph::Vec3   feet = Feet(hull);
        if (landed && s.flight) {
            /// @note Down where she was going: what is there was traced on the way.
            const Flight to = std::move(*s.flight);
            s.flight.reset();
            if (!to.rail.points.empty() && std::hypot(to.to.x - feet.x, to.to.y - feet.y) < 24.0f && std::fabs(to.to.z - feet.z) < 24.0f) {
                s.rail    = to.rail;
                s.since   = now, s.was = 0, s.outSince = -1.0;
                s.chained = s.pushing;
                s.deep    = {};
                g_roomy.store(HasRoom(lc::RailNearest(*s.rail, feet)), std::memory_order_relaxed);
                g_riding.store(true, std::memory_order_release);
                LOG_INFO("parkour: on a {} {:.0f} wide (as it was going){}", s.rail->points.size() > 1 ? "beam" : "post", s.rail->points.front().width, s.chained ? ", and on" : "");
                return true;
            }
        }
        if (now < s.notBefore) return false;
        s.chained = false;
        const platform::physics::GameWorld world(hull.world, kRailTag);
        const ph::QueryFilter              filter = FilterOf(hull);
        if (landed) s.under = lc::ReadFooting(world, filter, feet), s.underAt = now;
        else if (now - s.underAt > kFresh) return false;
        const bool path = s.under.kind == lc::FootingKind::Path;
        if (!path && s.under.kind != lc::FootingKind::Perch && !s.under.narrow) return false;
        const lc::RailTracer tracer(world, filter);
        auto                 rail = tracer.Start(s.under.at, path ? s.under.along : s.under.narrow ? s.under.narrowAlong : facing);
        if (!rail) return false;
        tracer.Grow(*rail, 0.0f, s.under.narrow ? 14 : 6);
        const lc::RailSpot at = lc::RailNearest(*rail, feet);
        /// @note With room across it only something that runs on is a rail: a crate's or a rock's top is as long as it is wide, and
        ///       walked off as before.
        constexpr float kRuns = 120.0f;
        float           right = 0.0f, left = 0.0f;
        ReadSides(s, tracer, at, right, left);
        /// @note A log or a kerb is walked over, not balanced on: a rail has a real drop on one side at least.
        if ((!s.deep.right && !s.deep.left) || (HasRoom(at) && lc::RailLength(*rail) < (std::max)(kRuns, 2.0f * at.width))) {
            s.notBefore = now + 0.25;
            g_roomy.store(false, std::memory_order_relaxed);
            return false;
        }
        s.rail  = std::move(*rail);
        s.since = now, s.was = 0, s.outSince = -1.0;
        s.answerAt = -1.0e9;
        g_riding.store(true, std::memory_order_release);
        LOG_INFO("parkour: on a {} {:.0f} wide, {:.0f} deep on the left and {:.0f} on the right ({})", s.rail->points.size() > 1 ? "beam" : "post", at.width, left, right,
                 landed ? "landed" : "walked on");
        return true;
    }

    void Leave(const char* why, float seconds)
    {
        if (!Riding()) return;
        State&           s = S();
        std::scoped_lock lock(s.lock);
        Drop(s, why, seconds);
    }

    bool Stand(const Hull& hull, FloorVerdict& fv)
    {
        /// @brief How far beside the rail's top she may be, and above or under it, and still be on it (units).
        constexpr float kBeside = 8.0f, kHeight = 24.0f;
        if (!Riding() || !hull.valid || !hull.world || !hull.collidable) return false;
        State&           s = S();
        std::scoped_lock lock(s.lock);
        if (!s.rail) return false;
        const ph::Vec3     feet = Feet(hull);
        const lc::RailSpot at   = lc::RailNearest(*s.rail, feet);
        if (std::hypot(at.at.x - feet.x, at.at.y - feet.y) > 0.5f * at.width + kBeside || std::fabs(at.at.z - feet.z) > kHeight) return false;
        float                              top = at.at.z;
        const platform::physics::GameWorld world(hull.world, kRailTag);
        const platform::physics::LiveShape foot(hull.collidable, platform::physics::FootShape());
        if (foot.Shape()) {
            /// @note A foot, not a ray: it spans what the rays fell through. What was traced may also be gone by now.
            static thread_local std::vector<ph::Hit> hits;
            ph::QueryFilter f = FilterOf(hull);
            f.rejectLeaving   = true;
            ph::Transform from;
            from.position = { at.at.x, at.at.y, at.at.z + kHeight };
            world.CastShape(ph::ShapeRef(ph::ShapeRef{}, &foot), from, { at.at.x, at.at.y, at.at.z - kHeight }, f, hits);
            if (hits.empty()) return false;
            top = at.at.z + kHeight * (1.0f - 2.0f * hits.front().fraction);
        }
        fv.ground  = controller::Ground::Grounded;
        fv.support = 1.0f;
        fv.groundNx = fv.groundNy = 0.0f, fv.groundNz = 1.0f;
        fv.supportHits = fv.walkableHits = 1;
        fv.hits[0]     = FloorHit{ true, true, (top - feet.z) / k, 0.0f, 0.0f, 1.0f, 0, nullptr };
        return true;
    }

    void Grow(const Hull& hull)
    {
        if (!Riding() || !hull.valid || !hull.world || !hull.collidable) return;
        State&           s = S();
        std::scoped_lock lock(s.lock);
        if (!s.rail) return;
        const platform::physics::GameWorld world(hull.world, kRailTag);
        const lc::RailTracer               tracer(world, FilterOf(hull));
        const ph::Vec3                     feet = Feet(hull);
        tracer.Grow(*s.rail, lc::RailNearest(*s.rail, feet).s, 3);
        const lc::RailSpot at = lc::RailNearest(*s.rail, feet);
        float              right = 0.0f, left = 0.0f;
        ReadSides(s, tracer, at, right, left);
        /// @note Off its side where that is no more than a step down she just steps off, as she would off open ground.
        if (!HasRoom(at) && s.outSince >= 0.0 && Now() - s.outSince > 0.1 && tracer.DropBeside(at, s.stick) <= tracer.Tunables().stepOff) Drop(s, "stepped off its low side", 0.6f);
    }

    bool Move(const Hull& hull, const lc::Surface& ground, float dt, bool sprint, float& vx, float& vy, float& hx, float& hy, float& hz)
    {
        if (!Riding() || !(dt > 0.0f)) return false;
        State&           s = S();
        std::scoped_lock lock(s.lock);
        if (!s.rail) return false;
        const lc::Rail&    rail = *s.rail;
        const ph::Vec3     feet = Feet(hull);
        const lc::RailSpot at   = lc::RailNearest(rail, feet);
        s.s = at.s, s.length = lc::RailLength(rail), s.degrees = std::acos(std::clamp(ground.nz, -1.0f, 1.0f)) * 57.29578f, s.off = std::hypot(at.at.x - feet.x, at.at.y - feet.y), s.above = feet.z - at.at.z;
        const bool roomy = HasRoom(at);
        const auto* next = Next(s);
        const bool  goes = next && FromEnd(s, *next);   ///< over its end, by herself
        if (s.off > (roomy ? 0.5f * at.width + 12.0f : kOff) || std::fabs(at.at.z - feet.z) > kOffHeight) {
            Drop(s, roomy ? "walked off its side" : "no longer over it", roomy ? 0.3f : 0.15f);
            return false;
        }
        float speed = (vx * at.dirX + vy * at.dirY) * k;
        if (rail.points.size() < 2) speed = 0.0f;
        else if (speed != 0.0f) {
            const bool        on   = speed > 0.0f;
            const float       left = on ? lc::RailLength(rail) - at.s : at.s;
            const lc::RailEnd end  = on ? rail.to : rail.from;
            if (end == lc::RailEnd::Ground) {
                if (left < 1.0f) {
                    Drop(s, "walked off its end", 0.4f);
                    return false;
                }
            } else if (!(goes && end == lc::RailEnd::Drop)) {
                const float most = lc::RailSpeedCap(left, kBraking);
                speed            = std::clamp(speed, -most, most);
            }
        }
        if (roomy) {
            /// @note As on any ground but for what is taken off: past its ends, and at a side that drops away, unless the next step goes over it.
            float       x = vx * k, y = vy * k;
            const float was = x * at.dirX + y * at.dirY;
            x += (speed - was) * at.dirX, y += (speed - was) * at.dirY;
            if (!sprint && !next) lc::RailHold(rail, feet, s.deep, dt, x, y);
            vx = x / k, vy = y / k;
            lc::LayAlong(ground, vx, vy, hx, hy, hz);
            return true;
        }
        vx = at.dirX * speed / k, vy = at.dirY * speed / k;
        float gx = 0.0f, gy = 0.0f, gz = 0.0f;
        lc::LayAlong(ground, vx, vy, gx, gy, gz);
        const float    level = std::hypot(vx, vy), flat = level > 1.0e-4f ? std::hypot(gx, gy) / level : 1.0f;
        const ph::Vec3 v = lc::RailMove(rail, feet, speed * flat, dt);
        hx = v.x / k, hy = v.y / k, hz = gz;
        return true;
    }

    void Steer(const RE::NiPoint3& pos, bool sprint, move::State& state, move::Input& in, move::Caps& caps)
    {
        State&           s = S();
        std::scoped_lock lock(s.lock);
        s.pushing = in.haveStick && !in.turnInPlace;
        if (s.pushing) s.stick = std::atan2(in.stickX, in.stickY);
        if (!s.rail) return;
        const lc::Rail&    rail = *s.rail;
        const ph::Vec3     feet{ pos.x, pos.y, pos.z };
        const lc::RailSpot at   = lc::RailNearest(rail, feet);
        const auto* next = Next(s);
        if (HasRoom(at)) {
            /// @note The stick is hers, but for pushing at a side that drops away: along it that means a way along, square at it a turn on
            ///       the spot to face out. At an end the same.
            constexpr float kAt = 4.0f, kSquare = 0.5f;
            s.was = 0, s.outSince = -1.0;
            if (!s.pushing || sprint || next) return;
            const lc::RailTunables t;
            const float nx = at.dirY, ny = -at.dirX, e = (feet.x - at.at.x) * nx + (feet.y - at.at.y) * ny, room = (std::max)(0.0f, 0.5f * at.width - t.margin);
            const float out = in.stickX * nx + in.stickY * ny, on = in.stickX * at.dirX + in.stickY * at.dirY;
            const float        left = on > 0.0f ? lc::RailLength(rail) - at.s : at.s;
            const lc::RailEnd  end  = on > 0.0f ? rail.to : rail.from;
            const bool atSide = (s.deep.right && out > 0.05f && e > room - kAt) || (s.deep.left && out < -0.05f && -e > room - kAt);
            const bool atEnd  = std::fabs(on) > kSquare && end != lc::RailEnd::Ground && left < 2.0f;
            if (!atSide && !atEnd) return;
            in.carve = false, in.carveDir = 0, in.stickRate = 0.0f, in.snap = false;
            if (atEnd || std::fabs(on) < kSquare) in.turnInPlace = true;
            else in.stickX = (on > 0.0f ? at.dirX : -at.dirX), in.stickY = (on > 0.0f ? at.dirY : -at.dirY);
            return;
        }
        const float        v    = rail.points.size() > 1 ? state.vx * at.dirX + state.vy * at.dirY : 0.0f;
        state.vx = at.dirX * v, state.vy = at.dirY * v;
        const lc::RailWish wish = lc::ReadRail(rail, at, s.pushing, s.stick, s.was);
        s.was                   = wish.way;
        if (wish.kind != lc::RailWish::Kind::Out) s.outSince = -1.0;
        else if (s.outSince < 0.0) s.outSince = Now();
        if (wish.kind == lc::RailWish::Kind::None) return;
        /// @note The rail turns the stick, not her: none of what reads how the stick itself moves applies.
        in.carve = false, in.carveDir = 0, in.stickRate = 0.0f, in.snap = false;
        if (wish.kind == lc::RailWish::Kind::Out) {
            in.turnInPlace = true;
            return;
        }
        in.stickX = std::sin(wish.heading), in.stickY = std::cos(wish.heading);
        if (wish.end == lc::RailEnd::Ground || (next && FromEnd(s, *next) && wish.end == lc::RailEnd::Drop)) return;
        if (wish.left < 2.0f) in.turnInPlace = true;
        else caps.forward = (std::min)(caps.forward, (std::max)(20.0f, lc::RailSpeedCap(wish.left, kBraking)));
    }

    bool Stick(bool& pushing, float& heading)
    {
        State&           s = S();
        std::scoped_lock lock(s.lock);
        pushing = s.pushing, heading = s.stick;
        return s.rail.has_value();
    }

    void SetLaunch(const lc::LaunchTunables& t)
    {
        State&           s = S();
        std::scoped_lock lock(s.lock);
        s.launch = t;
    }

    lc::LaunchTunables Launch()
    {
        State&           s = S();
        std::scoped_lock lock(s.lock);
        return s.launch;
    }

    void Answer(const lc::PlaceAnswer& a)
    {
        State&           s = S();
        std::scoped_lock lock(s.lock);
        s.answer = a, s.answerAt = Now();
    }

    bool TakeJump(const Hull& hull, float vx, float vy, Leap& out)
    {
        if (!On() || !hull.valid) return false;
        State&           s = S();
        std::scoped_lock lock(s.lock);
        const lc::PlaceAnswer& a = s.answer;
        if (Now() - s.answerAt > kFresh) return false;
        const ph::Vec3 feet = Feet(hull);
        if (s.rail && (a.move == lc::MoveKind::Walk || a.move == lc::MoveKind::Stay)) {
            const lc::RailSpot at = lc::RailNearest(*s.rail, feet);
            if (HasRoom(at)) return false;
            const float    vz = s.launch.maxSpeed, run = vx * at.dirX + vy * at.dirY;
            const ph::Vec3 to = lc::RailAt(*s.rail, at.s + run * AirTime(vz, 0.0f, s.launch)).at;
            out = To(feet, to, vz, s.launch, "hop along");
            return true;
        }
        if (!a.needsJump) return false;
        if (a.move == lc::MoveKind::Climb) {
            /// @note Up to a fence's height for now, as a jump: a wall needs the climb itself, which is not built. Stronger than
            ///       the plain jump, as the sprint's vault is: the hands are on the top.
            const lc::HeightClasses classes;
            const float             rise = a.place.at.z - feet.z;
            const float             most = std::sqrt(2.0f * s.launch.riseGravity * (classes.fence + s.launch.clearance + 4.0f));
            float                   vz = 0.0f, air = 0.0f;
            if (rise > classes.fence || !lc::HopOnto(rise, most, s.launch, vz, air)) return false;
            /// @note Something thin can be gone over as well: a little higher, so that at the top there is still the choice. Jump held
            ///       there means over, let go before means on it (the user's rule, 2026-12-12).
            constexpr float kRoom = 12.0f, kOverSpeed = 200.0f;
            const auto      over = std::find_if(a.considered.begin(), a.considered.end(), [&](const lc::PlaceOption& o) {
                return (o.move == lc::MoveKind::Vault || o.move == lc::MoveKind::Stride) && o.place.record == a.place.record;
            });
            const bool      thin = over != a.considered.end();
            if (thin) vz = (std::max)(vz, (std::min)(most, std::sqrt(vz * vz + 2.0f * s.launch.riseGravity * kRoom)));
            out = To(feet, a.place.at, vz, s.launch, "climb on");
            if (thin) {
                const float dx = over->place.at.x - a.place.at.x, dy = over->place.at.y - a.place.at.y, d = std::hypot(dx, dy);
                if (d > 1.0f) out.over = true, out.overX = dx / d, out.overY = dy / d, out.overSpeed = (std::max)(kOverSpeed, vx * dx / d + vy * dy / d);
            }
            return true;
        }
        if (a.move != lc::MoveKind::Leap && !(s.rail && a.move == lc::MoveKind::Off)) return false;
        out = Away(a, feet, s.launch);
        return true;
    }

    bool TakeStep(const Hull& hull, float speed, Leap& out)
    {
        /// @brief Seconds on a rail she got onto before it is left by itself, so getting on is not already leaving, and seconds the stick is
        ///        held off its side.
        /// @note Come down here from the last step with the stick still held, neither: that is one walk. For a moment only: after that she is
        ///       here like anyone.
        constexpr double kSettle = 0.2, kMeant = 0.1, kChain = 0.25;
        if (!On() || !hull.valid) return false;
        State&           s   = S();
        const double     now = Now();
        std::scoped_lock lock(s.lock);
        const auto*      next = Next(s);
        if (!next) return false;
        const ph::Vec3 feet = Feet(hull);
        const float    off  = std::hypot(next->from.x - feet.x, next->from.y - feet.y), within = (std::max)(10.0f, speed * 0.03f);
        const bool     chained = s.chained && now - s.since < kChain;
        if (s.rail && !chained && now - s.since < kSettle) return false;
        const bool edge = !s.rail || FromEnd(s, *next) || HasRoom(lc::RailNearest(*s.rail, feet));
        if (edge ? off > within : !chained && (s.outSince < 0.0 || now - s.outSince < kMeant)) return false;
        out = StepOf(*next, s.answer.heading, feet, s.launch);
        return true;
    }

    bool StepSoon(const Hull& hull, float speed, float& seconds, float& vz)
    {
        if (!On() || !hull.valid || speed < 15.0f) return false;
        State&           s = S();
        std::scoped_lock lock(s.lock);
        const auto*      next = Next(s);
        if (!next || (s.rail && !FromEnd(s, *next))) return false;
        const ph::Vec3 feet = Feet(hull);
        seconds = std::hypot(next->from.x - feet.x, next->from.y - feet.y) / speed, vz = next->vz;
        return seconds < 1.0f;
    }

    void Flew(const Hull& hull, const Leap& leap, float facing, bool sprint)
    {
        State&           s = S();
        std::scoped_lock lock(s.lock);
        s.flight.reset();
        s.answerAt = -1.0e9;
        if (!leap.aimed || !hull.valid || !hull.world || !hull.collidable) return;
        const platform::physics::GameWorld world(hull.world, kRailTag);
        const lc::RailTracer               tracer(world, FilterOf(hull));
        Flight                             f;
        f.to = { leap.x, leap.y, leap.z }, f.sprint = sprint;
        f.pace = (std::max)(std::hypot(leap.vx, leap.vy), g_pace.load(std::memory_order_relaxed));
        if (auto rail = tracer.Start(f.to, s.pushing ? s.stick : facing)) {
            tracer.Grow(*rail, 0.0f, 8);
            /// @note Only what is one when stood on: the rest is read as she lands, as any ground is.
            const lc::RailSpot at = lc::RailNearest(*rail, f.to);
            if (!HasRoom(at)) f.rail = std::move(*rail);
        }
        s.flight = std::move(f);
    }

    bool Flying(Flight& out)
    {
        State&           s = S();
        std::scoped_lock lock(s.lock);
        if (!s.flight || s.rail || s.flight->rail.points.empty()) return false;
        out = *s.flight;
        return true;
    }

    void SetPace(float pace) { g_pace.store(pace, std::memory_order_relaxed); }

    float LookTilt()
    {
        /// @brief Where the player's camera rests, looking down (its median over 364 readings of play, 2026-12-12: 21 deg, half of them
        ///        between 16 and 27), and how far past that it has to go to mean something.
        constexpr float kRest = 0.3665f, kUp = 0.2269f, kDown = 0.2618f, kMost = 1.2f;
        float pitch = 0.0f;
        if (!camera::ControlPitch(pitch)) return 0.0f;
        const float up = kRest - pitch;
        if (up > kUp) return (std::min)(kMost, std::tan((std::min)(up - kUp, 1.2f)));
        if (-up > kDown) return -(std::min)(kMost, std::tan((std::min)(-up - kDown, 1.2f)));
        return 0.0f;
    }

}  // namespace CB::feature::controller::rail
