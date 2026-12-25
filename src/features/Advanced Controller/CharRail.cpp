#include "PCH.h"

#include "CharRail.h"
#include "CharCareful.h"
#include "CharHang.h"
#include "CharIntent.h"
#include "CharItemReach.h"
#include "CharStride.h"
#include "CharNodes.h"

#include <core/debug/Settings.h>
#include <features/Camera/Camera.h>
#include <hky/locomotion/Confirm.h>
#include <hky/locomotion/Intent.h>
#include <hky/locomotion/LinkWalk.h>

#include <platform/physics/GameWorld.h>

#include <Physics/Collide/Agent/Collidable/hkpCollidable.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <memory>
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
            float                   stickX = 0.0f, stickY = 0.0f;   ///< ... and its world vector, length 0 to 1 (StickAxes)
            float                   stick   = 0.0f;
            double                  outSince = -1.0;  ///< since when the stick has asked to leave it sideways, -1 = it does not
            lc::Footing             under;
            double                  underAt = -1.0e9;
            lc::PlaceAnswer         answer;
            double                  answerAt = -1.0e9;
            lc::LaunchTunables      launch;
            std::optional<Flight>   flight;           ///< in the air toward a foothold, and what is there
            /// @brief Where there is something underfoot: the rail's own, and with the node graph every top's that meets it.
            std::vector<lc::Strip>  strips;
            std::vector<lc::RailStop> stops;   ///< where something stands in the way along it
            bool                    byGraph = false;  ///< the rail is the graph's links, crossings and all; else it was traced
            lc::InputRing           ring;             ///< the stick of late, as held: an arm asked for before the crossing is not forgotten
            lc::Confirm             sayOff, sayEnd;   ///< the stick's say over a side and over the end ahead
            float                   offNeeds = lc::Confirm::kNever, offDrop = 0.0f;
            bool                    endFree[2]{};     ///< the end at the first point, and at the last, may be walked out of
            double                  grewAt = -1.0e9;   ///< the last Grow
            float                   speed = 0.0f;     ///< along the rail, units/s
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
        std::atomic<float> g_leapReach{ 2.0f };
        std::atomic<bool>  g_gathering{ false };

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
            s.strips.clear(), s.byGraph = false, s.sayOff.Clear(), s.sayEnd.Clear(), s.endFree[0] = s.endFree[1] = false, s.offNeeds = lc::Confirm::kNever;
        }

        /// @brief What a rail newly under her starts with.
        /// @pre The lock is held.
        void Begin(State& s)
        {
            s.strips = lc::StripsOf(*s.rail), s.byGraph = false;
            s.sayOff.Clear(), s.sayEnd.Clear(), s.endFree[0] = s.endFree[1] = false, s.offNeeds = lc::Confirm::kNever;
        }

        /// @brief How far ahead a bend or a crossing is already asked about: a moment's way at her pace.
        float Reach(float speed) { return (std::max)(60.0f, 0.35f * std::fabs(speed)); }

        /// @brief How far down it is at `at`, whose top is as high as `at`; 0 where it is no lower.
        /// @param slopes on down the slope it comes down on (locomotion::DropPast): the graph's ways run along ridges too
        float DropAt(const ph::IPhysicsWorld& world, const ph::QueryFilter& filter, const ph::Vec3& at, float heading, bool slopes)
        {
            if (slopes) return lc::DropPast(world, filter, at, heading);
            constexpr float kOver = 24.0f, kDeep = 1000.0f;
            const auto      hit = world.CastRay({ at.x, at.y, at.z + kOver }, { at.x, at.y, at.z - kDeep }, filter);
            return hit ? (std::max)(0.0f, at.z - hit->point.z) : kDeep;
        }

        bool HasRoom(const lc::RailSpot& at) { return at.width > lc::RailTunables{}.thin; }

        /// @brief A little past the edge of the top at `at`, out along `heading`.
        ph::Vec3 EdgePast(const lc::RailSpot& at, float heading)
        {
            const float x = std::sin(heading), y = std::cos(heading), across = std::fabs(x * at.dirY - y * at.dirX);
            const float d = (0.5f * at.width + 8.0f) / (std::max)(across, 0.5f);
            return { at.at.x + x * d, at.at.y + y * d, at.at.z };
        }

        /// @pre The lock is held, and she is on a rail.
        void ReadSides(State& s, const ph::IPhysicsWorld& world, const ph::QueryFilter& filter, const lc::RailTracer& tracer, const lc::RailSpot& at, float& right, float& left)
        {
            const float along = std::atan2(at.dirX, at.dirY);
            const auto  beside = [&](float heading) { return s.byGraph ? DropAt(world, filter, EdgePast(at, heading), heading, true) : tracer.DropBeside(at, heading); };
            right = beside(along + 0.5f * kPi), left = beside(along - 0.5f * kPi);
            s.deep = { right > tracer.Tunables().stepOff, left > tracer.Tunables().stepOff };
            g_roomy.store(HasRoom(at), std::memory_order_relaxed);
        }

        /// @brief Onto a way only the graph knows: the crest of a roof, which underfoot is ground that goes on to either side.
        /// @note  Only going along it, or come down on it: over it, from one side to the other, is no reason to stop.
        /// @pre The lock is held.
        bool EnterByGraph(State& s, const ph::IPhysicsWorld& world, const ph::QueryFilter& filter, const ph::Vec3& feet, float facing, bool landed, double now)
        {
            constexpr float kRuns = 120.0f;
            const auto      known = nodes::Known();
            const auto      place = known ? lc::PlaceOn(known->graph, feet, 0.0f) : lc::LinkPlace{};
            if (place.link < 0) return false;
            lc::LinkRail on = lc::RailOn(known->graph, place, feet, s.pushing ? s.stick : facing);
            if (on.rail.points.size() < 2) return false;
            const lc::RailSpot at = lc::RailNearest(on.rail, feet);
            if (lc::RailLength(on.rail) < (std::max)(kRuns, 2.0f * at.width)) return false;
            if (!landed && lc::ReadRail(on.rail, at, true, s.pushing ? s.stick : facing).kind != lc::RailWish::Kind::Along) return false;
            s.rail  = std::move(on.rail);
            s.since = now, s.was = 0, s.outSince = -1.0;
            Begin(s);
            s.strips = std::move(on.strips), s.stops = std::move(on.stops), s.byGraph = true;
            s.answerAt = -1.0e9;
            float                right = 0.0f, left = 0.0f;
            const lc::RailTracer tracer(world, filter);
            ReadSides(s, world, filter, tracer, at, right, left);
            g_riding.store(true, std::memory_order_release);
            LOG_INFO("parkour: on the crest of a roof, {:.0f} wide and {:.0f} long, {:.0f} down on the left and {:.0f} on the right ({})", at.width, lc::RailLength(*s.rail), left, right, landed ? "landed" : "walked on");
            return true;
        }

        /// @brief The time a launch at `vz` takes to come down through `rise`.
        float AirTime(float vz, float rise, const lc::LaunchTunables& l)
        {
            const float peak = vz * vz / (2.0f * l.riseGravity);
            return vz / l.riseGravity + std::sqrt(2.0f * (std::max)(0.0f, peak - rise) / l.fallGravity);
        }

        /// @brief Whether the way from `from` to `to` is ground her body walks, no step of it higher or lower than `stepUp`: nothing over a gap.
        /// @note  A ray started inside something taller does not hit it: that reads as a gap, and the step is left to the stick's hold.
        bool Walks(const ph::IPhysicsWorld& world, const ph::QueryFilter& filter, const ph::Vec3& from, const ph::Vec3& to, float stepUp)
        {
            const float hi = (std::max)(from.z, to.z) + stepUp, lo = (std::min)(from.z, to.z) - stepUp;
            for (const float f : { 0.25f, 0.5f, 0.75f }) {
                const float x = from.x + (to.x - from.x) * f, y = from.y + (to.y - from.y) * f;
                if (!world.CastRay({ x, y, hi }, { x, y, lo }, filter)) return false;
            }
            return true;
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

    bool Keeps() { return Riding() || hang::Holding(); }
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
        /// @note With a run behind her and the stick on past it, a top is one footstep (CharStride): it would take all of her speed that does not lie along it.
        /// @warning Asked before the lock is taken: it asks this file for the launch, and others for what they lock themselves (the crash of 2026-12-16).
        const bool       passes = stride::Passes();
        State&           s   = S();
        const double     now = Now();
        std::scoped_lock lock(s.lock);
        const ph::Vec3   feet = Feet(hull);
        if (passes) {
            s.flight.reset(), s.chained = false;
            return false;
        }
        if (landed && s.flight) {
            /// @note Down where she was going: what is there was traced on the way.
            const Flight to = std::move(*s.flight);
            s.flight.reset();
            if (!to.rail.points.empty() && std::hypot(to.to.x - feet.x, to.to.y - feet.y) < 24.0f && std::fabs(to.to.z - feet.z) < 24.0f) {
                s.rail    = to.rail;
                s.since   = now, s.was = 0, s.outSince = -1.0;
                s.chained = s.pushing;
                s.deep    = {};
                Begin(s);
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
        if (!path && s.under.kind != lc::FootingKind::Perch && !s.under.narrow) return EnterByGraph(s, world, filter, feet, facing, landed, now);
        const lc::RailTracer tracer(world, filter);
        auto                 rail = tracer.Start(s.under.at, path ? s.under.along : s.under.narrow ? s.under.narrowAlong : facing);
        if (!rail) return false;
        tracer.Grow(*rail, 0.0f, s.under.narrow ? 14 : 6);
        const lc::RailSpot at = lc::RailNearest(*rail, feet);
        /// @note With room across it only something that runs on is a rail: a crate's or a rock's top is as long as it is wide, and
        ///       walked off as before.
        constexpr float kRuns = 120.0f;
        float           right = 0.0f, left = 0.0f;
        ReadSides(s, world, filter, tracer, at, right, left);
        /// @note A log or a kerb is walked over, not balanced on: a rail has a real drop on one side at least.
        if ((!s.deep.right && !s.deep.left) || (HasRoom(at) && lc::RailLength(*rail) < (std::max)(kRuns, 2.0f * at.width))) {
            s.notBefore = now + 0.25;
            g_roomy.store(false, std::memory_order_relaxed);
            return false;
        }
        s.rail  = std::move(*rail);
        s.since = now, s.was = 0, s.outSince = -1.0;
        Begin(s);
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
        const ph::QueryFilter              filter = FilterOf(hull);
        const lc::RailTracer               tracer(world, filter);
        const ph::Vec3                     feet = Feet(hull);
        const double                       now  = Now();
        const float                        dt   = static_cast<float>(std::clamp(now - std::exchange(s.grewAt, now), 0.0, 0.1));

        /// @note By the node graph wherever it is known: there a crossing is part of the way, and the arm the stick means goes on from it. What
        ///       is traced has two ends, and one of them at every crossing (the other beam lies across it, as wide as ground).
        const std::shared_ptr<const nodes::World> known = nodes::Known();
        const lc::LinkPlace                       place = known ? lc::PlaceOn(known->graph, feet) : lc::LinkPlace{};
        if (place.link >= 0) {
            float meant = s.stick;
            if (!lc::StickOver(s.ring, now, meant)) meant = s.stick;
            lc::LinkRail on = lc::RailOn(known->graph, place, feet, meant);
            if (on.rail.points.size() > 1) {
                const lc::RailSpot before = lc::RailNearest(*s.rail, feet), after = lc::RailNearest(on.rail, feet);
                if (before.dirX * after.dirX + before.dirY * after.dirY < 0.0f) s.was = -s.was, s.speed = -s.speed;
                s.rail = std::move(on.rail), s.strips = std::move(on.strips), s.stops = std::move(on.stops);
                if (!std::exchange(s.byGraph, true)) LOG_INFO("parkour: the beam is the node graph's now, {:.0f} long ({} to {})", lc::RailLength(*s.rail), lc::Name(s.rail->from), lc::Name(s.rail->to));
            }
        } else if (!s.byGraph) {
            s.stops.clear();
            tracer.Grow(*s.rail, lc::RailNearest(*s.rail, feet).s, 3);
            s.strips = lc::StripsOf(*s.rail);
        }
        const lc::RailSpot at = lc::RailNearest(*s.rail, feet);
        float              right = 0.0f, left = 0.0f;
        ReadSides(s, world, filter, tracer, at, right, left);

        const bool         roomy = HasRoom(at);
        const lc::RailWish wish  = lc::ReadRail(*s.rail, at, s.pushing, s.stick, s.was, {}, Reach(s.speed));
        /// @note An end is walked out of where what it leads to is level; where that is a step down, once the stick has meant it.
        for (const bool last : { false, true }) {
            const lc::RailEnd end = last ? s.rail->to : s.rail->from;
            bool&             open = s.endFree[last];
            if (s.rail->points.size() < 2 || (end != lc::RailEnd::Ground && end != lc::RailEnd::Drop)) {
                open = false;
                continue;
            }
            const lc::RailSpot tip = lc::RailAt(*s.rail, last ? lc::RailLength(*s.rail) : 0.0f);
            constexpr float    kPast = 14.0f;
            const float        way   = last ? kPast : -kPast, drop = DropAt(world, filter, { tip.at.x + tip.dirX * way, tip.at.y + tip.dirY * way, tip.at.z }, std::atan2(tip.dirX * way, tip.dirY * way), s.byGraph);
            const float        needs = lc::ConfirmOff(drop);
            const bool         here  = wish.kind == lc::RailWish::Kind::Along && (wish.way > 0) == last && !wish.early && wish.left < 4.0f;
            /// @note Where what it leads to is level she walks out; a step down takes the careful trigger held as she pushes at it (the
            ///       user's drop control, traversal-hfw.md P2.5), not Sprint, nor the stick held a while. Off it, a long fall is caught (hang::Grab).
            if (needs <= 0.0f) open = true;
            else if (here && careful::Held()) {
                if (!open) LOG_INFO("parkour: down off its end, {:.0f} deep (careful)", drop);
                s.offNeeds = needs, s.offDrop = drop, open = true;
            } else open = open && here;
        }

        const bool out = s.pushing && wish.kind == lc::RailWish::Kind::Out && (!roomy || lc::AtEdge(s.strips, feet, s.stick));
        if (out) s.offDrop = DropAt(world, filter, EdgePast(at, s.stick), s.stick, s.byGraph), s.offNeeds = lc::ConfirmOff(s.offDrop);
        /// @note Off a side that drops away likewise: the careful trigger held, the stick pushed off it.
        if (out && (s.offNeeds <= 0.0f || careful::Held())) {
            LOG_INFO("parkour: down off its side, {:.0f} deep ({})", s.offDrop, s.offNeeds <= 0.0f ? "level" : "careful");
            Drop(s, "stepped off its side", 0.6f);
        }
    }

    bool Hops(const Hull& hull, float speed, float& heading)
    {
        /// @brief So near what stops her, and by how long she has till then: she leaves before she is at it (units, seconds). And not again at once.
        constexpr float  kNear = 12.0f, kSoon = 0.15f, kAhead = 1.0f;
        constexpr double kAgain = 0.25;
        static double    askedAt = -1.0e9;   ///< the physics thread's
        if (!On() || !Riding() || !hull.valid) return false;
        State&           s = S();
        std::scoped_lock lock(s.lock);
        const double     now = Now();
        if (!s.rail || !s.pushing || s.rail->points.size() < 2 || s.stops.empty() || now - askedAt < kAgain) return false;
        const ph::Vec3       feet = Feet(hull);
        const lc::RailSpot   at   = lc::RailNearest(*s.rail, feet);
        const lc::RailWish   wish = lc::ReadRail(*s.rail, at, true, s.stick, s.was, {}, Reach(s.speed));
        if (wish.kind != lc::RailWish::Kind::Along) return false;
        const float goes = std::atan2(at.dirX * static_cast<float>(wish.way), at.dirY * static_cast<float>(wish.way));
        for (const lc::RailStop& stop : s.stops) {
            const float left = (lc::RailNearest(*s.rail, stop.at).s - at.s) * static_cast<float>(wish.way);
            /// @note A little past it too: her body is stopped where it is, not where the field has it.
            if (left < -24.0f || left > kNear + kSoon * speed || std::fabs(lc::HeadingDelta(stop.heading, goes)) > kAhead) continue;
            askedAt = now, heading = stop.heading;
            return true;
        }
        return false;
    }

    bool SteppingOff(float& share, float& needs, float& drop)
    {
        State&           s = S();
        std::scoped_lock lock(s.lock);
        const float      held = (std::max)(s.sayOff.Held(), s.sayEnd.Held());
        if (!s.rail || held < 0.05f) return false;
        share = s.offNeeds >= lc::Confirm::kNever ? 0.0f : std::clamp(held / (std::max)(s.offNeeds, 0.01f), 0.0f, 1.0f), needs = s.offNeeds, drop = s.offDrop;
        return true;
    }

    void Gathering(bool on) { g_gathering.store(on, std::memory_order_relaxed); }

    bool AtEnd(const Hull& hull, float vx, float vy, float dt)
    {
        if (!Riding() || !hull.valid) return false;
        State&           s = S();
        std::scoped_lock lock(s.lock);
        if (!s.rail || s.rail->points.size() < 2) return false;
        const lc::RailSpot at = lc::RailNearest(*s.rail, Feet(hull));
        const float        v  = vx * at.dirX + vy * at.dirY, left = v > 0.0f ? lc::RailLength(*s.rail) - at.s : at.s;
        /// @note Not a crossing's middle, nor where nothing is known.
        if ((v > 0.0f ? s.rail->to : s.rail->from) != lc::RailEnd::Drop) return false;
        return std::fabs(v) > 20.0f && left < 1.5f * std::fabs(v) * dt + 2.0f;
    }

    void Reaim(const Hull& hull, float speed, Leap& leap)
    {
        if (!hull.valid || !leap.aimed) return;
        State&           s = S();
        std::scoped_lock lock(s.lock);
        const ph::Vec3   feet = Feet(hull);
        if (leap.along) leap.x += feet.x - leap.fromX, leap.y += feet.y - leap.fromY, leap.fromX = feet.x, leap.fromY = feet.y;
        const ph::Vec3 to{ leap.x, leap.y, leap.z };
        float          vz = leap.vz;
        /// @note Up onto a fence it is as high as it was; to a place, the flattest that gets there from here.
        if (!leap.along && !leap.over && !leap.high && std::strcmp(leap.what, "climb on") != 0) {
            const lc::PlaceTunables rules = Rules();
            if (const auto arc = lc::FindLeapArc(feet, to, (std::max)(speed, rules.standingLeap), s.launch, rules)) vz = arc->vz;
        }
        const Leap again = To(feet, to, vz, s.launch, leap.what);
        leap.vz = again.vz, leap.airTime = again.airTime, leap.vx = again.vx, leap.vy = again.vy;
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
        /// @brief Over its end, by herself or winding up to.
        const bool  goes = (next && FromEnd(s, *next)) || g_gathering.load(std::memory_order_relaxed);
        if (s.off > (roomy ? 0.5f * at.width + 12.0f : kOff) || std::fabs(at.at.z - feet.z) > kOffHeight) {
            Drop(s, roomy ? "walked off its side" : "no longer over it", roomy ? 0.3f : 0.15f);
            return false;
        }
        float speed = (vx * at.dirX + vy * at.dirY) * k;
        s.speed     = speed;
        if (rail.points.size() < 2) speed = 0.0f;
        else if (speed != 0.0f) {
            const bool        on   = speed > 0.0f;
            const float       left = on ? lc::RailLength(rail) - at.s : at.s;
            const lc::RailEnd end  = on ? rail.to : rail.from;
            if (s.endFree[on]) {
                if (left < 1.0f) {
                    Drop(s, "walked off its end", 0.4f);
                    return false;
                }
                /// @note The middle of a crossing is nowhere to stop on a top with room: the tops round it hold her (StripHold).
            } else if (!(goes && end == lc::RailEnd::Drop) && !(roomy && s.byGraph && end == lc::RailEnd::Open)) {
                const float most = lc::RailSpeedCap(left, kBraking);
                speed            = std::clamp(speed, -most, most);
            }
        }
        if (roomy) {
            /// @note As on any ground but for what is taken off: past its ends, and off its edges, deep or not, until the stick has meant it (Grow).
            ///       At a crossing the other beam is underfoot like this one.
            float       x = vx * k, y = vy * k;
            const float was = x * at.dirX + y * at.dirY;
            x += (speed - was) * at.dirX, y += (speed - was) * at.dirY;
            lc::StripHold(s.strips, feet, dt, x, y);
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

    void Steer(const RE::NiPoint3& pos, bool sprint, move::State& state, move::Input& in, move::Caps& caps, float deflection)
    {
        State&           s = S();
        std::scoped_lock lock(s.lock);
        /// @note Led to an item the stick is not the player's: it means nothing by it here, as in the ground states' intent.
        const bool hers = in.haveStick && !itemreach::Leads();
        s.ring.Push(Now(), hers ? in.stickX : 0.0f, hers ? in.stickY : 0.0f);
        s.pushing = hers && !in.turnInPlace;
        if (s.pushing) s.stick = std::atan2(in.stickX, in.stickY);
        const float length = deflection >= 0.0f ? (std::min)(deflection, 1.0f) : (std::min)(std::hypot(in.stickX, in.stickY), 1.0f);
        s.stickX = s.pushing ? std::sin(s.stick) * length : 0.0f, s.stickY = s.pushing ? std::cos(s.stick) * length : 0.0f;
        if (!s.rail) return;
        const lc::Rail&    rail = *s.rail;
        const ph::Vec3     feet{ pos.x, pos.y, pos.z };
        const lc::RailSpot at   = lc::RailNearest(rail, feet);
        const auto* next = Next(s);
        if (HasRoom(at)) {
            /// @note The stick is hers, but for pushing at an edge that holds her: along it that means a way along, square at it a turn on
            ///       the spot to face out. At an end the same. And a turn asked for before the crossing it is for takes her on to the crossing.
            constexpr float kSquare = 0.5f;
            s.was = 0, s.outSince = -1.0;
            if (!s.pushing || next) return;
            const auto steady = [&] { in.carve = false, in.stickRate = 0.0f, in.snap = false; };
            const lc::RailWish wish = lc::ReadRail(rail, at, true, s.stick, 0, {}, Reach(s.speed));
            if (wish.kind == lc::RailWish::Kind::Along && wish.early) {
                steady();
                in.stickX = std::sin(wish.heading), in.stickY = std::cos(wish.heading);
                return;
            }
            const float on   = in.stickX * at.dirX + in.stickY * at.dirY, left = on > 0.0f ? lc::RailLength(rail) - at.s : at.s;
            const bool  open = s.byGraph && (on > 0.0f ? rail.to : rail.from) == lc::RailEnd::Open;
            const bool  held = lc::AtEdge(s.strips, feet, s.stick), atEnd = std::fabs(on) > kSquare && !open && !s.endFree[on > 0.0f] && left < 2.0f;
            if (!held && !atEnd) return;
            steady();
            if (atEnd || std::fabs(on) < kSquare) in.turnInPlace = true;
            else in.stickX = (on > 0.0f ? at.dirX : -at.dirX), in.stickY = (on > 0.0f ? at.dirY : -at.dirY);
            return;
        }
        const float        v    = rail.points.size() > 1 ? state.vx * at.dirX + state.vy * at.dirY : 0.0f;
        state.vx = at.dirX * v, state.vy = at.dirY * v;
        const lc::RailWish wish = lc::ReadRail(rail, at, s.pushing, s.stick, s.was, {}, Reach(s.speed));
        s.was                   = wish.way;
        if (wish.kind != lc::RailWish::Kind::Out) s.outSince = -1.0;
        else if (s.outSince < 0.0) s.outSince = Now();
        if (wish.kind == lc::RailWish::Kind::None) return;
        /// @note The rail turns the stick, not her: none of what reads how the stick itself moves applies.
        in.carve = false, in.stickRate = 0.0f, in.snap = false;
        if (wish.kind == lc::RailWish::Kind::Out) {
            in.turnInPlace = true;
            return;
        }
        in.stickX = std::sin(wish.heading), in.stickY = std::cos(wish.heading);
        if (s.endFree[wish.way > 0] || (next && FromEnd(s, *next) && wish.end == lc::RailEnd::Drop)) return;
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

    bool StickAxes(float& x, float& y)
    {
        State&           s = S();
        std::scoped_lock lock(s.lock);
        x = s.stickX, y = s.stickY;
        return s.pushing;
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
        const auto     picked = std::find_if(a.considered.begin(), a.considered.end(), [](const lc::PlaceOption& o) { return o.picked; });
        const float    score  = picked != a.considered.end() && a.move != lc::MoveKind::Off ? picked->score : 0.0f;
        if (s.rail && (a.move == lc::MoveKind::Walk || a.move == lc::MoveKind::Stay)) {
            const lc::RailSpot at = lc::RailNearest(*s.rail, feet);
            if (HasRoom(at)) return false;
            const float    vz = s.launch.maxSpeed, run = vx * at.dirX + vy * at.dirY;
            const ph::Vec3 to = lc::RailAt(*s.rail, at.s + run * AirTime(vz, 0.0f, s.launch)).at;
            out = To(feet, to, vz, s.launch, "hop along");
            out.along = true, out.fromX = feet.x, out.fromY = feet.y;
            return true;
        }
        if (!a.needsJump) return false;
        if (a.move == lc::MoveKind::Climb) {
            /// @note Up to a fence's height for now, as a jump: a wall needs the climb itself, which is not built. Stronger than
            ///       the plain jump, as the vault is: the hands are on the top.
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
            out.score = score;
            if (thin) {
                const float dx = over->place.at.x - a.place.at.x, dy = over->place.at.y - a.place.at.y, d = std::hypot(dx, dy);
                if (d > 1.0f) out.over = true, out.overX = dx / d, out.overY = dy / d, out.overSpeed = (std::max)(kOverSpeed, vx * dx / d + vy * dy / d);
            }
            return true;
        }
        if (a.move != lc::MoveKind::Leap && !(s.rail && a.move == lc::MoveKind::Off)) return false;
        out = Away(a, feet, s.launch);
        out.score = score;
        return true;
    }

    bool TakeStep(const Hull& hull, float speed, float stepUp, Leap& out)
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
        /// @note A leap to nowhere is the way down, and never goes by itself (the user's buttons, 2026-12-15): Jump takes it, and the careful
        ///       trigger walks her off the edge (Grow). It did at a sprint: off every roof's edge.
        if (next->move != lc::MoveKind::Leap) return false;
        /// @note What her body walks up is no step through the air (the user's, 2026-12-21: hops on to ankle high tops, and stuck on them).
        ///       Over a gap it still is, however level.
        if (next->place.at.z - next->from.z <= stepUp && hull.world && hull.collidable &&
            Walks(platform::physics::GameWorld(hull.world, kRailTag), FilterOf(hull), next->from, next->place.at, stepUp))
            return false;
        /// @note At any gait, once the stick has been held at it a moment (CharIntent.h): the sprint state is not asked.
        if (!intent::Meant(std::atan2(next->place.at.x - feet.x, next->place.at.y - feet.y))) return false;
        out = StepOf(*next, s.answer.heading, feet, s.launch);
        return true;
    }

    bool Bounds()
    {
        /// @brief How long the stick is held at a post she walked on to before it means the leap; landed with it held, at once.
        constexpr double kMeant = 0.1, kChain = 0.4;
        if (!On() || !Riding()) return false;
        State&           s   = S();
        const double     now = Now();
        std::scoped_lock lock(s.lock);
        if (!s.rail || s.rail->points.size() > 1 || !s.pushing || now - s.answerAt > kFresh) return false;
        const lc::MoveKind move = s.answer.move;
        if (move == lc::MoveKind::Walk || move == lc::MoveKind::Stay || move == lc::MoveKind::Off) return false;
        return (s.chained && now - s.since < kChain) || now - s.since > kMeant;
    }

    bool StepSoon(const Hull& hull, float speed, float stepUp, float& seconds, float& vz)
    {
        if (!On() || !hull.valid || speed < 15.0f) return false;
        State&           s = S();
        std::scoped_lock lock(s.lock);
        const auto*      next = Next(s);
        if (!next || (s.rail && !FromEnd(s, *next)) || next->move != lc::MoveKind::Leap) return false;
        const ph::Vec3 feet = Feet(hull);
        /// @note Only what TakeStep would take: not what her body walks to, and only toward where the stick is held. Else the wind-up for it
        ///       plays for nothing.
        if (!intent::Toward(std::atan2(next->place.at.x - feet.x, next->place.at.y - feet.y))) return false;
        if (next->place.at.z - next->from.z <= stepUp && hull.world && hull.collidable &&
            Walks(platform::physics::GameWorld(hull.world, kRailTag), FilterOf(hull), next->from, next->place.at, stepUp))
            return false;
        seconds = std::hypot(next->from.x - feet.x, next->from.y - feet.y) / speed, vz = next->vz;
        return seconds < 1.0f;
    }

    void Flew(const Hull& hull, const Leap& leap, float facing)
    {
        State&           s = S();
        std::scoped_lock lock(s.lock);
        s.flight.reset();
        s.answerAt = -1.0e9;
        if (!leap.aimed || leap.hold || !hull.valid || !hull.world || !hull.collidable) return;
        const platform::physics::GameWorld world(hull.world, kRailTag);
        const lc::RailTracer               tracer(world, FilterOf(hull));
        Flight                             f;
        f.to = { leap.x, leap.y, leap.z };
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

    float LeapReach() { return g_leapReach.load(std::memory_order_relaxed); }
    void  SetLeapReach(float reach) { g_leapReach.store(std::clamp(reach, 1.0f, 2.0f), std::memory_order_relaxed); }

    namespace {
        std::atomic<float> g_flow{ 1.0f };
    }
    float Flow() { return careful::Held() ? 0.0f : FlowSet(); }
    float FlowSet() { return g_flow.load(std::memory_order_relaxed); }
    void  SetFlow(float flow) { g_flow.store(std::clamp(flow, 0.0f, 1.0f), std::memory_order_relaxed); }

    lc::PlaceTunables Rules()
    {
        lc::PlaceTunables t;
        t.leapReach = LeapReach();
        return t;
    }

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
