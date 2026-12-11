#include "PCH.h"

#include "CharAffordance.h"
#include "CharGraph.h"
#include "CharLaunch.h"

#include <Physics/Collide/Agent/Collidable/hkpCollidable.h>

#include <core/debug/Settings.h>
#include <platform/game/Movement.h>
#include <platform/hooks/Override.h>
#include <platform/physics/GameWorld.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <mutex>

namespace CB::feature::controller::affordance {

    namespace {
        namespace ph = hky::physics;
        namespace lc = hky::locomotion;

        platform::physics::QueryTag kSurveyTag{ "char.affordance.survey" };

        /// @brief A leg shorter than this (game units) is standing still: the reach fan is checked instead.
        constexpr float kMinLeg = 4.0f;
        /// @brief The reach fan's directions off the facing, radians, in turn: the facing itself every other step.
        constexpr float kFan[] = { 0.0f, 0.5236f, 0.0f, -0.5236f, 0.0f, 1.0472f, 0.0f, -1.0472f, 0.0f, 1.5708f, 0.0f, -1.5708f };
        constexpr int   kFanSize = static_cast<int>(sizeof(kFan) / sizeof(kFan[0]));

        struct Ring {
            std::mutex         lock;
            lc::AffordanceRing ring;
            int                leg = 0;
            int                fan = 0;
        };

        Ring& R()
        {
            static Ring r;
            return r;
        }

        double Now() { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); }

