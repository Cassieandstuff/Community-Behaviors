#include "PCH.h"

#include "features/Path/PathWalk.h"

#include "features/Advanced Controller/CharComponents.h"
#include "features/Advanced Controller/CharFooted.h"
#include "features/Advanced Controller/CharGround.h"
#include "features/Advanced Controller/CharMovementModel.h"
#include "features/Advanced Controller/CharNodes.h"
#include "features/Advanced Controller/CharRail.h"
#include "features/Advanced Controller/CharSpeedProfile.h"
#include "features/Advanced Controller/CharSprint.h"
#include "features/Advanced Controller/CharThrough.h"

#include <platform/hooks/Override.h>
#include <platform/physics/GameWorld.h>
#include <platform/profile/Profile.h>

#include <BSHavok/bhkCharProxyController.h>
#include <Physics/Collide/Agent/Collidable/hkpCollidable.h>

#include <PluginLogger.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <mutex>
#include <utility>

namespace CB::feature::path::walk {

    namespace {

        namespace ch = CB::feature::controller;
        namespace lc = hky::locomotion;
        namespace ph = hky::physics;

        platform::physics::QueryTag kStandTag{ "path.walk.stand" };

        double Clock() { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); }

        /// @brief Hers, for the threads that serve it: who sends her (main), the node (the graph's), Solve (physics) and Lead (the movement update).
        struct Hers {
            std::mutex                    lock;
            lc::WayWalk                   walk;
            std::optional<lc::ReachBody>  body;                  ///< Prepare's
            lc::Hand                      turn     = lc::Hand::None;
            std::uint32_t                 prepared = 0;
            bool                          pushing  = false;
            double                        ledAt    = -1.0e9;     ///< Lead's last frame
        };
        Hers& W()
        {
            static Hers w;
            return w;
        }
        /// @brief The walk's state for who only wants to know whether there is anything to do. Written with the lock held, after every change.
        std::atomic<bool> g_on{ false }, g_leads{ false }, g_asks{ false };
        void              Show(const Hers& w)
        {
            g_on.store(w.walk.State() != lc::WayWalk::At::Off, std::memory_order_release);
            g_leads.store(w.walk.Leads(), std::memory_order_release);
            g_asks.store(w.walk.State() == lc::WayWalk::At::Asks, std::memory_order_release);
        }
        template <class F>
        auto With(F&& f)
        {
            Hers&            w = W();
            std::scoped_lock lock(w.lock);
            if constexpr (std::is_void_v<decltype(f(w))>) f(w), Show(w);
            else {
                auto out = f(w);
                Show(w);
                return out;
            }
        }

        /// @brief The navmesh of where she is: nodes::World::floor, the interior's own indoors; without that field `own`, which is only outside.
        /// @note  A template so that this builds with and without the nav-ai topic, whose field it is. Once that has landed: `world.floor.get()`.
        template <class World>
        const hky::nav::NavWorld* FloorOf(const World& world)
        {
            if constexpr (requires { world.floor.get(); }) return world.floor.get();
            else return world.own.get();
        }
        /// @brief The way on foot: none of our jumps and climbs, and room she only fits crouched when `low`.
        /// @note  The same for nav-ai's NavQuery: without it every way may go through low room.
        template <class Nav>
        hky::nav::PathResult OnFoot(const Nav& nav, const ph::Vec3& from, const ph::Vec3& to, bool low)
        {
            constexpr ph::Vec3 kReach{ 40.0f, 40.0f, 24.0f };
            if constexpr (requires { nav.FindPath(from, to, kReach, { .links = 0, .crouches = low, .crawls = low }); })
                return nav.FindPath(from, to, kReach, { .links = 0, .crouches = low, .crawls = low });
            else return nav.FindPath(from, to, kReach, 0);
        }

        bool Leading(RE::Actor& actor) { return g_on.load(std::memory_order_acquire) && actor.IsPlayerRef(); }

