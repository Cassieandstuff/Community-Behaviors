#include "PCH.h"

#include "CharSpots.h"
#include "CharDebugHud.h"
#include "CharRail.h"

#include <hky/locomotion/Spots.h>

#include <platform/physics/GameWorld.h>

#include <Physics/Collide/Agent/Collidable/hkpCollidable.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <mutex>
#include <optional>
#include <utility>
#include <vector>

namespace CB::feature::controller::spots {

    namespace {
        namespace ph = hky::physics;
        namespace lc = hky::locomotion;

        platform::physics::QueryTag kTryTag{ "char.spots.try" };

        constexpr float  k        = ph::kHavokToGame;
        constexpr int    kTries   = 4;       ///< spots she is tried on each step, some 15 us each
        constexpr double kEvery   = 0.25;    ///< seconds between two readings of the edges into spots
        constexpr float  kShow    = 300.0f;  ///< how far off a spot's whole body is drawn (game units); its ring is drawn as far as edges are read
        constexpr double kFresh   = 0.3;     ///< seconds the place query's answer stands for where she can go now

        std::atomic<bool> g_on{ false };

        double Now() { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
        float  Run2(const ph::Vec3& a, const ph::Vec3& b) { return std::hypot(b.x - a.x, b.y - a.y); }

        struct Leap {
            const char* what = "";
            ph::Vec3    to;
        };

        struct State {
            std::mutex         lock;
            lc::SpotField      field;
            double             readAt = -1.0e9, toldAt = -1.0e9;
            int                left = 0;
            /// @brief Her body as the field knows it: its origin over her feet and its height. A new one is taken up only once it has lasted,
            ///        so a landing's dip does not throw away all that is known.
            /// @note  Not its width, which is its box's and changes as she turns: by it, all was forgotten once a second (2026-12-13).
            float              up = 0.0f, tall = 0.0f;
            double             otherSince = -1.0;
            /// @brief The last query, its footing copied (it points into the asker's step).
            std::optional<lc::PlaceQuery> asked;
            lc::Footing                   under;
            bool                          riding = false;
            lc::LaunchTunables            launch;
            lc::PlaceAnswer               answer;
            double                        askedAt = -1.0e9;
            /// @brief The proof.
            std::optional<Leap> leap;
            std::vector<float>  off;        ///< every landing's distance from where it was meant, sorted
            int                 wrongRed = 0;
            std::vector<ph::Vec3> redStood;  ///< red spots she has stood on, each told once
        };
        State& S()
        {
            static State s;
            return s;
        }

        hud::Point At(const ph::Vec3& p) { return { p.x / k, p.y / k, p.z / k }; }

        const char* Name(lc::SpotFit f) { return f == lc::SpotFit::Fits ? "she fits there" : f == lc::SpotFit::Blocked ? "it was red" : "not tried"; }

        /// @brief Takes up her body as it is now; false while there is none to try.
        bool TakeBody(State& s, const Hull& hull, double now)
        {
            const HullShape shape = ReadHullShape(hull);
            const float     up = (hull.collidable->getTransform().getTranslation()(2) - hull.feetZ) * k, tall = (shape.max[2] - hull.feetZ) * k;
            const bool      same = std::fabs(up - s.up) < 4.0f && std::fabs(tall - s.tall) < 6.0f;
            if (same) {
                s.otherSince = -1.0;
            } else if (s.tall <= 0.0f || (s.otherSince >= 0.0 && now - s.otherSince > 0.5)) {
                s.up = up, s.tall = tall, s.otherSince = -1.0;
                s.field.Forget(), s.readAt = -1.0e9;
                LOG_INFO("spots: her body's top is {:.0f} over her feet and its origin {:.0f}{}", tall, up, shape.other ? ", with corners" : "");
            } else if (s.otherSince < 0.0) {
                s.otherSince = now;
            }
            return s.tall > 0.0f;
        }

        using Kind = hud::Spots::Kind;

        /// @brief What the place query would do, as bodies at the far end of each: the pick, what else it could, and what it could not.
        void FromAnswer(const State& s, hud::Spots& out, std::vector<ph::Vec3>& shown)
        {
            for (const lc::PlaceOption& o : s.answer.considered) {
                if (o.move == lc::MoveKind::Walk || o.move == lc::MoveKind::Stay || out.bodies.size() >= 12) continue;
                hud::Spots::Body b;
                b.at   = At(o.place.at);
                b.move = lc::Name(o.move);
                b.kind = o.picked ? Kind::Pick : o.possible ? Kind::Now : Kind::Later;
                b.why  = o.possible ? "" : o.why;
                const bool body = !o.possible && (std::strcmp(o.why, "she would not fit") == 0 || std::strcmp(o.why, "something in the way") == 0);
                if (body) {
                    const lc::Spot* there = s.field.Find(o.place.at, 16.0f);
                    b.kind                = Kind::Red;
                    if (there && there->fit == lc::SpotFit::Blocked) b.why = there->why, b.hit = At(there->hit), b.touched = true, b.hitUp = there->hit.z - there->at.z;
                    else b.why = there && there->fit == lc::SpotFit::Fits ? "she fits, but not on the way there" : "no room there, or on the way";
                }
                out.bodies.push_back(b);
                shown.push_back(o.place.at);
            }
        }
    }