        /// @brief The ring as the HUD draws it (Havok units), each record's age against the ring's ttl.
        void Paint(const lc::AffordanceRing& ring, double now)
        {
            constexpr float  k = ph::kHavokToGame;
            hud::Affordances out;
            for (const lc::Affordance& a : ring.Records()) {
                if (out.count >= hud::Affordances::kMax) break;
                hud::Affordances::Edge& e = out.edges[static_cast<std::size_t>(out.count++)];
                e.from   = { a.from.x / k, a.from.y / k, a.from.z / k };
                e.to     = { a.to.x / k, a.to.y / k, a.to.z / k };
                e.normal = { a.normal.x, a.normal.y, 0.0f };
                e.depth  = a.depth / k;
                e.height = a.height / k;
                e.fence  = a.kind == lc::AffordanceKind::Fence;
                e.fresh  = std::clamp(1.0f - static_cast<float>((now - a.confirmedAt) / lc::RingTunables{}.ttl), 0.0f, 1.0f);
            }
            hud::Publish(out);
        }
    }

    namespace {
        std::atomic<bool>& OwnFlag()
        {
            static std::atomic<bool> on{ core::debug::FlagOn("char_affordances") };
            return on;
        }
        std::atomic<bool>& PaintFlag()
        {
            static std::atomic<bool> on{ core::debug::FlagOn("char_debug_affordances") };
            return on;
        }
    }

    bool OwnOn() { return OwnFlag().load(std::memory_order_relaxed); }
    bool On() { return OwnOn() || launch::On(); }

    void SetOn(bool on)
    {
        if (OwnFlag().exchange(on, std::memory_order_relaxed) == on) return;
        core::debug::SetValue("Character", "bAffordances", on ? "true" : "false");
        LOG_INFO("config: the affordance ring is {}", on ? "on" : "off");
        if (!On()) {
            std::scoped_lock lock(R().lock);
            R().ring.Clear();
        }
    }

    bool PaintOn() { return PaintFlag().load(std::memory_order_relaxed); }

    void SetPaint(bool on)
    {
        if (PaintFlag().exchange(on, std::memory_order_relaxed) == on) return;
        core::debug::SetValue("Character", "bDebugAffordances", on ? "true" : "false");
        LOG_INFO("config: affordance painting is {}", on ? "on" : "off");
    }

    lc::TraversalResult Check(const Hull& hull, float x, float y, float z, float heading, float speed, float reach, bool measureEdge)
    {
        if (!hull.valid || !hull.world || !hull.collidable) return {};
        constexpr float                    k = ph::kHavokToGame;
        const platform::physics::GameWorld game(hull.world, kSurveyTag);
        const platform::physics::LiveShape live(hull.collidable);
        lc::TraversalQuery                 q;
        q.world         = &game;
        q.filter.native = hull.collidable->getCollisionFilterInfo();
        /// @note The live shape sits on the stack, shared through an aliasing pointer that owns nothing.
        q.hull         = ph::ShapeRef(ph::ShapeRef{}, &live);
        q.hullOffset   = (hull.collidable->getTransform().getTranslation()(2) - hull.feetZ) * k;
        q.radius       = hull.radius * k;
        q.feetX        = x;
        q.feetY        = y;
        q.feetZ        = z;
        q.heading      = heading;
        q.forwardSpeed = speed;
        q.measureEdge  = measureEdge;
        q.t.sweepMax     = (std::max)(q.t.sweepMin, reach);
        q.t.sweepAtSpeed = (std::max)(speed, 1.0f);
        return lc::CheckTraversal(q);
    }

    void Survey(const Hull& hull, const hud::Point* path, int count, float legSeconds, float facing)
    {
        if (!hull.valid || count <= 0) return;
        constexpr float k   = ph::kHavokToGame;
        Ring&           r   = R();
        const double    now = Now();
        int             leg, fan;
        {
            std::scoped_lock lock(r.lock);
            leg   = r.leg;
            r.leg = (r.leg + 1) % count;
            fan   = r.fan;
        }
        /// @note Leg 0 runs from the feet to the path's first point; leg i from point i-1 to point i.
        const hud::Point a = leg == 0 ? hud::Point{ hull.cx, hull.cy, hull.feetZ } : path[leg - 1];
        const hud::Point b = path[leg];
        const float      dx = (b.x - a.x) * k, dy = (b.y - a.y) * k, len = std::hypot(dx, dy);
        lc::TraversalResult found;
        bool                reached = false;
        if (len >= kMinLeg) {
            found = Check(hull, a.x * k, a.y * k, a.z * k, std::atan2(dx, dy), len / legSeconds, len + hull.radius * k, true);
        } else {
            /// @note The reach fan: the sweep's length is kReach, so its speed is given as that much a second.
            found   = Check(hull, hull.cx * k, hull.cy * k, hull.feetZ * k, facing + kFan[fan], kReach, kReach, true);
            reached = true;
        }
        std::scoped_lock lock(r.lock);
        if (reached) r.fan = (r.fan + 1) % kFanSize;
        if (found.found) r.ring.Note(lc::FromTraversal(found, a.z * k, now), now);
        r.ring.Expire({ hull.cx * k, hull.cy * k, hull.feetZ * k }, now);
        if (hud::On() && PaintOn()) Paint(r.ring, now);
    }

    bool InReach(const Hull& hull, float facing, lc::Affordance& out, float& distance)
    {
        if (!hull.valid) return false;
        constexpr float  k = ph::kHavokToGame;
        Ring&            r = R();
        std::scoped_lock lock(r.lock);
        const lc::Affordance* a = r.ring.InReach({ hull.cx * k, hull.cy * k, hull.feetZ * k }, facing, kReach, 0.7854f, distance);
        if (!a) return false;
        out = *a;
        return true;
    }

    namespace {
        namespace game = CB::platform::game;
        using Frame    = platform::hooks::Override<&game::MovementControllerNPC_ComputeFrameMovement>;

        RE::Actor* PlayerOf(RE::MovementControllerNPC* controller)
        {
            auto* player = RE::PlayerCharacter::GetSingleton();
            if (!player) return nullptr;
            const auto& mc = player->GetActorRuntimeData().movementController;
            return mc && static_cast<void*>(mc.get()) == controller ? player : nullptr;
        }

        /// @brief The player's hand hold, written to the graph after the frame's movement.
        void OnFrame(Frame::Next next, RE::MovementControllerNPC* controller, float deltaTime, game::MovementFrame* out)
        {
            next(controller, deltaTime, out);
            RE::Actor* player = out ? PlayerOf(controller) : nullptr;
            if (!player) return;
            static bool    had   = false;
            bool           have  = false;
            ph::Vec3       hold{}, normal{};
            float          distance = 0.0f;
            if (On()) {
                const RE::NiPoint3 at = player->GetPosition();
                Ring&              r  = R();
                std::scoped_lock   lock(r.lock);
                if (const lc::Affordance* a = r.ring.InReach({ at.x, at.y, at.z }, player->GetAngleZ(), kReach, 0.7854f, distance)) {
                    have   = true;
                    hold   = lc::HoldPoint(*a, { at.x, at.y, at.z });
                    normal = a->normal;
                }
            }
            if (have || had) SetGraphBool(player, "TR_HasHandHold", have);
            had = have;
            if (!have) return;
            SetGraphPoint(player, "TR_HandHold", RE::NiPoint3{ hold.x, hold.y, hold.z });
            SetGraphPoint(player, "TR_HandHoldNormal", RE::NiPoint3{ normal.x, normal.y, 0.0f });
            SetGraphFloat(player, "TR_HandHoldDistance", distance);
        }

        [[maybe_unused]] const bool s_subscribed = Frame::Subscribe(&OnFrame, platform::hooks::Priority::Normal, "CharAffordance");
    }

    void Note(const lc::TraversalResult& found, float floorZ)
    {
        if (!found.found) return;
        Ring&            r   = R();
        const double     now = Now();
        std::scoped_lock lock(r.lock);
        r.ring.Note(lc::FromTraversal(found, floorZ, now), now);
    }

}  // namespace CB::feature::controller::affordance