        /// @brief The movement update's half: her own stick is read, then replaced by the way, by a turn, or by nothing.
        void Lead(RE::Actor& actor, ch::component::Frame& f)
        {
            namespace move = ch::move;
            move::Input&       in = f.input;
            const RE::NiPoint3 at = actor.GetPosition();
            /// @note Her speed as the model has it, and her body's own velocity, which trails it by the ground spring: she is braked for the second.
            move::Snapshot    snap;
            ch::sprint::State toggle;
            lc::WayWalk::In   now;
            now.pushing = in.haveStick && !in.turnInPlace, now.stick = std::atan2(in.stickX, in.stickY);
            now.footed  = !ch::OffFeet() && !in.airborne;
            now.feet    = { at.x, at.y, at.z }, now.facing = actor.GetAngleZ();
            now.speed   = move::Current(snap) ? std::hypot(snap.state.vx, snap.state.vy) : 0.0f;
            if (auto* const cc = actor.GetCharController()) {
                ::hkVector4 v;
                reinterpret_cast<::bhkCharacterController*>(cc)->GetLinearVelocityImpl(v);
                now.going = { v(0) * ph::kHavokToGame, v(1) * ph::kHavokToGame, 0.0f };
            }
            now.walk = ch::speed::Standing(&actor, lc::Gait::Walk), now.run = ch::speed::Standing(&actor, lc::Gait::Run);
            now.hurry      = ch::sprint::Current(toggle) && toggle.wanted;
            const auto out = With([&](Hers& w) {
                const double t = Clock();
                now.dt         = static_cast<float>(std::clamp(t - w.ledAt, 0.0, 0.1));
                w.ledAt = t, w.pushing = now.pushing;
                return w.walk.Lead(now);
            });
            if (out.does == lc::WayWalk::Out::Does::Nothing) return;
            in.mode = move::Mode::Orient, in.haveTarget = false;
            in.carve = in.snap = in.slide = false, in.stickRate = 0.0f;
            in.haveStick = true, in.turnInPlace = out.does == lc::WayWalk::Out::Does::Turns;
            in.stickX = std::sin(out.heading), in.stickY = std::cos(out.heading);
            if (in.turnInPlace) return;
            in.gait        = out.runs ? lc::Gait::Run : lc::Gait::Walk;
            f.caps.forward = out.speed;
        }

