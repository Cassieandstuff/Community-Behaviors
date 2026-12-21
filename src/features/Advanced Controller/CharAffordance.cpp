#include "PCH.h"

#include "CharAffordance.h"
#include "CharFacing.h"
#include "CharGraph.h"
#include "CharLaunch.h"
#include "CharMeshEdges.h"
#include "CharRail.h"
#include "CharSpots.h"

#include <Physics/Collide/Agent/Collidable/hkpCollidable.h>

#include <core/debug/Settings.h>
#include <platform/hooks/Override.h>
#include <platform/physics/GameWorld.h>

#include <hky/locomotion/Places.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <mutex>
#include <utility>

namespace CB::feature::controller::affordance {

    namespace {
        namespace ph = hky::physics;
        namespace lc = hky::locomotion;

        platform::physics::QueryTag kSurveyTag{ "char.affordance.survey" };
        platform::physics::QueryTag kGrowTag{ "char.affordance.grow" };
        platform::physics::QueryTag kPlaceTag{ "char.affordance.place" };
        /// @brief How far Query looks out for tops (game units): a little past a sprint's step (some 525).
        constexpr float kLookReach = 620.0f;   ///< ... and kLookFar with her leap's reach at its most (2)
        constexpr float kLookFar   = 960.0f;

        /// @brief A leg shorter than this (game units) is standing still: the reach fan is checked instead.
        constexpr float kMinLeg = 4.0f;
        /// @brief The reach fan's directions off the facing, radians, in turn: the facing itself every other step.
        constexpr float kFan[] = { 0.0f, 0.5236f, 0.0f, -0.5236f, 0.0f, 1.0472f, 0.0f, -1.0472f, 0.0f, 1.5708f, 0.0f, -1.5708f };
        constexpr int   kFanSize = static_cast<int>(sizeof(kFan) / sizeof(kFan[0]));
        /// @brief Points an edge is followed by each step: up to some twenty rays a point where it ends or steps, four or five else.
        constexpr int   kGrowSteps = 3;

        struct Ring {
            std::mutex         lock;
            /// @brief Skyrim's terrain and ground layers: where she walks already (RingTunables::groundLayers).
            lc::AffordanceRing ring{ [] {
                lc::RingTunables t;
                t.groundLayers = 1ull << 13 | 1ull << 17;
                return t;
            }() };
            int                leg = 0;
            int                fan = 0;
            bool               beside = false;   ///< the fan's turn, not the path's
            int                look = 0;         ///< Query: which way to look out next
            bool               asking = false;   ///< Query: the shape and the query's turn, not the look's
            lc::Place          last;             ///< Query: its last pick
            lc::MoveKind       lastMove = lc::MoveKind::Stay;
        };

        Ring& R()
        {
            static Ring r;
            return r;
        }

        double Now() { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); }

        /// @brief Lends the ring a foot for a scope: it is wrapped over her live collidable, which is only good for this step.
        struct WithFoot {
            WithFoot(lc::AffordanceRing& ring, const platform::physics::LiveShape& foot) : m_ring(ring)
            {
                if (foot.Shape()) m_ring.SetFoot(ph::ShapeRef(ph::ShapeRef{}, &foot));
            }
            ~WithFoot() { m_ring.SetFoot(nullptr); }
            WithFoot(const WithFoot&)            = delete;
            WithFoot& operator=(const WithFoot&) = delete;

        private:
            lc::AffordanceRing& m_ring;
        };