    bool On() { return g_on.load(std::memory_order_relaxed); }
    void SetOn(bool on)
    {
        if (g_on.exchange(on, std::memory_order_relaxed) != on) LOG_INFO("config: the spot test view is {} for this session", on ? "on" : "off");
    }

    void Asked(const lc::PlaceQuery& q, const lc::LaunchTunables& launch, const lc::PlaceAnswer& a)
    {
        if (!On()) return;
        State&           s = S();
        std::scoped_lock lock(s.lock);
        s.under = q.footing ? *q.footing : lc::Footing{};
        s.riding = q.rail != nullptr;
        s.asked = q;
        /// @note What it points at is the asker's, and gone after its step.
        s.asked->footing = nullptr, s.asked->rail = nullptr, s.asked->body.reset();
        s.launch = launch, s.answer = a, s.askedAt = Now();
    }

    void Look(const Hull& hull, std::span<const lc::MeshLips::Spot> lips, std::span<const lc::Post> posts)
    {
        if (!On() || !hud::On() || !hull.valid || !hull.world || !hull.collidable) return;
        State&           s   = S();
        const double     now = Now();
        const ph::Vec3   feet{ hull.cx * k, hull.cy * k, hull.feetZ * k };
        std::scoped_lock lock(s.lock);
        if (!TakeBody(s, hull, now)) return;
        if (now - s.readAt > kEvery) s.field.Set(lips, posts), s.readAt = now;

        const platform::physics::GameWorld world(hull.world, kTryTag);
        const platform::physics::LiveShape live(hull.collidable);
        const HullShape                    shape = ReadHullShape(hull);
        const lc::SpotBody                 body{ ph::ShapeRef(ph::ShapeRef{}, &live), s.up, shape.other };
        s.left = s.field.Try(world, SceneryFilter(*hull.collidable), body, feet, kTries, now);

        /// @note Through a lock-held copy of the query: its footing is this state's own.
        std::optional<lc::PlaceQuery> q;
        static const lc::Rail         kSome;
        if (s.asked && now - s.askedAt < kFresh) {
            q          = s.asked;
            q->feet    = feet;
            q->footing = &s.under;
            q->rail    = s.riding ? &kSome : nullptr;
        }

        hud::Spots            out;
        std::vector<ph::Vec3> shown;
        if (q) FromAnswer(s, out, shown);

        const float heading = q ? (q->pushing ? q->stick : q->facing) : 0.0f;
        struct Near {
            float             cost;
            const lc::Spot*   spot;
            lc::SpotReach     reach;
        };
        std::vector<Near> close;
        for (const lc::Spot& spot : s.field.Spots()) {
            const bool fits = spot.fit == lc::SpotFit::Fits;
            lc::SpotReach reach;
            if (fits && q) reach = lc::ReachOf(*q, spot.at, s.launch, rail::Rules());
            out.total++, out.fits += fits, out.red += spot.fit == lc::SpotFit::Blocked;
            out.rings.push_back({ At(spot.at), spot.fit == lc::SpotFit::Unknown ? Kind::Waiting : !fits ? Kind::Red : reach.now ? Kind::Now : Kind::Later });
            const float d = Run2(spot.at, feet);
            if (spot.fit == lc::SpotFit::Unknown || d > kShow || d < 24.0f) continue;
            /// @note What is ahead of her counts as nearer than what is behind.
            const float off = std::fabs(std::remainder(std::atan2(spot.at.x - feet.x, spot.at.y - feet.y) - heading, 6.2831853f));
            close.push_back({ (d + 0.5f * std::fabs(spot.at.z - feet.z)) * (1.0f + off), &spot, reach });
        }
        std::sort(close.begin(), close.end(), [](const Near& a, const Near& b) { return a.cost < b.cost; });
        int now_ = 0, later = 0, red = 0;
        for (const Near& n : close) {
            const bool blocked = n.spot->fit == lc::SpotFit::Blocked;
            int&       count   = blocked ? red : n.reach.now ? now_ : later;
            if (count >= (blocked ? 10 : n.reach.now ? 8 : 3)) continue;
            if (std::any_of(shown.begin(), shown.end(), [&](const ph::Vec3& p) { return Run2(p, n.spot->at) < 30.0f && std::fabs(p.z - n.spot->at.z) < 30.0f; })) continue;
            ++count;
            hud::Spots::Body b;
            b.at   = At(n.spot->at);
            b.kind = blocked ? Kind::Red : n.reach.now ? Kind::Now : Kind::Later;
            b.why  = blocked ? n.spot->why : n.reach.why;
            b.move = blocked ? "" : lc::Name(n.reach.move);
            if (blocked) b.hit = At(n.spot->hit), b.touched = true, b.hitUp = n.spot->hit.z - n.spot->at.z;
            out.bodies.push_back(b);
            shown.push_back(n.spot->at);
        }

        out.boxed  = shape.other;
        out.boxMin = { shape.min[0] - hull.cx, shape.min[1] - hull.cy, shape.min[2] - hull.feetZ };
        out.boxMax = { shape.max[0] - hull.cx, shape.max[1] - hull.cy, shape.max[2] - hull.feetZ };
        out.shapeCount = (std::min)(shape.count, static_cast<int>(out.shape.size()));
        for (int i = 0; i < out.shapeCount; ++i) {
            const HullShape::Capsule& c = shape.capsules[static_cast<std::size_t>(i)];
            out.shape[static_cast<std::size_t>(i)] = { { c.a[0] - hull.cx, c.a[1] - hull.cy, c.a[2] - hull.feetZ }, { c.b[0] - hull.cx, c.b[1] - hull.cy, c.b[2] - hull.feetZ }, c.radius };
        }

        /// @note Standing where it says she cannot: the red is wrong there, and why it thought so is what to look at.
        if (const lc::Spot* on = q ? s.field.Find(feet, 8.0f, 6.0f) : nullptr;
            on && on->fit == lc::SpotFit::Blocked && (s.riding || s.under.kind != lc::FootingKind::None) && std::fabs(s.under.at.z - feet.z) < 6.0f &&
            std::none_of(s.redStood.begin(), s.redStood.end(), [&](const ph::Vec3& p) { return Run2(p, on->at) < 12.0f && std::fabs(p.z - on->at.z) < 12.0f; })) {
            s.redStood.push_back(on->at), ++s.wrongRed;
            LOG_INFO("spots: she stands at ({:.0f}, {:.0f}, {:.0f}), which is red ({}, touched at {:.0f}, {:.0f}, {:.0f} up)", feet.x, feet.y, feet.z, on->why, on->hit.x - on->at.x,
                     on->hit.y - on->at.y, on->hit.z - on->at.z);
        }

        out.left = s.left, out.wrongRed = s.wrongRed, out.landings = static_cast<int>(s.off.size());
        if (!s.off.empty()) out.offHalf = s.off[s.off.size() / 2], out.offWorst = s.off.back();
        if (now - s.toldAt > 10.0 && s.left == 0 && out.total > 0) {
            s.toldAt = now;
            LOG_INFO("spots at ({:.0f}, {:.0f}, {:.0f}): {} of them, {} fit, {} red; {} landings so far, half within {:.1f} of where they were meant, the worst {:.1f}; stood on {} red",
                     feet.x, feet.y, feet.z, out.total, out.fits, out.red, out.landings, out.offHalf, out.offWorst, out.wrongRed);
        }
        hud::Publish(std::move(out));
    }

    void Leapt(const char* what, float x, float y, float z)
    {
        if (!On()) return;
        State&           s = S();
        std::scoped_lock lock(s.lock);
        s.leap = Leap{ what, { x, y, z } };
    }

    void Landed(const Hull& hull, bool meant)
    {
        if (!On() || !hull.valid) return;
        State&           s = S();
        std::scoped_lock lock(s.lock);
        if (!s.leap) return;
        const Leap      leap = *std::exchange(s.leap, std::nullopt);
        if (!meant) return;
        const ph::Vec3  feet{ hull.cx * k, hull.cy * k, hull.feetZ * k };
        const float     off = Run2(feet, leap.to), up = feet.z - leap.to.z;
        const lc::Spot* there = s.field.Find(leap.to, 16.0f);
        /// @note To the side alone: she is down a few units before her feet are.
        s.off.insert(std::upper_bound(s.off.begin(), s.off.end(), off), off);
        LOG_INFO("spots: {} to ({:.0f}, {:.0f}, {:.0f}) came down {:.1f} to the side and {:+.1f} up from it ({})", leap.what, leap.to.x, leap.to.y, leap.to.z, off, up,
                 there ? Name(there->fit) : "no spot there");
    }

}  // namespace CB::feature::controller::spots