        /// @note After the movement rules (100): what they allow her is what she is led at.
        [[maybe_unused]] const bool s_lead = ch::component::Register({ "Path walk", 200, &Leading, &Lead });

    }  // namespace

    void Begin()
    {
        With([](Hers& w) { w.walk.Begin(); });
    }

    void Prepare(const lc::ReachBody& body, lc::Hand turn)
    {
        With([&](Hers& w) {
            w.walk.Begin();
            w.walk.Rest();
            w.walk.Keep(true);
            w.body = body, w.turn = turn;
            ++w.prepared;
        });
    }

    void Arrive()
    {
        With([](Hers& w) { w.walk.Keep(false); });
    }

    void Hold(const lc::Stand& to)
    {
        With([&](Hers& w) { w.walk.Hold(to); });
    }

    void Rest()
    {
        With([](Hers& w) { w.walk.Rest(); });
    }

    void End()
    {
        With([](Hers& w) { w.walk.End(), w.body.reset(), w.turn = lc::Hand::None; });
    }

    Now State()
    {
        Hers&            w = W();
        std::scoped_lock lock(w.lock);
        Now              out;
        out.at = w.walk.State(), out.there = w.walk.There(), out.broke = w.walk.Broke(), out.why = w.walk.Why();
        out.pushing = w.pushing && Clock() - w.ledAt < 0.25;
        out.to = w.walk.To(), out.left = w.walk.Left(), out.turn = w.walk.Turn();
        return out;
    }

    bool Leads() { return g_leads.load(std::memory_order_acquire); }

    std::uint32_t Ask(RE::Actor& actor, const Wish& wish)
    {
        lc::StandAsk ask;
        ask.goal = wish.goal, ask.offset = wish.offset, ask.longest = wish.longest;
        ask.low = actor.AsActorState()->IsSneaking();
        return With([&](Hers& w) {
            const RE::NiPoint3 at = actor.GetPosition();
            if (w.body) ask.body = *w.body, ask.last = w.turn;
            else ask.body.feet = { at.x, at.y, at.z }, ask.body.facing = actor.GetAngleZ(), ask.body.top = at.z + actor.GetHeight();
            w.walk.Begin(wish.breaks);
            w.walk.Ask(std::move(ask));
            return w.walk.Turn();
        });
    }

    std::uint32_t Go(lc::StandWay way, bool breaks)
    {
        return With([&](Hers& w) {
            w.walk.Begin(breaks);
            w.walk.Go(std::move(way));
            return w.walk.Turn();
        });
    }

    std::uint32_t Prepared()
    {
        Hers&            w = W();
        std::scoped_lock lock(w.lock);
        return w.prepared;
    }

    lc::WayWalk::Told Tell(std::uint32_t turn)
    {
        return With([&](Hers& w) { return w.walk.Tell(turn); });
    }

    std::optional<std::vector<ph::Vec3>> Corners(std::uint32_t turn)
    {
        Hers&            w = W();
        std::scoped_lock lock(w.lock);
        if (w.walk.Turn() != turn || w.walk.State() != lc::WayWalk::At::Goes) return std::nullopt;
        return w.walk.Corners();
    }

    std::uint32_t Pin(const RE::Actor& actor, const ph::Vec3& at)
    {
        const RE::NiPoint3 feet = actor.GetPosition();
        const float        dx = at.x - feet.x, dy = at.y - feet.y;
        lc::Stand          here;
        here.feet = { feet.x, feet.y, feet.z };
        /// @note Right on top of it there is no way to face.
        here.facing = std::hypot(dx, dy) > 10.0f ? std::atan2(dx, dy) : actor.GetAngleZ();
        return With([&](Hers& w) { return w.walk.Pin(here) ? w.walk.Turn() : 0u; });
    }

    void Let(std::uint32_t turn)
    {
        With([&](Hers& w) {
            if (w.walk.Turn() == turn) w.walk.End();
        });
    }

    void Solve(const ch::Hull& hull)
    {
        if (!g_asks.load(std::memory_order_acquire) || !hull.valid || !hull.world || !hull.collidable) return;
        auto q = With([](Hers& w) { return w.walk.Take(); });
        if (!q) return;
        CB_ZONE(zone, "Path walk: find the way");
        constexpr float k     = ph::kHavokToGame;
        const float     sinks = q->ask.body.top - q->ask.body.feet.z;
        q->ask.body.feet      = { hull.cx * k, hull.cy * k, hull.feetZ * k };
        q->ask.body.top       = q->ask.body.feet.z + sinks;

        const platform::physics::GameWorld world(hull.world, kStandTag);
        const platform::physics::LiveShape live(hull.collidable);
        const float                        up = (hull.collidable->getTransform().getTranslation()(2) - hull.feetZ) * k;
        lc::StandWorld by{ world, ch::SceneryFilter(*hull.collidable), { ph::ShapeRef(ph::ShapeRef{}, &live), up, ch::ReadHullShape(hull).other }, {}, {} };
        /// @note Loose things (layer 4, the items themselves among them) are pushed aside and reached over: they are in no one's way.
        by.filter.ignoreLayers |= 1ull << 4;
        /// @note Without a navmesh under her she goes straight.
        const auto known = ch::nodes::Known();
        if (const auto* nav = known ? FloorOf(*known) : nullptr) {
            by.nearest = [nav](const ph::Vec3& at, const ph::Vec3& reach) { return nav->Nearest(at, reach); };
            by.path    = [nav](const ph::Vec3& from, const ph::Vec3& to, bool low) {
                hky::nav::PathResult found = OnFoot(*nav, from, to, low);
                return found.complete ? std::move(found.corners) : std::vector<ph::Vec3>{};
            };
        }

        lc::StandWay way   = lc::FindStandWay(q->ask, by);
        static int   lines = 0;
        if (lines++ < 200) {
            const char* mesh = way.mesh ? "" : " (no navmesh here)";
            if (way.stand)
                LOG_INFO("path walk: takes it {:.0f} up with the {} hand from ({:.0f}, {:.0f}, {:.0f}){}, {} corners{}", way.stand->high, lc::Name(way.stand->hand), way.stand->feet.x,
                         way.stand->feet.y, way.stand->feet.z, way.stand->here ? ", where she is" : "", way.corners.size(), mesh);
            else LOG_INFO("path walk: nowhere to take it from: {}{}", way.why, mesh);
        }
        With([&](Hers& w) { w.walk.Answer(q->turn, std::move(way)); });
    }

    namespace {

        using CheckSupport = platform::hooks::Override<&::bhkCharProxyController::CheckSupportImpl>;

        /// @brief Her physics step: once a step, inside UpdatePhysics, where the world may be asked.
        /// @note  Its own subscription, so that the way is found whatever else of hers is on.
        void OnCheckSupport(CheckSupport::Next next, ::bhkCharacterController* self)
        {
            next(self);
            if (!g_asks.load(std::memory_order_acquire) || !self) return;
            /// @note Not while she rides: her own body is not the one that walks then.
            if (ch::IsManaged(*self) && ch::IsPlayer(self) && ch::IsControlled(self)) Solve(ch::GetHull(*self));
        }

        [[maybe_unused]] const bool s_solve = CheckSupport::Subscribe(&OnCheckSupport, platform::hooks::Priority::First, "PathWalk");

    }  // namespace

}  // namespace CB::feature::path::walk