        /// @brief The ring as the HUD draws it (Havok units), each record's age against the ring's ttl.
        void Paint(const lc::AffordanceRing& ring, double now)
        {
            constexpr float  k = ph::kHavokToGame;
            hud::Affordances out;
            for (const lc::Affordance& a : ring.Records()) {
                if (out.count >= hud::Affordances::kMax) break;
                hud::Affordances::Edge& e = out.edges[static_cast<std::size_t>(out.count++)];
                e.first = out.pointCount;
                for (const lc::EdgePoint& p : a.edge) {
                    if (out.pointCount >= hud::Affordances::kMaxPoints) break;
                    out.points[static_cast<std::size_t>(out.pointCount++)] = { { p.at.x / k, p.at.y / k, p.at.z / k }, { p.normal.x, p.normal.y, 0.0f }, p.gap };
                }
                e.count    = out.pointCount - e.first;
                e.fromEnds = a.fromEnds, e.toEnds = a.toEnds;
                e.depth  = a.depth / k;
                e.height = a.height / k;
                e.fence  = a.kind == lc::AffordanceKind::Fence;
                e.fresh  = std::clamp(1.0f - static_cast<float>((now - a.confirmedAt) / lc::RingTunables{}.ttl), 0.0f, 1.0f);
            }
            for (const lc::Post& p : ring.Posts()) {
                if (out.postCount >= hud::Affordances::kMax) break;
                out.posts[static_cast<std::size_t>(out.postCount++)] = { p.at.x / k, p.at.y / k, p.at.z / k };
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
    bool On() { return OwnOn() || launch::On() || rail::On(); }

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
        q.filter        = SceneryFilter(*hull.collidable);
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
        bool            beside;
        {
            std::scoped_lock lock(r.lock);
            beside   = r.beside;
            r.beside = !r.beside;
            leg      = r.leg;
            if (!beside) r.leg = (r.leg + 1) % count;
            fan = r.fan;
        }
        /// @note Leg 0 runs from the feet to the path's first point; leg i from point i-1 to point i.
        const hud::Point a = leg == 0 ? hud::Point{ hull.cx, hull.cy, hull.feetZ } : path[leg - 1];
        const hud::Point b = path[leg];
        const float      dx = (b.x - a.x) * k, dy = (b.y - a.y) * k, len = std::hypot(dx, dy);
        lc::TraversalResult found;
        bool                reached = false;
        if (len >= kMinLeg && !beside) {
            found = Check(hull, a.x * k, a.y * k, a.z * k, std::atan2(dx, dy), len / legSeconds, len + hull.radius * k, false);
        } else {
            /// @note The reach fan: the sweep's length is kSurveyReach, so its speed is given as that much a second.
            found   = Check(hull, hull.cx * k, hull.cy * k, hull.feetZ * k, facing + kFan[fan], kSurveyReach, kSurveyReach, false);
            reached = true;
        }
        std::scoped_lock lock(r.lock);
        if (reached) r.fan = (r.fan + 1) % kFanSize;
        const ph::Vec3 feet{ hull.cx * k, hull.cy * k, hull.feetZ * k };
        r.ring.Expire(feet, now);
        if (hull.world && hull.collidable) {
            const platform::physics::GameWorld game(hull.world, kGrowTag);
            const ph::QueryFilter              filter = SceneryFilter(*hull.collidable);
            const platform::physics::LiveShape sole(hull.collidable, platform::physics::FootShape());
            const WithFoot                     foot(r.ring, sole);
            const bool worth = !found.edge.empty() && r.ring.Worth(game, filter, found.edge.front(), now);
            if (found.found && worth) r.ring.Note(lc::FromTraversal(found, (reached ? hull.feetZ : a.z) * k, now), now);
            if (found.post && worth) r.ring.NotePost(game, filter, found.edge.front(), now);
            r.ring.Grow(lc::EdgeTracer(game, filter), feet, kGrowSteps);
        }
        if (hud::On() && PaintOn()) Paint(r.ring, now);
    }

    void Query(const Hull& hull, const Wish& wish, float facing)
    {
        const bool draw = hud::On() && PaintOn();
        if (!hull.valid || !hull.world || !hull.collidable || (!draw && !rail::On())) return;
        constexpr float                    k = ph::kHavokToGame;
        const platform::physics::GameWorld game(hull.world, kPlaceTag);
        const ph::QueryFilter              filter = SceneryFilter(*hull.collidable);
        const lc::EdgeTracer tracer(game, filter);
        const ph::Vec3       body{ hull.cx * k, hull.cy * k, hull.feetZ * k };
        const double         now = Now();
        Ring&                r   = R();
        /// @note On a rail the stick is asked for as she holds it: the model's is turned along the rail (rail::Steer).
        rail::Grow(hull);
        lc::Rail   track;
        const bool on     = rail::Current(track);
        Wish       ask    = wish;
        if (on) rail::Stick(ask.pushing, ask.stick);
        /// @note With room across it a rail is asked about as the ground it is: its sides are cliffs like any other.
        const bool riding = on && !rail::Roomy();
        /// @note How far one step of hers reaches: the speed the stick asks for, whatever she really goes.
        FrameSpeed pace;
        if (CurrentSpeed(pace)) rail::SetPace(pace.full);
        /// @note In the air toward a foothold, all is asked from there: the step after it is known before she comes down.
        rail::Flight flight;
        const bool   flying = !on && rail::Flying(flight);
        if (flying) rail::Stick(ask.pushing, ask.stick);
        const ph::Vec3 feet = flying ? flight.to : body;
        std::scoped_lock lock(r.lock);
        const platform::physics::LiveShape sole(hull.collidable, platform::physics::FootShape());
        const WithFoot                     foot(r.ring, sole);
        r.asking = !r.asking;
        if (!r.asking) {
            /// @note Round the stick (or the facing, at rest), the middle of it most often.
            /// @note A post some steps off is a degree or two wide, so the looks must not fall on the same few lines: they step round by the
            ///       golden ratio, half of them within 20 deg and the rest out to 50, and no line is looked along twice for long.
            constexpr int   kLooks = 4;
            constexpr float kGolden = 0.61803399f, kNarrow = 0.35f, kWide = 0.87f;
            const float            toward  = ask.pushing ? ask.stick : facing;
            for (int i = 0; i < kLooks; ++i) {
                r.look = (r.look + 1) % 4096;
                const float at = std::fmod(static_cast<float>(r.look) * kGolden, 1.0f) * 2.0f - 1.0f;
                r.ring.Look(game, filter, tracer, feet, toward + at * (r.look % 2 ? kNarrow : kWide), kLookReach + (kLookFar - kLookReach) * (rail::LeapReach() - 1.0f), now);
            }
            return;
        }
        lc::Footing under;
        under.at = feet;
        if (!riding && !flying) {
            under = lc::ReadFooting(game, filter, feet);
            rail::NoteFooting(under);
            r.ring.Hold(game, filter, tracer, under, now);
        }
        lc::PlaceQuery q;
        q.feet = feet, q.footing = &under, q.rail = flying ? &flight.rail : riding ? &track : nullptr, q.facing = facing;
        q.tilt = rail::LookTilt();
        q.pushing = ask.pushing, q.stick = ask.stick, q.velX = ask.vx, q.velY = ask.vy;
        /// @note Never the sprint state (the user's, 2026-12-21): with it the query let a sprint leap, go off an edge, stride, vault and climb with no
        ///       press. What goes with no press now is what the stick has been held at (CharIntent.h), at any gait; how far a step reaches is her pace.
        q.sprint = false;
        q.pace = flying ? flight.pace : pace.full;
        q.last = r.last, q.lastMove = r.lastMove;
        /// @note Her own hull, floating as it does: what does not fit it on the way to a place, or there, rules the place out.
        const platform::physics::LiveShape shape(hull.collidable);
        q.body   = ph::ShapeRef(ph::ShapeRef{}, &shape);
        q.bodyUp = (hull.collidable->getTransform().getTranslation()(2) - hull.feetZ) * k;
        lc::LaunchTunables launch = rail::On() ? rail::Launch() : lc::LaunchTunables{};
        launch.radius = hull.radius * k;
        const lc::PlaceAnswer a = lc::FindPlace(game, filter, r.ring, q, launch, rail::Rules());
        if (rail::On()) rail::Answer(a);
        spots::Asked(q, launch, a);
        r.last = a.place, r.lastMove = a.move;
        if (!draw) return;

        const auto  at = [](const ph::Vec3& p) { return hud::Point{ p.x / k, p.y / k, p.z / k }; };
        hud::Places p;
        p.footing = !on ? lc::Name(under.kind) : !riding ? "wide beam" : track.points.size() > 1 ? "beam" : "post";
        p.tilt    = q.tilt;
        if (!rail::SteppingOff(p.confirm, p.confirmNeeds, p.confirmDrop)) p.confirm = -1.0f;
        if (on) {
            for (const lc::RailPoint& on : track.points) {
                if (p.railCount >= hud::Places::kRail) break;
                p.rail[static_cast<std::size_t>(p.railCount++)] = at(on.at);
            }
            p.railFrom = lc::Name(track.from), p.railTo = lc::Name(track.to);
            p.railLength = lc::RailLength(track);
        }
        p.at      = at(under.at);
        for (const lc::Way& w : under.ways) {
            if (p.wayCount >= hud::Places::kWays) break;
            p.ways[static_cast<std::size_t>(p.wayCount++)] = { at(w.at), w.end == lc::WayEnd::Drop, w.end == lc::WayEnd::Wall };
        }
        p.move  = lc::Name(a.move);
        p.place = lc::Name(a.place.kind);
        p.moves = a.move != lc::MoveKind::Stay && a.move != lc::MoveKind::Walk;
        p.needsJump = a.needsJump, p.atEnd = a.atEnd, p.nowhere = a.move == lc::MoveKind::Off;
        p.from = at(a.from), p.to = at(a.place.at);
        p.distance = std::hypot(a.place.at.x - a.from.x, a.place.at.y - a.from.y);
        p.rise     = a.place.at.z - a.from.z;
        p.height = lc::Name(a.height), p.facing = a.facing, p.frontRise = a.rise, p.hands = a.hands, p.sprint = q.sprint;
        /// @note Highest first, and the pick always: the last place is kept for it.
        bool havePick = false;
        for (const lc::PlaceOption& o : a.considered) {
            if (p.optionCount >= hud::Places::kOptions - (havePick || o.picked ? 0 : 1)) continue;
            havePick                = havePick || o.picked;
            hud::Places::Option& h = p.options[static_cast<std::size_t>(p.optionCount++)];
            h.move = lc::Name(o.move), h.why = o.why, h.score = o.score, h.possible = o.possible, h.picked = o.picked;
            const bool  flies = o.move == lc::MoveKind::Leap || o.move == lc::MoveKind::Off, walks = o.move == lc::MoveKind::Walk;
            const float dx = o.place.at.x - o.from.x, dy = o.place.at.y - o.from.y, rise = o.place.at.z - o.from.z;
            for (int i = 0; i < hud::Places::kArc; ++i) {
                const float t = static_cast<float>(i) / static_cast<float>(hud::Places::kArc - 1);
                /// @note A climb or a vault has no arc of its own yet: up and over, for show. Going on is level, off the floor.
                const float z = walks ? 4.0f
                              : flies ? lc::ArcHeight(o.vz, o.airTime * t, launch)
                                      : rise * t + 4.0f * t * (1.0f - t) * (std::max)(30.0f, 90.0f - 0.5f * std::fabs(rise));
                h.arc[static_cast<std::size_t>(i)] = at({ o.from.x + dx * t, o.from.y + dy * t, o.from.z + z });
            }
        }
        hud::Publish(p);
    }

    bool InReach(const Hull& hull, float facing, float reach, lc::Affordance& out, float& distance, lc::EdgeSpot& spot)
    {
        if (!hull.valid) return false;
        constexpr float  k = ph::kHavokToGame;
        Ring&            r = R();
        std::scoped_lock lock(r.lock);
        const lc::Affordance* a = r.ring.InReach({ hull.cx * k, hull.cy * k, hull.feetZ * k }, facing, reach, 0.7854f, distance, &spot);
        if (!a) return false;
        out = *a;
        return true;
    }

    void HandHolds(const lc::HandBody& body, float inset, const lc::HandTunables& t, std::vector<lc::HandHold>& out)
    {
        if (!On()) return;
        Ring&            r = R();
        std::scoped_lock lock(r.lock);
        lc::HoldsOf(r.ring, body, inset, out, t);
    }

    void LookAtMesh(const Hull& hull)
    {
        if (!mesh::On() && !spots::On()) return;
        std::vector<std::vector<lc::EdgePoint>> edges;
        std::vector<lc::Post>                   posts;
        {
            Ring&            r = R();
            std::scoped_lock lock(r.lock);
            for (const lc::Affordance& a : r.ring.Records()) edges.push_back(a.edge);
            posts.assign(r.ring.Posts().begin(), r.ring.Posts().end());
        }
        const std::vector<std::span<const lc::EdgePoint>> views(edges.begin(), edges.end());
        mesh::Look(hull, views);
        spots::Look(hull, mesh::Lips(), posts);
    }

    float HoldWeight(float distance) { return std::clamp((50.0f - distance) / 24.0f, 0.0f, 1.0f); }

    void Note(const Hull& hull, const lc::TraversalResult& found, float floorZ)
    {
        if (!found.found || found.edge.empty() || !hull.valid || !hull.world || !hull.collidable) return;
        Ring&            r   = R();
        const double     now = Now();
        std::scoped_lock lock(r.lock);
        const platform::physics::GameWorld game(hull.world, kGrowTag);
        const platform::physics::LiveShape sole(hull.collidable, platform::physics::FootShape());
        const WithFoot                     foot(r.ring, sole);
        if (r.ring.Worth(game, SceneryFilter(*hull.collidable), found.edge.front(), now)) r.ring.Note(lc::FromTraversal(found, floorZ, now), now);
    }

}  // namespace CB::feature::controller::affordance
