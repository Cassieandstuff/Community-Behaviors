#include "PCH.h"

#include "CharHang.h"
#include "CharTravel.h"
#include "CharGraph.h"
#include "CharMotionMatching.h"
#include "CharCareful.h"
#include "CharNodes.h"

#include <platform/profile/Hitch.h>
#include <core/debug/Settings.h>
#include <hky/locomotion/NodeRoute.h>
#include <hky/locomotion/WallRun.h>

#include <platform/game/Movement.h>
#include <platform/hooks/Override.h>
#include <platform/physics/GameWorld.h>
#include <platform/thread/Thread.h>
#include "features/Sequence/SequenceModifier.h"
#include <platform/bench/Bench.h>

#include <Physics/Collide/Agent/Collidable/hkpCollidable.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <future>
#include <limits>
#include <mutex>

namespace CB::feature::controller::hang {

    namespace {
        namespace ph   = hky::physics;
        namespace lc   = hky::locomotion;
        namespace game = CB::platform::game;
        using Frame    = platform::hooks::Override<&game::MovementControllerNPC_ComputeFrameMovement>;

        platform::physics::QueryTag kHangTag{ "char.hang" };

        constexpr float k = ph::kHavokToGame;
        /// @brief The catch, the hang and the climb, in one: GASP's catch of a cliff out of a fall.
        constexpr const char* kClip = "animations\\Parkour\\Ledge\\ledge_catch_climb.hkx";

        enum class Phase : std::uint8_t { None, Flying, Hanging, Down };   ///< Down: the graph's warp carries her from a top to hang from its edge
        /// @brief What the player's graph was last told of her hold, by the frame or by a step: the one record, so which of the two comes
        ///        first never matters. Step: a move off the hold is asked for or sent as the graph's step (a climb, a reach, a corner), and
        ///        the step has the graph: "she hangs" would cut it.
        enum class Told : std::uint8_t { Nothing, Wall, Hang, Step };

        /// @brief Jump and Sneak as pressed, every device as mapped. In the air the game asks for neither.
        class Presses final : public RE::BSTEventSink<RE::InputEvent*> {
        public:
            static Presses& Get()
            {
                static Presses s;
                return s;
            }
            void Register()
            {
                if (m_registered.load(std::memory_order_acquire)) return;
                auto* devices  = RE::BSInputDeviceManager::GetSingleton();
                bool  expected = false;
                if (devices && m_registered.compare_exchange_strong(expected, true)) devices->AddEventSink(this);
            }
            std::uint32_t Jumps() const { return m_jump.load(std::memory_order_relaxed); }
            std::uint32_t Sneaks() const { return m_sneak.load(std::memory_order_relaxed); }

            RE::BSEventNotifyControl ProcessEvent(RE::InputEvent* const* a_event, RE::BSTEventSource<RE::InputEvent*>*) override
            {
                auto* names = RE::UserEvents::GetSingleton();
                for (RE::InputEvent* e = a_event && names ? *a_event : nullptr; e; e = e->next) {
                    const RE::ButtonEvent* b = e->AsButtonEvent();
                    if (!b || !b->IsDown()) continue;
                    if (b->QUserEvent() == names->jump) m_jump.fetch_add(1, std::memory_order_relaxed);
                    else if (b->QUserEvent() == names->sneak) m_sneak.fetch_add(1, std::memory_order_relaxed);
                }
                return RE::BSEventNotifyControl::kContinue;
            }

        private:
            std::atomic<bool>          m_registered{ false };
            std::atomic<std::uint32_t> m_jump{ 0 }, m_sneak{ 0 };
        };

        struct State {
            std::mutex                   lock;
            lc::HangClip                 clip;
            lc::HangPoser                poser;             ///< what the hang plays, the frame's
            lc::LipPoint                 fromLip;           ///< the last one she left, and when
            double                       leftAt = -1.0e9;
            bool                         letGo  = false;    ///< she let go of fromLip (Leave's letGo), rather than climbed or leapt off it
            bool                         hung = false;      ///< it is from a hang that she leapt for this one
            std::optional<ph::Vec3>      body;              ///< her middle along the lip, the last frame's
            std::future<lc::HangClip>    reading;
            double                       readAt = -1.0e9;
            Phase                        phase  = Phase::None;
            lc::LipPoint                 lip;
            ph::Vec3                     to;            ///< her feet at the catch
            float                        left = 0.0f;   ///< seconds of flight
            float                        air = 0.0f, toWall = -1.0f;   ///< all of them, and those to the wall she goes up, -1 for none
            /// @brief What she goes on to only on the way to a hold (rail::Leap::next).
            struct Step {
                bool     set = false;
                ph::Vec3 at, to;
                double   since = 0.0;
            };
            Step                         step;
            lc::Hang                     hang;
            std::shared_ptr<const nodes::World> on;     ///< the world `hang` has its hold from
            bool                                onOurs = false;   ///< ... and whether from our own tiles' holds (step 4c) or the node graph's
            int                          way = 0, shut = 0, changed = 0;   ///< as last told the log
            float                        stuck = 0.0f;   ///< seconds the stick has asked on where no hand gets any further
            float                        asked = 0.0f;   ///< seconds a press of Jump still counts that came while a hand was on its way
            lc::HangMove                 was = lc::HangMove::Stay;
            std::uint32_t                jumps = 0, sneaks = 0;   ///< presses counted already
            double                       since = 0.0;
            lc::LeapMemory              memory;
            bool                         up = false;    ///< she is only there to go on up over it (rail::Leap::up)
            float                        kept = 0.0f;   ///< ... with this much of her run left (rail::Leap::left)
            bool                         over = false;  ///< and is on her way over it with that
            /// @brief Her move on the hold sent to the graph as a step (P1.6): which, when, and whether its warp has carried her yet.
            enum class Sent : std::uint8_t { None, Climb, Reach, Corner };
            Sent                         sent = Sent::None;
            bool                         followed = false;
            double                       sentAt = 0.0;
            /// @brief Round a corner by the graph's step (P1.6): the way she goes, out from the face she goes on to, and when. Her coded hands
            ///        are kept going that way till her body faces that face, so the coded hang ends where the warp lands her.
            int                          cornerWay = 0;
            float                        cornerNx = 0.0f, cornerNy = 0.0f;
            double                       cornerAt = 0.0;
            /// @brief A leap step carries her to this hold (P1.6), not landed yet; and the graph comes to the catch by it, and is not told to.
            bool                         leapSent = false, viaStep = false;
            Told                         told = Told::Nothing;   ///< what her graph was last told of the hold (Told)
        };
        /// @note Never freed: a clip still being read at exit has somewhere to end.
        State& S()
        {
            static State* s = new State;
            return *s;
        }
        std::atomic<bool>  g_busy{ false }, g_holding{ false };
        std::atomic<float> g_lean{ 0.0f };
        std::atomic<bool>& LeapOnFlag()
        {
            static std::atomic<bool> on{ core::debug::FlagOn("char_leap_on") };
            return on;
        }
        /// @return whether her catch and hang play through the graph's step states (bHangByGraph) and her graph has them
        bool ByGraph(const RE::Actor* player)
        {
            static const bool on = core::debug::FlagOn("char_hang_graph");
            return on && player && sequence::Listening(player, "Traversal", "Along");
        }

        double Now() { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); }

        ph::Vec3 Feet(const Hull& h) { return { h.cx * k, h.cy * k, h.feetZ * k }; }

        /// @brief `event` to the player's graph, on the game's thread.
        void TellGraph(const char* event)
        {
            platform::thread::OnGameThread([event] {
                if (auto* player = RE::PlayerCharacter::GetSingleton()) platform::physics::GameGraph(player).SendEvent(event);
            });
        }

        /// @pre The lock is held.
        void End(State& s, const char* why)
        {
            /// @note A step sent for her climb and not landed ends with the hang, and a leap to a hold that missed: the graph goes back to her feet.
            if (std::exchange(s.sent, State::Sent::None) != State::Sent::None) TellGraph("TR_StepFailed");
            s.cornerWay = 0;
            if (std::exchange(s.leapSent, false) && (s.phase == Phase::Flying || s.phase == Phase::Down)) TellGraph("TR_StepFailed");
            s.followed = s.viaStep = false;
            if (s.phase == Phase::None) return;
            LOG_INFO("hang: {} ({}) after {:.2f} s", s.phase == Phase::Flying ? "the leap to a hold is over" : s.phase == Phase::Down ? "the way down to the hang is over" : "off the hold", why,
                     Now() - s.since);
            if (s.phase == Phase::Hanging) s.fromLip = s.hang.Lip(), s.leftAt = Now();
            s.letGo = false;
            s.phase = Phase::None, s.memory = {}, s.over = false, s.on.reset();
            g_busy.store(false, std::memory_order_release), g_holding.store(false, std::memory_order_release);
        }

        /// @brief `lip` as the world has it now: its top by rays down behind it, its face by one at it.
        bool Exact(const ph::IPhysicsWorld& world, const ph::QueryFilter& filter, lc::LipPoint& lip)
        {
            constexpr float kOver = 16.0f, kUnder = 14.0f;
            /// @note The side of a post: at this height, from before it to its middle.
            if (lip.grip > 0.0f) {
                constexpr float kBefore = 24.0f;
                const auto      hit     = world.CastRay({ lip.at.x + lip.nx * kBefore, lip.at.y + lip.ny * kBefore, lip.at.z }, { lip.at.x - lip.nx * lip.grip, lip.at.y - lip.ny * lip.grip, lip.at.z }, filter);
                if (!hit) return false;
                lip.at.x = hit->point.x, lip.at.y = hit->point.y;
                return true;
            }
            float           z = -std::numeric_limits<float>::max();
            for (const float in : { 2.0f, 5.0f, 9.0f }) {
                const ph::Vec3 at{ lip.at.x - lip.nx * in, lip.at.y - lip.ny * in, lip.at.z };
                /// @note The height at the lip, not where the ray came down: over the eaves a roof goes on up.
                if (const auto hit = world.CastRay({ at.x, at.y, at.z + kOver }, { at.x, at.y, at.z - kUnder }, filter))
                    z = (std::max)(z, hit->point.z + (hit->normal.z > 0.4f ? (hit->normal.x * lip.nx + hit->normal.y * lip.ny) / -hit->normal.z * in : 0.0f));
            }
            if (z < lip.at.z - kUnder) return false;
            lip.at.z = z;
            const float out = 18.0f, in = 10.0f, low = z - 3.0f;
            if (const auto hit = world.CastRay({ lip.at.x + lip.nx * out, lip.at.y + lip.ny * out, low }, { lip.at.x - lip.nx * in, lip.at.y - lip.ny * in, low }, filter)) {
                lip.at.x = hit->point.x, lip.at.y = hit->point.y;
                const float level = std::hypot(hit->normal.x, hit->normal.y);
                if (level > 0.8f && (hit->normal.x * lip.nx + hit->normal.y * lip.ny) / level > 0.85f) lip.nx = hit->normal.x / level, lip.ny = hit->normal.y / level;
            }
            return true;
        }

        /// @brief How far into something her body is hanging from `lip`, as deep as it goes; 0 is clear.
        float InTheWay(const ph::IPhysicsWorld& world, const ph::QueryFilter& filter, const Hull& hull, const lc::LipPoint& lip, const lc::HoldTunables& holds)
        {
            const platform::physics::LiveShape live(hull.collidable);
            const ::hkTransform&               at   = hull.collidable->getTransform();
            const ph::Vec3                     feet = lc::HangFrom(lip, holds);
            const float                        now  = std::atan2(at.getRotation().getColumn(1)(0), at.getRotation().getColumn(1)(1));
            /// @note A heading turns clockwise, a rotation about z the other way.
            const float   turn = -lc::HeadingDelta(std::atan2(-lip.nx, -lip.ny), now);
            ph::Transform there;
            there.position = { feet.x, feet.y, feet.z + at.getTranslation()(2) * k - hull.feetZ * k };
            there.rotation = { 0.0f, 0.0f, std::sin(0.5f * turn), std::cos(0.5f * turn) };
            std::vector<ph::Hit> hits;
            ph::QueryFilter      f = filter;
            for (const float deep : { 12.0f, 3.0f }) {
                f.startTolerance = deep;
                world.Overlap(ph::ShapeRef(ph::ShapeRef{}, &live), there, f, hits);
                if (!hits.empty()) return deep;
            }
            return 0.0f;
        }

        /// @brief Looks at `lip` as it is, then for room for her body there, or a little to either side along it.
        /// @note  The field leaves out what stands less than a column into her way; her own collision, tried there, does not.
        bool Room(const ph::IPhysicsWorld& world, const ph::QueryFilter& filter, const Hull& hull, lc::LipPoint& lip, const lc::HoldTunables& holds)
        {
            const lc::LipPoint was = lip;
            float              z   = 0.0f;
            for (const float along : { 0.0f, 8.0f, -8.0f, 16.0f, -16.0f }) {
                lc::LipPoint on = was;
                on.at.x -= was.ny * along, on.at.y += was.nx * along;
                if (!Exact(world, filter, on)) {
                    if (along == 0.0f) return false;
                    continue;
                }
                if (along == 0.0f) z = on.at.z;
                else if (std::fabs(on.at.z - z) > 4.0f) continue;
                if (InTheWay(world, filter, hull, on, holds) > 0.0f) continue;
                lip = on;
                return true;
            }
            return false;
        }

        lc::RouteAsk AskFrom(const Hull& hull, float heading, float speed, bool hanging)
        {
            lc::RouteAsk ask;
            ask.feet = Feet(hull), ask.heading = heading, ask.pushing = true, ask.speed = speed, ask.tilt = rail::LookTilt();
            ask.launch = rail::Launch(), ask.places = rail::Rules(), ask.hanging = hanging, ask.flow = rail::Flow();
            /// @note Good until this thread asks again.
            static thread_local std::vector<ph::Vec3> others;
            travel::Taken(move::kPlayerId, others);
            ask.taken = others.empty() ? nullptr : &others;
            return ask;
        }

        /// @brief `wall` as a launch from `feet`.
        void WallLeap(rail::Leap& out, const lc::WallArc& wall, const ph::Vec3& feet, const ph::Vec3& to)
        {
            out.footX = to.x + out.lip.nx * wall.out, out.footY = to.y + out.lip.ny * wall.out;
            const float d = std::hypot(out.footX - feet.x, out.footY - feet.y);
            out.what = "up the wall", out.hold = out.aimed = out.wall = true, out.x = to.x, out.y = to.y, out.z = to.z;
            out.vz = wall.vz, out.airTime = wall.AirTime(), out.toWall = wall.toWall, out.goAt = wall.goAt, out.here = wall.here;
            out.left = wall.speed * std::sqrt((std::max)(wall.spare, 0.0f));
            out.vx = d > 1.0f ? (out.footX - feet.x) / d * wall.speed : 0.0f, out.vy = d > 1.0f ? (out.footY - feet.y) / d * wall.speed : 0.0f;
        }

        /// @brief `leg` as a launch from where she is; false when the world no longer has what it goes to.
        bool LeapOf(const Hull& hull, const nodes::World& world, const lc::RouteAsk& ask, const lc::RouteLeg& leg, rail::Leap& out)
        {
            ph::Vec3 to = leg.at;
            out         = {};
            if (leg.spot >= 0 || leg.climbs) {
                out.hold = true, out.lip = leg.lip ? *leg.lip : world.graph.Spots()[static_cast<std::size_t>(leg.spot)].on;
                if (!Room(platform::physics::GameWorld(hull.world, kHangTag), SceneryFilter(*hull.collidable), hull, out.lip, ask.holds)) {
                    static int lines = 0;
                    if (lines++ < 60) LOG_INFO("hang: no room for her under the lip at ({:.0f}, {:.0f}, {:.0f})", out.lip.at.x, out.lip.at.y, out.lip.at.z);
                    return false;
                }
                to = lc::HangFrom(out.lip, ask.holds);
            }
            auto arc = lc::FindLeapArc(ask.feet, to, (std::max)(ask.speed, ask.places.standingLeap), ask.launch, ask.places, ask.hanging && leg.spot >= 0 ? ask.holds.spring : 0.0f);
            if (leg.high) arc = leg.arc;
            if (!arc) {
                const auto wall = out.hold && leg.wall ? lc::FindWallRun(ask.feet, to, out.lip, (std::max)(ask.speed, ask.places.standingLeap), ask.launch, {}, leg.wall->here) : std::nullopt;
                if (!wall) return false;
                WallLeap(out, *wall, ask.feet, to);
                out.up = leg.over;
                return true;
            }
            if (leg.then) out.next = true, out.nextTo = *leg.then;
            out.up = leg.climbs, out.high = leg.high;
            out.what = leg.then ? "step up" : leg.climbs ? "climb" : leg.spot >= 0 ? "catch" : "leap", out.aimed = true, out.x = to.x, out.y = to.y, out.z = to.z, out.vz = arc->vz, out.airTime = arc->airTime;
            out.vx = (to.x - ask.feet.x) / arc->airTime, out.vy = (to.y - ask.feet.y) / arc->airTime;
            return true;
        }

        /// @brief Whether Jump goes by our own tiles' links where she stands on one of our tiles, and asks the node graph only off them
        ///        (traversal-cell-build.md step 4a). DevBench's cb.feature "jump.ours".
        std::atomic<bool> g_oursJump{ true };
        [[maybe_unused]] const bool s_oursJumpSwitch = platform::bench::AddSwitch(
            "jump.ours", "Where she stands on our own navmesh tiles, Jump goes by their links alone (leap, climb, drop); the node graph is asked only off them.", g_oursJump);

        /// @brief Whether our own tiles decide Jump where she is: the switch is on and her cell has a tile of ours.
        bool OursHere(const nodes::World& world, const ph::Vec3& feet) { return g_oursJump.load(std::memory_order_relaxed) && world.Owns(feet); }

        /// @brief The holds her hands go along in `world`, and their reaches: our own tiles' where she is on one, else the node graph's.
        std::span<const lc::Hold> HoldsIn(const nodes::World& world, bool ours) { return ours ? std::span<const lc::Hold>(world.ourHolds) : world.graph.Holds(); }
        std::span<const lc::HoldReach> ReachesIn(const nodes::World& world, bool ours) { return ours ? std::span<const lc::HoldReach>(world.ourReaches) : std::span<const lc::HoldReach>(world.reaches); }

        /// @brief The best of our links from where she stands toward `heading`, as a launch: a leap, a climb to hang and straight over, a hop down.
        /// @note  A link starts at its `from`; one that goes both ways starts at either end. She takes it from her own feet, so it must be
        ///        near them: across a gap the leap reckoned from here is the one she makes.
        bool OurLink(const Hull& hull, const nodes::World& world, const lc::RouteAsk& ask, rail::Leap& out, float& score, std::string& words)
        {
            /// @brief How far from her feet a link may start, along the ground and up or down (units); how far off her way it may go (cosine).
            constexpr float kNear = 110.0f, kStep = 40.0f, kAhead = 0.5f;
            const ph::Vec3 feet = ask.feet;
            const float    hx = std::sin(ask.heading), hy = std::cos(ask.heading);
            /// @note At a wall Jump is the run up it to its hold, never a jump at it (the user's, 2026-12-20: the scramble is the assisted jump at a
            ///       wall, and the side wall run is gone). A hold with nothing under it, and a top low enough to get up onto, are still leapt to.
            struct Pick {
                const hky::nav::Link* link = nullptr;   ///< a link, or
                const lc::LipPoint*   lip  = nullptr;   ///< a hold to catch (step 4c's): up to hang from it
                ph::Vec3              from, to;
                float                 score = 0.0f;
            };
            std::vector<Pick> picks;
            for (const hky::nav::Link& l : world.links) {
                if (!l.open) continue;
                for (const bool back : { false, true }) {
                    if (back && !l.both) continue;
                    const ph::Vec3& a = back ? l.to : l.from;
                    const ph::Vec3& b = back ? l.from : l.to;
                    const float     off  = std::hypot(a.x - feet.x, a.y - feet.y);
                    if (off > kNear || std::fabs(a.z - feet.z) > kStep) continue;
                    const float dx = b.x - feet.x, dy = b.y - feet.y, run = std::hypot(dx, dy);
                    if (run < 1.0f) continue;
                    const float ahead = (dx * hx + dy * hy) / run;
                    if (ahead < kAhead) continue;
                    picks.push_back({ &l, nullptr, a, b, 0.6f * ahead + 0.4f * (1.0f - off / kNear) });
                }
            }
            /// @brief A hold is caught from where she stands: this far along the ground at most, and this much over her feet (units).
            constexpr float kCatch = 260.0f, kLow = 60.0f, kHigh = 280.0f;
            int             holds = 0;
            world.HoldsNear(feet.x, feet.y, kCatch, [&](const lc::LipPoint& p) {
                const float dx = p.at.x - feet.x, dy = p.at.y - feet.y, run = std::hypot(dx, dy), up = p.at.z - feet.z;
                if (run < 1.0f || up < kLow || up > kHigh) return;
                /// @note Its face toward her: she comes at a lip from its open side.
                if (-(dx * p.nx + dy * p.ny) / run < 0.3f) return;
                const float ahead = (dx * hx + dy * hy) / run;
                if (ahead < kAhead) return;
                ++holds;
                /// @note Up a surface (a wall, a post, a trunk) the run goes to the highest catch on it she can get to (the user's, 2026-12-20,
                ///       traversal-hfw.md P2.4): height counts for as much as nearness, and the run up says whether she gets there.
                const float score = p.wall ? 0.5f * ahead + 0.2f * (1.0f - run / kCatch) + 0.3f * (up - kLow) / (kHigh - kLow) : 0.6f * ahead + 0.4f * (1.0f - run / kCatch);
                picks.push_back({ nullptr, &p, feet, p.at, score - 0.05f });
            });
            std::sort(picks.begin(), picks.end(), [](const Pick& a, const Pick& b) { return a.score > b.score; });
            const float most = (std::max)(ask.speed, ask.places.standingLeap);
            int         noArc = 0, noRoom = 0, noRun = 0, tried = 0;
            constexpr int kTries = 12;
            for (const Pick& p : picks) {
                out = {};
                if (p.lip) {
                    /// @note Each try is a sweep of her body: the best few, not every place on every hold in reach.
                    if (++tried > kTries) continue;
                    lc::LipPoint lip = *p.lip;
                    if (!Room(platform::physics::GameWorld(hull.world, kHangTag), SceneryFilter(*hull.collidable), hull, lip, ask.holds)) {
                        ++noRoom;
                        continue;
                    }
                    const ph::Vec3 to  = lc::HangFrom(lip, ask.holds);
                    if (lip.wall) {
                        const auto wall = lc::FindWallRun(feet, to, lip, most, ask.launch);
                        if (!wall) {
                            ++noRun;
                            continue;
                        }
                        out.lip = lip;
                        WallLeap(out, *wall, feet, to);
                        score = out.score = p.score;
                        words = std::format("our hold at ({:.0f}, {:.0f}, {:.0f}), {:.0f} up: up the wall to it", lip.at.x, lip.at.y, lip.at.z, lip.at.z - feet.z);
                        return true;
                    }
                    const auto     arc = lc::FindLeapArc(feet, to, most, ask.launch, ask.places);
                    if (!arc) {
                        ++noArc;
                        continue;
                    }
                    out.hold = true, out.lip = lip, out.what = "catch", out.aimed = true, out.x = to.x, out.y = to.y, out.z = to.z, out.vz = arc->vz, out.airTime = arc->airTime;
                    out.vx = (to.x - feet.x) / arc->airTime, out.vy = (to.y - feet.y) / arc->airTime;
                    score = out.score = p.score;
                    words = std::format("our hold at ({:.0f}, {:.0f}, {:.0f}), {:.0f} up, to hang from{}", lip.at.x, lip.at.y, lip.at.z, lip.at.z - feet.z, lip.wall ? "" : ", nothing under it");
                    return true;
                }
                const auto kind = p.link->kind;
                const auto aim  = [&](const ph::Vec3& to, const char* what) {
                    const auto arc = lc::FindLeapArc(feet, to, most, ask.launch, ask.places);
                    if (!arc) return false;
                    out.what = what, out.aimed = true, out.x = to.x, out.y = to.y, out.z = to.z, out.vz = arc->vz, out.airTime = arc->airTime;
                    out.vx = (to.x - feet.x) / arc->airTime, out.vy = (to.y - feet.y) / arc->airTime;
                    return true;
                };
                bool made = false;
                if (kind == hky::nav::LinkKind::Climb) {
                    /// @note Low enough for the leap: up onto the top, a little in from its edge. Else to hang from the edge and straight on up
                    ///       over it, as the graph's climbs go (LeapOf).
                    const float    run  = (std::max)(std::hypot(p.to.x - p.from.x, p.to.y - p.from.y), 1.0f);
                    const float    dx   = (p.to.x - p.from.x) / run, dy = (p.to.y - p.from.y) / run;
                    const ph::Vec3 onto = { p.to.x + dx * 24.0f, p.to.y + dy * 24.0f, p.to.z };
                    made                = aim(onto, "up onto");
                    if (!made) {
                        lc::LipPoint lip;
                        lip.at = p.to, lip.nx = -dx, lip.ny = -dy, lip.wall = true;
                        const ph::Vec3 hang = lc::HangFrom(lip, ask.holds);
                        /// @note From the foot of its face, up it to hang from the edge and on over; across a gap (NavMesh's across links) there is
                        ///       no face under her to run up, and the leap to hang it is.
                        const bool across = std::hypot(p.to.x - p.from.x, p.to.y - p.from.y) > 48.0f;
                        if (!Room(platform::physics::GameWorld(hull.world, kHangTag), SceneryFilter(*hull.collidable), hull, lip, ask.holds)) ++noRoom;
                        else if (across) {
                            if (aim(hang, "climb")) made = true, out.hold = true, out.up = true, out.lip = lip;
                            else ++noArc;
                        } else if (const auto wall = lc::FindWallRun(feet, hang, lip, most, ask.launch)) {
                            out.lip = lip;
                            WallLeap(out, *wall, feet, hang);
                            out.up = made = true;
                        } else ++noRun;
                    }
                } else {
                    made = aim(p.to, kind == hky::nav::LinkKind::Leap ? "leap" : "down");
                    if (!made) ++noArc;
                }
                if (!made) continue;
                score = out.score = p.score;
                words = std::format("our {} link {} from ({:.0f}, {:.0f}, {:.0f}) to ({:.0f}, {:.0f}, {:.0f}), {} near her", hky::nav::Name(kind), p.link->id, p.from.x, p.from.y, p.from.z, p.to.x, p.to.y, p.to.z, picks.size());
                return true;
            }
            words = std::format("nothing of ours near her goes her way: {} links and {} places on holds looked at{}", picks.size() - static_cast<std::size_t>(holds), holds,
                                picks.empty() ? "" : std::format(" ({} out of the leap's reach, {} with no room to hang, {} no run up the wall to)", noArc, noRoom, noRun));
            return false;
        }

        /// @brief Her hands kept going round the corner the graph's step takes her round, till her body faces the face beyond it, or it has
        ///        been long enough. @pre The lock is held.
        void KeepRound(State& s, lc::HangInput& in)
        {
            if (s.cornerWay == 0) return;
            /// @brief As square to the next face as this (a cosine), and no longer than this (seconds).
            constexpr float  kFaces   = 0.97f;
            constexpr double kLongest = 1.5;
            const lc::LipPoint body = s.hang.Hands().Body();
            if (!s.hang.Hands().Known() || s.hang.Climbing() || body.nx * s.cornerNx + body.ny * s.cornerNy >= kFaces || Now() - s.cornerAt > kLongest) {
                s.cornerWay = 0;
                return;
            }
            /// @note The stick as Hang::Read takes it along round a corner: the way the lip runs a little on.
            const lc::ShimmyTunables t;
            in.pushing = true, in.stick = s.hang.Hands().HeadingAt(s.cornerWay, t.half + 2.0f * t.stride);
        }

        /// @brief Round a corner of her hold as the graph's step, as an NPC's (P1.6, SplitCorners): her hands going along it and the lip turning
        ///        by more than 45 degrees within a reach (Shimmy::CornerAhead), a Reach by its corner clip (8 inside to her left, 9 inside right, 10 outside left,
        ///        11 outside right), its target her feet as they hang 30 on along the next face.
        /// @pre The lock is held.
        void SendCorner(State& s, const Hull& hull)
        {
            const lc::Shimmy& hands = s.hang.Hands();
            const int         way   = s.hang.Way();
            if (s.sent != State::Sent::None || s.cornerWay != 0 || way == 0 || hands.Still() || hands.Over() || s.hang.Climbing()) return;
            const RE::Actor* player = RE::PlayerCharacter::GetSingleton();
            if (!ByGraph(player) || !sequence::Listening(player, "Traversal", "Reach")) return;
            const auto corner = hands.CornerAhead(way);
            if (!corner) return;
            const lc::LipPoint  body = hands.Body();
            const lc::LipPoint* next = &corner->next;
            const bool          inside = corner->inside;
            const float         rx = -body.ny, ry = body.nx;   ///< her right, facing the wall
            const ph::Vec3 feet   = Feet(hull);
            const float    ox = feet.x - body.at.x, oy = feet.y - body.at.y;
            const float    out = ox * body.nx + oy * body.ny, side = ox * rx + oy * ry;
            const ph::Vec3 to{ next->at.x + out * next->nx + side * -next->ny, next->at.y + out * next->ny + side * next->nx, feet.z + next->at.z - body.at.z };
            const std::int32_t clip     = (inside ? 8 : 10) + (way > 0 ? 1 : 0);
            const float        wallward = std::atan2(-next->nx, -next->ny);
            hky::locomotion::SeqStep step;
            step.kind   = "Reach";
            step.fields = { { "target", std::array<float, 4>{ to.x, to.y, to.z, 0.0f } }, { "rise", to.z - feet.z }, { "facing", wallward }, { "hold", false },
                            { "arrival", std::int32_t{ 2 } }, { "from", std::int32_t{ 2 } }, { "free", !next->wall }, { "clip", clip } };
            std::vector<hky::locomotion::SeqStep> steps;
            steps.push_back(std::move(step));
            sequence::Send(player, "Traversal", { 1, std::move(steps), [](const hky::locomotion::SeqReply& r) {
                                                     LOG_INFO("hang: her corner through the graph {}{}", r.outcome == hky::locomotion::SeqReply::Outcome::Done ? "done" : "failed",
                                                              r.why.empty() ? std::string() : std::format(" ({})", r.why));
                                                 } });
            s.sent = State::Sent::Corner, s.followed = false, s.sentAt = Now();
            s.cornerWay = way, s.cornerNx = next->nx, s.cornerNy = next->ny, s.cornerAt = Now();
            LOG_INFO("hang: round an {} corner to her {} through the graph, {:.0f} on, to hang at ({:.0f}, {:.0f}, {:.0f})", inside ? "inside" : "outside", way > 0 ? "right" : "left", corner->at, to.x, to.y, to.z);
        }

        /// @brief Her reach by hand to the hold over her (Hang::Up) as the graph's step, as an NPC's (P1.6): a Reach by its way on the wall (0 up,
        ///        round to her right), the warp landing her feet where the hold puts them.
        /// @pre The lock is held.
        void SendReach(State& s, const Hull& hull)
        {
            const RE::Actor* player = RE::PlayerCharacter::GetSingleton();
            const auto       over   = s.hang.Hands().Over();
            if (!over || !ByGraph(player) || !sequence::Listening(player, "Traversal", "Reach")) return;
            constexpr float     kEighth  = 0.785398163f;
            const lc::LipPoint& lip      = s.hang.Lip();
            const float         wallward = std::atan2(-lip.nx, -lip.ny);
            const ph::Vec3      feet = Feet(hull), to{ feet.x + over->to.x - over->from.x, feet.y + over->to.y - over->from.y, feet.z + over->to.z - over->from.z };
            const float         side = (over->to.x - over->from.x) * std::cos(wallward) - (over->to.y - over->from.y) * std::sin(wallward), rise = over->to.z - over->from.z;
            const int           way  = ((static_cast<int>(std::lround(std::atan2(side, rise) / kEighth)) % 8) + 8) % 8;
            hky::locomotion::SeqStep step;
            step.kind   = "Reach";
            step.fields = { { "target", std::array<float, 4>{ to.x, to.y, to.z, 0.0f } }, { "rise", to.z - feet.z }, { "facing", wallward }, { "hold", false },
                            { "arrival", std::int32_t{ 2 } }, { "from", std::int32_t{ 2 } }, { "free", !lip.wall }, { "clip", std::int32_t{ way } } };
            std::vector<hky::locomotion::SeqStep> steps;
            steps.push_back(std::move(step));
            sequence::Send(player, "Traversal", { 1, std::move(steps), [](const hky::locomotion::SeqReply& r) {
                                                     LOG_INFO("hang: her reach through the graph {}{}", r.outcome == hky::locomotion::SeqReply::Outcome::Done ? "done" : "failed",
                                                              r.why.empty() ? std::string() : std::format(" ({})", r.why));
                                                 } });
            s.sent = State::Sent::Reach, s.followed = false, s.sentAt = Now();
        }

        /// @brief She has the hold at `s.lip` now: the hang begins. @pre The lock is held.
        lc::HangTop Caught(State& s, const ph::Vec3& feet, const ph::Vec3& velocity)
        {
            const auto known = nodes::Known();
            const auto top   = known ? lc::TopBehind(known->field, s.lip, lc::HangEnds(s.clip)) : lc::HangTop{};
            s.hang.Begin(s.lip, top, feet, velocity);
            s.way = s.shut = s.changed = 0, s.stuck = s.asked = 0.0f, s.on.reset();
            /// @note Busy from the catch however it came (a leap to it, a grab on the way down, careful down): Leave ends only a busy hang, and
            ///       a grabbed one that was not went on after she left it, the graph showing her hanging as she walked (the 00:10 run).
            g_busy.store(true, std::memory_order_release), g_holding.store(true, std::memory_order_release);
            s.phase = Phase::Hanging, s.was = lc::HangMove::Stay, s.since = Now(), s.jumps = Presses::Get().Jumps(), s.sneaks = Presses::Get().Sneaks();
            /// @note The leap step that brought her here lands: the graph goes on to the catch (TR_StepLeap's arrival 2, TR_OnCatch).
            if (std::exchange(s.leapSent, false)) TellGraph("TR_StepDone");
            return top;
        }

        RE::Actor* PlayerOf(RE::MovementControllerNPC* controller)
        {
            auto* player = RE::PlayerCharacter::GetSingleton();
            if (!player) return nullptr;
            const auto& mc = player->GetActorRuntimeData().movementController;
            return mc && static_cast<void*>(mc.get()) == controller ? player : nullptr;
        }

        /// @brief Reads the clip's root once, off the game's threads.
        /// @pre The lock is held.
        void ReadClip(State& s)
        {
            if (s.clip.Valid()) return;
            if (s.reading.valid()) {
                if (s.reading.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return;
                s.clip = s.reading.get();
                if (s.clip.Valid())
                    LOG_INFO("hang: the clip is {:.2f} s long, its ledge {:.0f} ahead and {:.0f} up; she hangs {:.0f} out and {:.0f} under it", s.clip.Length(), s.clip.ledgeY, s.clip.ledgeZ,
                             -(lc::HangFeet(s.clip, { { 0, 0, 0 }, 0, -1 }, {}, s.clip.hold).y), -(lc::HangFeet(s.clip, { { 0, 0, 0 }, 0, -1 }, {}, s.clip.hold).z));
                return;
            }
            /// @note Before the load order is read there is none: asked for again a little later, not every frame.
            if (Now() - s.readAt < 5.0) return;
            s.readAt  = Now();
            s.reading = std::async(std::launch::async, [] {
                const HANDLE self = GetCurrentThread();
                const int    was  = GetThreadPriority(self);
                SetThreadPriority(self, THREAD_PRIORITY_BELOW_NORMAL);
                const ::CB::platform::profile::hitch::Busy hitchBusy("hang: clip reading");
                lc::HangClip c;
                /// @note GASP's catch as far as both hands on, over to the packs' braced hang, and their climb from it: one clip, so that the body,
                ///       the pose and the hands go on agreeing (Hang.h).
                c.reach = 0.80f, c.grip = 1.0667f, c.hold = 1.30f, c.letGo = 2.17f, c.lift = 2.27f, c.over = 2.73f;
                motion::RootPathOf(kClip, c.root, c.dt, c.ledgeY, c.ledgeZ);
                SetThreadPriority(self, was);
                return c;
            });
        }

        /// @brief From `from` to where `lip` is, or to `to`, as she faces that wall.
        lc::HangAsk Across(const ph::Vec3& from, const lc::LipPoint& lip, const ph::Vec3* to = nullptr)
        {
            const ph::Vec3& at = to ? *to : lip.at;
            const float     dx = at.x - from.x, dy = at.y - from.y;
            lc::HangAsk     ask;
            ask.right = dx * -lip.ny + dy * lip.nx, ask.up = at.z - from.z, ask.out = dx * lip.nx + dy * lip.ny, ask.wall = lip.wall;
            return ask;
        }

        void OnFrame(Frame::Next next, RE::MovementControllerNPC* controller, float deltaTime, game::MovementFrame* out)
        {
            next(controller, deltaTime, out);
            RE::Actor* player = out ? PlayerOf(controller) : nullptr;
            if (!player || deltaTime <= 0.0f || !rail::On()) return;
            Presses::Get().Register();
            Told        want = Told::Nothing, told = Told::Nothing;
            float       at   = 0.0f;
            lc::HangAsk  ask;
            lc::HangPose pose;
            /// @brief Through the graph (bHangByGraph): what TR_OnCatch is told, and whether a step brings the graph to the catch itself.
            const bool  graph = ByGraph(player);
            bool        along = false, right = false, free = false, climbing = false, viaStep = false, settled = false;
            /// @brief GASP's climb at a run (Climb_Start_2_5_run): off the ground, a foot on the wall, the other on it higher up with both hands
            ///        going to the ledge; and how long it is (seconds).
            constexpr float kOff = 0.50f, kFoot = 0.72f, kUp = 1.02f, kLong = 4.0f;
            {
                State&           s = S();
                std::scoped_lock lock(s.lock);
                ReadClip(s);
                if (s.phase == Phase::Flying && s.toWall >= 0.0f) {
                    const float gone = s.air - s.left, up = (std::max)(s.air - s.toWall, 0.05f);
                    want = Told::Wall;
                    at   = gone < s.toWall ? kOff + (kFoot - kOff) * std::clamp(gone / (std::max)(s.toWall, 0.05f), 0.0f, 1.0f) : kFoot + (kUp - kFoot) * std::clamp((gone - s.toWall) / up, 0.0f, 1.0f);
                    at /= kLong;
                    s.left -= deltaTime;
                } else if (s.phase == Phase::Flying && s.hung) {
                    /// @note From one hold to another: one leap, and no end of a hang and a catch.
                    want     = Told::Hang, at = s.clip.hold;
                    ask      = Across(s.fromLip.at, s.lip);
                    ask.does = lc::HangAsk::Do::Leap, ask.u = std::clamp(1.0f - s.left / (std::max)(s.air, 0.05f), 0.0f, 1.0f);
                    s.left -= deltaTime;
                } else if (s.phase == Phase::Flying) {
                    ask.does = lc::HangAsk::Do::Main;
                    at = s.clip.grip - (std::max)(s.left, 0.0f);
                    if (at >= s.clip.reach) want = Told::Hang;
                    /// @note Between two steps of physics the flight goes on.
                    s.left -= deltaTime;
                } else if (s.phase == Phase::Hanging) {
                    at = s.hang.Time(), want = Told::Hang;
                    const lc::LipPoint& lip = s.hang.Lip();
                    const auto          to  = s.hang.Hands().Over();
                    const float         gone = s.body ? (lip.at.x - s.body->x) * -lip.ny + (lip.at.y - s.body->y) * lip.nx : 0.0f;
                    if (to) ask = Across(to->from, lip, &to->to);
                    ask.wall = lip.wall;
                    /// @note Under a low lip she hangs part of the way up the climb already, and the catch is played to its end.
                    const bool catches = !s.hung && at < s.clip.hold - 0.04f, low = at > s.clip.hold + 0.05f;
                    if (s.hang.Climbing() || catches || low) ask.does = lc::HangAsk::Do::Main;
                    else if (to && std::fabs(ask.up) > std::fabs(ask.right)) ask.does = lc::HangAsk::Do::Reach, ask.u = to->u;
                    else if (!s.hang.Hands().Still()) ask.does = lc::HangAsk::Do::Along, ask.along = gone;
                    s.body = lip.at;
                    along = !s.hang.Hands().Still() && !s.hang.Climbing(), right = s.hang.Way() > 0, free = !lip.wall;
                    climbing = s.hang.Climbing() || s.sent != State::Sent::None;   ///< a step of hers sets the graph's clip while it runs
                    /// @brief Seconds after the catch before TR_SeqClip is the catch's: till then the leap's clip still reads it, blending out.
                    constexpr double kSettles = 0.15;
                    settled = Now() - s.since > kSettles;
                }
                viaStep = s.viaStep;
                /// @note A move off the hold asked for (hanging to go on up over it, s.up, till her step takes it) or sent as a step: the step
                ///       has the graph, so the frame tells it nothing. However the physics step and this frame fall, "she hangs" never cuts the
                ///       climb. In the flight before it the graph is told as before: "she hangs" then comes before the climb, not after.
                if (want == Told::Hang && (s.sent != State::Sent::None || (s.up && s.phase == Phase::Hanging))) want = Told::Step;
                told = s.told;
                if (s.phase != Phase::Hanging) s.body.reset();
                if (want == Told::Hang || want == Told::Step) {
                    if (told != Told::Hang && told != Told::Step) s.poser.Clear();
                    ask.time = at, pose = s.poser.Step(ask, deltaTime);
                }
                if (want == Told::Hang || want == Told::Step) at /= (std::max)(s.clip.Length(), 0.1f);
                /// @note On her way to a slope she comes to lie along it as her foot or her hands get there.
                constexpr float kTurns = 3.5f, kOn = 0.2f;
                const float     most = s.phase == Phase::Hanging ? s.hang.Lean(s.clip) : s.phase == Phase::Flying && (s.toWall >= 0.0f ? s.air - s.left > s.toWall : s.left < kOn) ? s.lip.lean : 0.0f;
                const float     was  = g_lean.load(std::memory_order_relaxed);
                g_lean.store(was + std::clamp(most - was, -kTurns * deltaTime, kTurns * deltaTime), std::memory_order_relaxed);
            }
            if (want == Told::Wall) SetGraphFloat(player, "TR_WallTime", std::clamp(at, 0.0f, 1.0f));
            if (want == Told::Hang || want == Told::Step) Play(*player, pose, at);
            /// @brief Writes what her graph was told, under the lock: only over what this frame read, so a step's end written meanwhile on the
            ///        physics step (a reach landed: hanging) is never overwritten by what the frame saw before it.
            const auto tells = [told](Told t) {
                State&           s = S();
                std::scoped_lock lock(s.lock);
                if (s.told == told) s.told = t;
            };
            /// @note Her catch as a surface (traversal-hfw.md P1.6): TR_OnCatch plays still or along it, which way, braced or free, from what the
            ///       coded hang does; her climb's own step sets its clip while it runs.
            if (graph && want == Told::Hang && settled && !climbing)
                SetGraphBool(player, "TR_SeqHold", along), SetGraphInt(player, "TR_SeqClip", right ? 1 : 0), SetGraphBool(player, "TR_SeqFree", free);
            if (want == told) return;
            /// @note A step has the graph: it tells it what it needs itself, and is told done or failed when it ends.
            if (want == Told::Step) {
                tells(want);
                static int stepLines = 0;
                if (stepLines++ < 60) LOG_INFO("hang: the graph isn't told she hangs: a move off the hold has it");
                return;
            }
            /// @note A leap step brings the graph to the catch by itself: told again, the catch's clip would be cut.
            if (graph && want == Told::Hang && viaStep) {
                tells(want);
                return;
            }
            const char* const hangs = graph ? "TR_Along" : "TR_Hang";
            const bool heard = platform::physics::GameGraph(player).SendEvent(want == Told::Hang ? hangs : want == Told::Wall ? "TR_Wall" : "TR_HangEnd");
            static int lines = 0;
            /// @note Told again until it is (CharThrough): out of a sprint the first one goes unheard.
            if (want != Told::Nothing && !heard) {
                static int deaf = 0;
                if (deaf++ < 20) LOG_INFO("hang: the graph does not hear yet that she {}", want == Told::Hang ? "hangs" : "goes up a wall");
                return;
            }
            tells(want);
            if (lines++ < 60) LOG_INFO("hang: the graph is told {}{}", want == Told::Hang ? "she hangs" : want == Told::Wall ? "she goes up a wall" : "it is over", heard ? "" : " - and did not take it");
        }

        [[maybe_unused]] const bool s_subscribed = Frame::Subscribe(&OnFrame, platform::hooks::Priority::Normal, "CharHang");
    }

    bool Offer(const Hull& hull, float heading, float speed, rail::Leap& out, float& score, bool close)
    {
        if (!rail::On() || !hull.valid || !hull.world || !hull.collidable) return false;
        const auto known = nodes::Known();
        if (!known) return false;
        State&           s = S();
        std::scoped_lock lock(s.lock);
        if (!s.clip.Valid()) return false;
        lc::RouteAsk ask = AskFrom(hull, heading, speed, false);
        if (close) ask.flow = 0.0f;
        /// @note On our tiles their links alone decide: the graph is not asked, so the two never fight over one press.
        if (OursHere(*known, ask.feet)) {
            std::string words;
            const bool  found = OurLink(hull, *known, ask, out, score, words);
            static int  ours  = 0;
            if (ours++ < 300) LOG_INFO("hang: Jump from ({:.0f}, {:.0f}, {:.0f}) at {:.0f}/s{}: {}{}", ask.feet.x, ask.feet.y, ask.feet.z, speed, close ? ", the next thing" : "", words, found ? std::format(" ({:.2f})", score) : "");
            return found;
        }
        const auto         leg = lc::FindLeap(known->field, known->graph, ask, true, s.memory, [&](const lc::RouteLeg& l) { return LeapOf(hull, *known, ask, l, out); });
        if (!leg) return false;
        score = leg->score;
        static int lines = 0;
        if (lines++ < 200) LOG_INFO("hang: Jump from ({:.0f}, {:.0f}, {:.0f}) at {:.0f}/s{}: {} ({:.2f})", ask.feet.x, ask.feet.y, ask.feet.z, speed, close ? ", the next thing" : "", lc::Words(known->graph, *leg), score);
        return true;
    }

    bool Reaim(const Hull& hull, float speed, rail::Leap& leap)
    {
        if (!leap.wall || !hull.valid) {
            rail::Reaim(hull, speed, leap);
            return true;
        }
        const ph::Vec3 feet = Feet(hull), to{ leap.x, leap.y, leap.z };
        const auto     wall = lc::FindWallRun(feet, to, leap.lip, (std::max)(speed, rail::Rules().standingLeap), rail::Launch(), {}, leap.here);
        if (!wall) return false;
        WallLeap(leap, *wall, feet, to);
        return true;
    }

    void GoingOn(const rail::Leap& leap)
    {
        State&           s = S();
        std::scoped_lock lock(s.lock);
        s.step = { true, { leap.x, leap.y, leap.z }, leap.nextTo, Now() };
        LOG_INFO("hang: up on to something {:.0f} high first, for the lip at ({:.0f}, {:.0f}, {:.0f})", leap.z, leap.nextTo.x, leap.nextTo.y, leap.nextTo.z);
    }

    bool GoesOn(const Hull& hull, bool pushing, float stick, float& heading)
    {
        /// @brief How near what she went up on she has to be, how far off that hold the stick may point, and how long it is still meant (seconds).
        constexpr float  kNear = 45.0f, kHigh = 24.0f, kMeant = 1.0f;
        constexpr double kLong = 2.5;
        State&           s = S();
        std::scoped_lock lock(s.lock);
        if (!s.step.set || !hull.valid) return false;
        const ph::Vec3 feet = Feet(hull);
        const bool     on   = std::hypot(feet.x - s.step.at.x, feet.y - s.step.at.y) < kNear && std::fabs(feet.z - s.step.at.z) < kHigh;
        if (Now() - s.step.since > kLong || (!on && Now() - s.step.since > 0.3)) {
            s.step.set = false;
            return false;
        }
        if (!on) return false;
        heading    = std::atan2(s.step.to.x - feet.x, s.step.to.y - feet.y);
        s.step.set = false;
        return pushing && std::fabs(lc::HeadingDelta(stick, heading)) <= kMeant;
    }

    void Approach(const rail::Leap& leap)
    {
        State&           s = S();
        std::scoped_lock lock(s.lock);
        End(s, "another");
        /// @note The launch itself has let go of the hold by now (EnterAirborne), in this same step.
        constexpr double kJust = 0.05;
        s.hung                 = !leap.wall && Now() - s.leftAt < kJust;
        s.phase = Phase::Flying, s.lip = leap.lip, s.to = { leap.x, leap.y, leap.z }, s.left = s.air = leap.airTime, s.toWall = leap.wall ? leap.toWall : -1.0f, s.up = leap.up, s.kept = leap.wall ? leap.left : 0.0f, s.since = Now();
        g_busy.store(true, std::memory_order_release);
        /// @note Her hands go to the hold: whatever she holds is put away on the way.
        if (!leap.wall) motion::FreeHands(RE::PlayerCharacter::GetSingleton(), leap.airTime);
        if (s.hung) LOG_INFO("hang: from one hold to the next");
        /// @note Her leap to a hold is the graph's step as an NPC's is (P1.6): a Leap that arrives hanging, its catch from the air begun so that
        ///       her hands close as she gets there, or from a hold by its way on the wall (0 up, round to her right), as CharTravel's.
        if (const RE::Actor* player = RE::PlayerCharacter::GetSingleton(); !leap.wall && ByGraph(player) && sequence::Listening(player, "Traversal", "Leap")) {
            constexpr float    kEighth  = 0.785398163f;
            const float        wallward = std::atan2(-leap.lip.nx, -leap.lip.ny);
            const ph::Vec3&    from     = s.fromLip.at;
            const float        side = (leap.lip.at.x - from.x) * std::cos(wallward) - (leap.lip.at.y - from.y) * std::sin(wallward), rise = leap.lip.at.z - from.z;
            const int          way  = ((static_cast<int>(std::lround(std::atan2(side, rise) / kEighth)) % 8) + 8) % 8;
            const RE::NiPoint3 at   = player->GetPosition();
            hky::locomotion::SeqStep step;
            step.kind   = "Leap";
            step.fields = { { "target", std::array<float, 4>{ leap.x, leap.y, leap.z, 0.0f } }, { "rise", leap.z - at.z }, { "facing", wallward }, { "hold", false },
                            { "arrival", std::int32_t{ 2 } }, { "from", std::int32_t{ s.hung ? 2 : 0 } }, { "free", !leap.lip.wall }, { "airTime", leap.airTime },
                            { "clip", std::int32_t{ s.hung ? 1 + way : 0 } } };
            if (!s.hung && s.clip.Valid()) step.fields.emplace_back("clipStart", (std::max)(0.0f, s.clip.grip - leap.airTime));
            std::vector<hky::locomotion::SeqStep> steps;
            steps.push_back(std::move(step));
            sequence::Send(player, "Traversal", { 1, std::move(steps), [](const hky::locomotion::SeqReply& r) {
                                                     LOG_INFO("hang: her leap to a hold through the graph {}{}", r.outcome == hky::locomotion::SeqReply::Outcome::Done ? "done" : "failed",
                                                              r.why.empty() ? std::string() : std::format(" ({})", r.why));
                                                 } });
            s.leapSent = s.viaStep = true;
        }
        LOG_INFO("hang: {} for a lip at ({:.0f}, {:.0f}, {:.0f}), {}, {:.2f} s away", leap.wall ? "goes up the wall" : "leaps", leap.lip.at.x, leap.lip.at.y, leap.lip.at.z, leap.lip.wall ? "a wall under it" : "nothing under it", leap.airTime);
    }

    /// @note Each registers the count as well: its frame hook does so only while parkour is on, and the dragon and the new parkour read them
    ///       with it off. It counts from the first call.
    std::uint32_t JumpPresses()
    {
        Presses::Get().Register();
        return Presses::Get().Jumps();
    }
    std::uint32_t SneakPresses()
    {
        Presses::Get().Register();
        return Presses::Get().Sneaks();
    }

    bool Grab(const Hull& hull, const ph::Vec3& velocity, float from, float dt, bool leftEdge)
    {
        /// @brief How far off where she would hang from it she may be: an arm's play; and how much over where she left the ground a lip has to
        ///        be (units): the edge she walked or leapt off is not caught again.
        constexpr float kReach = 24.0f, kUnder = 30.0f, kOver = 20.0f;
        /// @brief Down to hang (the user's, 2026-12-20): with the careful trigger held, the edge she went off is caught as she goes under
        ///        it, this far out from it at the most and this far under it at the least, where the arc off it lands far enough down
        ///        (HangsOver). Without the trigger the edge she leaves is hers to leave.
        constexpr float kEdgeReach = 80.0f, kEdgeUnder = 10.0f;
        /// @brief After a let-go, holds this near the one let go of (units, level and in height) are left alone this long (seconds): she is
        ///        still where she hung from it, and would be caught again at once (the review). A lower hold still catches her.
        constexpr float  kLetGoNear = 40.0f, kLetGoHeight = 30.0f;
        constexpr double kLetGoFor  = 0.5;
        if (!rail::On() || !hull.valid || !hull.world || !hull.collidable || velocity.z >= 0.0f) return false;
        const auto     known = nodes::Known();
        const ph::Vec3 feet  = Feet(hull);
        if (!known || !OursHere(*known, feet)) return false;
        State&           s = S();
        std::scoped_lock lock(s.lock);
        if (s.phase != Phase::None || !s.clip.Valid()) return false;
        const lc::HoldTunables holds;
        const lc::LipPoint*    best = nullptr;
        float                  near_ = kReach;
        const bool             down  = careful::Held();
        bool                   back  = false;   ///< the one had is the edge she went off
        const bool             fresh = s.letGo && Now() - s.leftAt < kLetGoFor;
        known->HoldsNear(feet.x, feet.y, 64.0f, [&](const lc::LipPoint& p) {
            if (fresh && std::hypot(p.at.x - s.fromLip.at.x, p.at.y - s.fromLip.at.y) < kLetGoNear && std::fabs(p.at.z - s.fromLip.at.z) < kLetGoHeight) return;
            if (std::fabs(p.at.z - from) < kOver) {
                const float outward = (feet.x - p.at.x) * p.nx + (feet.y - p.at.y) * p.ny;
                /// @note Only off an edge she walked or jumped off: launched (after a let-go), `from` is no edge she just left, and the
                ///       edge's catch, with no limit under it, would pull her back up to the hold she let go of (the review).
                if (!leftEdge || !down || back || outward <= 0.0f || outward > kEdgeReach || feet.z > p.at.z - kEdgeUnder) return;
                if (!lc::HangsOver(lc::FallUnder(known->field, p, std::hypot(velocity.x, velocity.y), rail::Launch().fallGravity))) return;
                best = &p, back = true;
                return;
            }
            if (back || p.at.z < from + kOver) return;
            const ph::Vec3 to = lc::HangFrom(p, holds);
            const float    off = std::hypot(feet.x - to.x, feet.y - to.y), above = feet.z - to.z;
            if (off >= near_ || above > (std::max)(3.0f, -velocity.z * dt) || above <= -kUnder) return;
            if ((feet.x - p.at.x) * p.nx + (feet.y - p.at.y) * p.ny <= 0.0f) return;
            best = &p, near_ = off;
        });
        if (!best) return false;
        lc::LipPoint lip = *best;
        if (!Room(platform::physics::GameWorld(hull.world, kHangTag), SceneryFilter(*hull.collidable), hull, lip, holds)) return false;
        s.lip = lip, s.to = lc::HangFrom(lip, holds);
        const auto top = Caught(s, feet, velocity);
        if (back) LOG_INFO("hang: down to hang from the edge she went off, careful");
        LOG_INFO("hang: caught our hold on the way down at ({:.0f}, {:.0f}, {:.0f}), {:.0f} off, falling at {:.0f}/s; {}", lip.at.x, lip.at.y, lip.at.z, near_, -velocity.z,
                 top.room ? std::format("room on top, {:.0f} in", top.in) : std::string("no room on top"));
        return true;
    }

    bool Down(const Hull& hull, const ph::Vec3& velocity)
    {
        /// @brief How near her feet the edge she walked off is: along it, out past it (she is just over it) and up or down.
        constexpr float kNear = 64.0f, kOut = 60.0f, kIn = 10.0f, kLevel = 20.0f;
        const RE::Actor* player = RE::PlayerCharacter::GetSingleton();
        if (!rail::On() || !hull.valid || !hull.world || !hull.collidable || !careful::Held() || !ByGraph(player) || !sequence::Listening(player, "Traversal", "Down")) return false;
        const auto     known = nodes::Known();
        const ph::Vec3 feet  = Feet(hull);
        if (!known || !OursHere(*known, feet)) return false;
        State&           s = S();
        std::scoped_lock lock(s.lock);
        if (s.phase != Phase::None || !s.clip.Valid()) return false;
        const lc::HoldTunables holds;
        const lc::LipPoint*    best    = nullptr;
        float                  nearest = kOut;
        const float            speed   = std::hypot(velocity.x, velocity.y);
        known->HoldsNear(feet.x, feet.y, kNear, [&](const lc::LipPoint& p) {
            const float outward = (feet.x - p.at.x) * p.nx + (feet.y - p.at.y) * p.ny;
            if (std::fabs(p.at.z - feet.z) >= kLevel || outward <= -kIn || std::fabs(outward) >= nearest) return;
            if (!lc::HangsOver(lc::FallUnder(known->field, p, speed, rail::Launch().fallGravity))) return;
            best = &p, nearest = std::fabs(outward);
        });
        if (!best) return false;
        lc::LipPoint lip = *best;
        if (!Room(platform::physics::GameWorld(hull.world, kHangTag), SceneryFilter(*hull.collidable), hull, lip, holds)) return false;
        s.lip = lip, s.to = lc::HangFrom(lip, holds);
        const float wallward = std::atan2(-lip.nx, -lip.ny);
        hky::locomotion::SeqStep step;
        step.kind   = "Down";
        step.fields = { { "target", std::array<float, 4>{ s.to.x, s.to.y, s.to.z, 0.0f } }, { "rise", s.to.z - feet.z }, { "facing", wallward }, { "hold", false },
                        { "arrival", std::int32_t{ 2 } }, { "from", std::int32_t{ 0 } }, { "free", !lip.wall }, { "clip", std::int32_t{ 0 } } };
        std::vector<hky::locomotion::SeqStep> steps;
        steps.push_back(std::move(step));
        sequence::Send(player, "Traversal", { 1, std::move(steps), [](const hky::locomotion::SeqReply& r) {
                                                 LOG_INFO("hang: her way down to the hang through the graph {}{}", r.outcome == hky::locomotion::SeqReply::Outcome::Done ? "done" : "failed",
                                                          r.why.empty() ? std::string() : std::format(" ({})", r.why));
                                             } });
        s.phase = Phase::Down, s.since = s.sentAt = Now(), s.followed = false, s.leapSent = s.viaStep = true;
        g_busy.store(true, std::memory_order_release);
        motion::FreeHands(RE::PlayerCharacter::GetSingleton(), 0.5f);
        LOG_INFO("hang: careful, down to hang from the edge at ({:.0f}, {:.0f}, {:.0f}), through the graph", lip.at.x, lip.at.y, lip.at.z);
        return true;
    }

    Downs DownStep(const Hull& hull, bool follows)
    {
        /// @brief How long the graph has to take her down before she falls instead (and Grab may catch the edge).
        constexpr double kTakes = 0.4;
        State&           s = S();
        std::scoped_lock lock(s.lock);
        if (s.phase != Phase::Down) return Downs::None;
        if (follows) {
            if (!std::exchange(s.followed, true)) LOG_INFO("hang: the graph's warp carries her down to the hang");
            return Downs::Going;
        }
        if (s.followed) {
            Caught(s, Feet(hull), {});
            LOG_INFO("hang: the graph's warp has her hanging from the edge");
            return Downs::Hangs;
        }
        if (Now() - s.sentAt <= kTakes) return Downs::Going;
        LOG_INFO("hang: the graph never carried her down; she falls");
        End(s, "the graph never took her down");
        return Downs::Falls;
    }

    bool Reached(const Hull& hull, const ph::Vec3& velocity, float left, float dt)
    {
        /// @brief How far off it she may be and still have it: an arm's play. And how late.
        constexpr float kReach = 24.0f, kUnder = 30.0f, kLate = 0.2f;
        if (!hull.valid) return false;
        State&           s = S();
        std::scoped_lock lock(s.lock);
        if (s.phase != Phase::Flying) return false;
        s.left              = left;
        const ph::Vec3 feet = Feet(hull);
        const float    off  = std::hypot(feet.x - s.to.x, feet.y - s.to.y), above = feet.z - s.to.z;
        if (velocity.z <= 0.0f && off < kReach && above <= (std::max)(3.0f, -velocity.z * dt) && above > -kUnder) {
            const auto top = Caught(s, feet, velocity);
            /// @note Whether the game holds her weapon put away once a sheathe was cut short for this hold (motion::FreeHands): its own state, read back.
            if (const auto* player = RE::PlayerCharacter::GetSingleton())
                LOG_INFO("hands: at the hold the game has her weapon {} (state {})", player->AsActorState()->IsWeaponDrawn() ? "OUT" : "away",
                         static_cast<int>(player->AsActorState()->GetWeaponState()));
            LOG_INFO("hang: caught it, {:.0f} off and {:+.0f} high, falling at {:.0f}/s; {}", off, above, -velocity.z, top.room ? std::format("room on top, {:.0f} in", top.in) : std::string("no room on top"));
            return true;
        }
        if (left < -kLate) {
            LOG_INFO("hang: missed it by {:.0f}, {:+.0f} high", off, above);
            End(s, "missed");
        }
        return false;
    }

    lc::HangMove Step(const Hull& hull, float dt, ph::Vec3& velocity, rail::Leap& leap)
    {
        State&       s = S();
        lc::HangInput in;
        rail::Stick(in.pushing, in.stick);
        const auto       known = nodes::Known();
        std::scoped_lock lock(s.lock);
        if (s.phase != Phase::Hanging || !hull.valid) return lc::HangMove::Drop;
        KeepRound(s, in);
        const std::uint32_t jumps = Presses::Get().Jumps(), sneaks = Presses::Get().Sneaks();
        in.jump = jumps != std::exchange(s.jumps, jumps), in.sneak = sneaks != std::exchange(s.sneaks, sneaks);
        if (const bool ours = known && OursHere(*known, s.lip.at); known && known != s.on && s.hang.On(HoldsIn(*known, ours))) {
            if (!s.on) LOG_INFO("hang: {} ({})", s.hang.Hands().Known() ? "has a hold to go along" : "no hold known to go along", ours ? "our tiles' holds" : "the node graph's");
            s.on = known, s.onOurs = ours;
        }
        const platform::physics::GameWorld physics(hull.world, kHangTag);
        const ph::QueryFilter              filter = SceneryFilter(*hull.collidable);
        const lc::HoldTunables             holds;
        lc::HangWorld                      world;
        /// @note Those of the world her hold was found in: its numbers are that one's.
        if (s.on) world.hands.holds = HoldsIn(*s.on, s.onOurs), world.hands.reaches = ReachesIn(*s.on, s.onOurs);
        world.hands.lip  = [&](lc::LipPoint& lip) { return Exact(physics, filter, lip); };
        world.hands.room = [&](const lc::LipPoint& body) { return InTheWay(physics, filter, hull, body, holds) <= 0.0f; };
        if (known) world.top = [&](const lc::LipPoint& lip) { return lc::TopBehind(known->field, lip, lc::HangEnds(s.clip)); };
        if (s.asked > 0.0f && !in.jump) {
            s.asked -= dt;
            if (s.hang.Hands().Still()) in.jump = true, s.asked = 0.0f;
        }
        if (std::exchange(s.up, false)) {
            /// @brief How much quicker over it she is with run left. With the stick let go or turned off the wall by then she hangs there.
            constexpr float kHaste = 1.7f;
            const bool      runs   = s.kept > 0.0f;
            const bool      meant  = !runs || (in.pushing && std::fabs(lc::HeadingDelta(in.stick, s.hang.Facing())) <= lc::HangTunables{}.away);
            if (meant && !s.hang.Climb(world, runs ? kHaste : 1.0f)) LOG_INFO("hang: no room on top after all; she hangs there");
            s.over = runs && s.hang.Climbing();
            if (s.over) LOG_INFO("hang: and on over it, {:.0f}/s of her run left", s.kept);
        }
        const bool   against = s.hang.Against();
        lc::HangMove move    = s.hang.Step(s.clip, in, Feet(hull), dt, velocity, world);
        s.lip                = s.hang.Lip();
        if (const int changed = s.hang.Hands().Changed(); changed != s.changed) {
            static int lines = 0;
            if (lines++ < 200) LOG_INFO("hang: by hand to another hold, at ({:.0f}, {:.0f}, {:.0f})", s.lip.at.x, s.lip.at.y, s.lip.at.z);
            s.changed = changed;
        }
        /// @brief Seconds at the end of what her hands get to, the stick still on, before she leaps; and how far down such a leap may go.
        constexpr float kStuck = 0.35f, kAgain = 0.5f, kDown = 60.0f;
        s.stuck = move == lc::HangMove::Stay && in.pushing && s.hang.Hands().Stuck() && LeapOn() ? s.stuck + dt : 0.0f;
        if (s.stuck > kStuck && known) {
            s.stuck         = kStuck - kAgain;
            const float off = std::fabs(lc::HeadingDelta(in.stick, s.hang.Facing())), here = Feet(hull).z;
            /// @note Never away from the wall by herself; and up, when up is what the stick asks.
            const lc::RouteAsk ask = AskFrom(hull, in.stick, 0.0f, true);
            if (off < 2.2f && lc::FindLeap(known->field, known->graph, ask, true, s.memory, [&](const lc::RouteLeg& l) {
                    return (off < lc::HangTunables{}.toward ? l.at.z > here + 8.0f : l.at.z > here - kDown) && LeapOf(hull, *known, ask, l, leap);
                })) {
                LOG_INFO("hang: no hand gets further and the stick is held: she leaps on");
                return lc::HangMove::Leap;
            }
        }
        if (const int way = s.hang.Way(), shut = s.hang.Hands().Shut(); way != s.way || shut != s.shut) {
            static int lines = 0;
            if (lines++ < 200 && (way || shut))
                LOG_INFO("hang: {} to her {} from ({:.0f}, {:.0f}, {:.0f}), facing {:.2f}", shut ? "no going on" : "goes along", (shut ? shut : way) > 0 ? "right" : "left", s.lip.at.x, s.lip.at.y, s.lip.at.z, s.hang.Facing());
            s.way = way, s.shut = shut;
        }
        if (s.hang.Against() && !against) LOG_INFO("hang: something keeps her {:.0f} from where she would hang; she stays there", s.hang.Off());
        if (move == lc::HangMove::Stay) SendCorner(s, hull);
        if (move == lc::HangMove::Leap) {
            const float facing = s.hang.Facing();
            /// @note Up is what Jump means with the stick at the wall or at rest: by hand to what is over her where a hand gets to it, a rail over
            ///       the floor she hangs from, before any leap.
            if (!in.pushing || std::fabs(lc::HeadingDelta(in.stick, facing)) <= lc::HangTunables{}.toward) {
                constexpr float kWaits = 0.6f;
                const bool      moving = !s.hang.Hands().Still(), up = !moving && s.hang.Up(world);
                if (moving) s.asked = kWaits;
                if (up) LOG_INFO("hang: up by hand to what is over her, from ({:.0f}, {:.0f}, {:.0f})", s.lip.at.x, s.lip.at.y, s.lip.at.z);
                if (up) SendReach(s, hull);
                if (moving || up) {
                    move  = s.hang.Step(s.clip, { in.pushing, in.stick }, Feet(hull), dt, velocity, world);
                    s.lip = s.hang.Lip();
                    return move;
                }
            }
            const lc::RouteAsk ask = AskFrom(hull, in.pushing ? in.stick : facing, 0.0f, true);
            if (known && lc::FindLeap(known->field, known->graph, ask, true, s.memory, [&](const lc::RouteLeg& l) { return LeapOf(hull, *known, ask, l, leap); })) return move;
            if (in.pushing && std::fabs(lc::HeadingDelta(in.stick, facing)) > lc::HangTunables{}.away) {
                /// @brief Off the wall by herself, with no place that way (units/s).
                constexpr float kOut = 260.0f, kUp = 240.0f;
                leap      = {};
                leap.what = "off the wall", leap.vz = kUp, leap.airTime = 0.4f, leap.vx = kOut * std::sin(in.stick), leap.vy = kOut * std::cos(in.stick);
                return move;
            }
            /// @note Nowhere to leap to and the stick not away: up.
            if (!s.hang.Climb(world)) LOG_INFO("hang: Jump, but {}, and no hold that way", s.hang.Hands().Still() ? "there is no room on top" : "a hand is on its way");
            move = s.hang.Step(s.clip, { in.pushing, in.stick }, Feet(hull), dt, velocity, world);
        }
        if (move != s.was) {
            if (move == lc::HangMove::Climb) LOG_INFO("hang: climbs up");
            s.was = move;
        }
        /// @note Her climb up is the graph's step as an NPC's is (P1.6): Climb, from a hang to stand where the coded climb would end.
        if (s.hang.Climbing() && s.sent != State::Sent::Climb && s.clip.Valid()) {
            if (const RE::Actor* player = RE::PlayerCharacter::GetSingleton(); player && sequence::Listening(player, "Traversal", "Climb")) {
                const lc::LipPoint& lip  = s.hang.Lip();
                const ph::Vec3      end  = lc::HangFeet(s.clip, lip, s.hang.Top(), s.clip.over), feet = Feet(hull);
                const float         wallward = std::atan2(-lip.nx, -lip.ny);
                hky::locomotion::SeqStep step;
                step.kind   = "Climb";
                step.fields = { { "target", std::array<float, 4>{ end.x, end.y, end.z, 0.0f } }, { "rise", end.z - feet.z }, { "facing", wallward },
                                { "hold", false }, { "arrival", std::int32_t{ 0 } }, { "from", std::int32_t{ 2 } }, { "free", !lip.wall }, { "clip", std::int32_t{ 0 } } };
                std::vector<hky::locomotion::SeqStep> steps;
                steps.push_back(std::move(step));
                sequence::Send(player, "Traversal", { 1, std::move(steps), [](const hky::locomotion::SeqReply& r) {
                                                         LOG_INFO("hang: her climb up through the graph {}{}", r.outcome == hky::locomotion::SeqReply::Outcome::Done ? "done" : "failed",
                                                                  r.why.empty() ? std::string() : std::format(" ({})", r.why));
                                                     } });
                s.sent = State::Sent::Climb, s.followed = false, s.sentAt = Now();
                LOG_INFO("hang: her climb up goes to the graph, to stand at ({:.0f}, {:.0f}, {:.0f})", end.x, end.y, end.z);
            }
        }
        return move;
    }

    lc::HangMove Graph(lc::HangMove move, bool follows)
    {
        /// @brief How long the graph has to take her move before the coded one carries her.
        constexpr double kTakes = 0.4;
        using Sent = State::Sent;
        State&           s = S();
        std::scoped_lock lock(s.lock);
        if (s.sent == Sent::None) return move;
        const bool  climb = s.sent == Sent::Climb, corner = s.sent == Sent::Corner;
        const char* what  = climb ? "climb up" : corner ? "round the corner" : "reach";
        if (follows) {
            if (!std::exchange(s.followed, true)) LOG_INFO("hang: the graph's warp carries her {}", what);
            return climb ? lc::HangMove::Climb : move;
        }
        if (s.followed) {
            s.sent = Sent::None, s.followed = false;
            /// @note A reach or a corner ends with her hanging there by the step's own end, as before: not told again. A climb ends standing.
            if (!climb) s.told = Told::Hang;
            TellGraph("TR_StepDone");
            LOG_INFO("hang: the graph's warp has her {}", climb ? "up" : corner ? "round the corner" : "at the hold over her");
            return climb ? lc::HangMove::Up : move;
        }
        /// @note One the graph never carried ends as the coded one does: stood up, both hands on the hold over her, or round the corner.
        if (Now() - s.sentAt > kTakes && (climb ? move == lc::HangMove::Up : corner ? s.cornerWay == 0 : s.hang.Hands().Still())) {
            s.sent = Sent::None;
            if (!climb) s.told = Told::Hang;
            TellGraph("TR_StepDone");
            LOG_INFO("hang: the graph never carried her {}; the coded one did", what);
        }
        return move;
    }

    void Leave(const char* why, bool letGo)
    {
        if (!Busy()) return;
        State&           s = S();
        std::scoped_lock lock(s.lock);
        const bool hung = s.phase == Phase::Hanging;
        End(s, why);
        s.letGo = letGo && hung;
    }

    float Lean() { return g_lean.load(std::memory_order_relaxed); }

    bool LeapOn() { return LeapOnFlag().load(std::memory_order_relaxed); }
    void SetLeapOn(bool on)
    {
        if (LeapOnFlag().exchange(on, std::memory_order_relaxed) == on) return;
        core::debug::SetValue("Character", "bLeapOn", on ? "true" : "false");
        LOG_INFO("config: leaping on by herself is {}", on ? "on" : "off");
    }

    void Play(RE::Actor& actor, const lc::HangPose& pose, float main)
    {
        static constexpr const char* kOn[] = { "TR_HangMainOn", "TR_HangIdleOn", "TR_HangStepOn", "TR_HangLeapOn" };
        SetGraphFloat(&actor, "TR_HangTime", std::clamp(main, 0.0f, 1.0f));
        for (std::size_t i = 0; i < 4; ++i) SetGraphFloat(&actor, kOn[i], pose.on[i]);
        SetGraphFloat(&actor, "TR_HangStepTime", pose.stepTime), SetGraphFloat(&actor, "TR_HangLeapTime", pose.leapTime);
        SetGraphInt(&actor, "TR_HangIdleClip", pose.idleClip), SetGraphInt(&actor, "TR_HangStepClip", pose.stepClip);
        const bool wrote = SetGraphInt(&actor, "TR_HangLeapClip", pose.leapClip);
        static std::atomic<bool> logged{ false };
        if (!logged.exchange(true)) LOG_INFO("hang: what she plays is {}", wrote ? "written to the graph" : "NOT in the graph (an older Advanced Locomotion)");
    }

    bool LipNow(const Hull& hull, lc::LipPoint& lip)
    {
        if (!hull.world || !hull.collidable) return false;
        const platform::physics::GameWorld physics(hull.world, kHangTag);
        return Exact(physics, SceneryFilter(*hull.collidable), lip);
    }

    const lc::HangClip* Clip()
    {
        static std::atomic<bool> read{ false };
        State&                   s = S();
        if (!read.load(std::memory_order_acquire)) {
            std::scoped_lock lock(s.lock);
            if (!s.clip.Valid()) return nullptr;
            read.store(true, std::memory_order_release);
        }
        return &s.clip;
    }

    bool Busy() { return g_busy.load(std::memory_order_acquire); }
    bool Holding() { return g_holding.load(std::memory_order_acquire); }

    bool Steer(move::State& state, move::Input& in)
    {
        if (!Busy()) return false;
        State&           s = S();
        std::scoped_lock lock(s.lock);
        if (s.phase == Phase::None) return false;
        if (s.phase == Phase::Hanging) {
            /// @note What is left of her run she has again as she stands on it: the ground states take their speed from here.
            const float keeps = s.over && in.haveStick ? s.kept : 0.0f;
            state.vx = -s.lip.nx * keeps, state.vy = -s.lip.ny * keeps;
        }
        state.desiredYaw = std::numeric_limits<float>::quiet_NaN();
        in.mode = move::Mode::Orient, in.haveStick = in.haveTarget = in.turnInPlace = in.carve = in.snap = false, in.stickRate = 0.0f;
        return true;
    }

    void Face(move::State& state, float heading, float dt)
    {
        /// @brief Fast enough to be round before the hands are on (radians/s).
        constexpr float kTurn = 12.0f;
        if (!Busy()) return;
        State&           s = S();
        std::scoped_lock lock(s.lock);
        if (s.phase == Phase::None) return;
        state.yaw     = heading + std::clamp(lc::HeadingDelta(std::atan2(-s.lip.nx, -s.lip.ny), heading), -kTurn * dt, kTurn * dt);
        state.yawRate = 0.0f;
    }

    bool Hands(std::array<lc::HandAnswer, 2>& out)
    {
        /// @brief Each hand this far to its side, this far in over the lip, and the seconds they take to come on and go off.
        constexpr float kSide = 20.0f, kIn = 3.0f, kOn = 0.12f, kOff = 0.25f;
        if (!Busy()) return false;
        State&           s = S();
        std::scoped_lock lock(s.lock);
        if (s.phase == Phase::None || s.phase == Phase::Down) return false;   ///< on the way down the clip has her hands
        /// @note The hold plants her hands whatever the graph plays: the hand IK is what drives the climbing (the user's, 2026-12-21; a fade
        ///       that gave the hands to the graph's clips during steps and shimmies misaligned everything, the 08:32 run).
        const float weight = s.phase == Phase::Flying ? std::clamp(1.0f - s.left / kOn, 0.0f, 1.0f) : std::clamp(1.0f - (s.hang.Time() - s.clip.letGo) / kOff, 0.0f, 1.0f);
        const float fx = -s.lip.nx, fy = -s.lip.ny;
        for (std::size_t i = 0; i < 2; ++i) {
            const float apart = lc::HandApart(s.lip.grip, kSide), side = i ? apart : -apart;
            out[i]            = {};
            out[i].weight = weight, out[i].held = weight > 0.0f, out[i].kind = lc::HoldKind::Top, out[i].normal = { 0.0f, 0.0f, 1.0f };
            out[i].at = { s.lip.at.x + fx * kIn + fy * side, s.lip.at.y + fy * kIn - fx * side, s.lip.at.z + 1.0f };
            /// @brief On a post, flat on its side and round it.
            const auto grips = [&](const ph::Vec3& at, float nx, float ny) { out[i].kind = lc::HoldKind::Face, out[i].normal = { nx, ny, 0.0f }, out[i].at = at; };
            if (s.lip.grip > 0.0f) {
                const float turn = side / s.lip.grip, nx = s.lip.nx * std::cos(turn) - s.lip.ny * std::sin(turn), ny = s.lip.ny * std::cos(turn) + s.lip.nx * std::sin(turn);
                grips({ s.lip.at.x + (nx - s.lip.nx) * s.lip.grip, s.lip.at.y + (ny - s.lip.ny) * s.lip.grip, s.lip.at.z }, nx, ny);
            }
            if (s.phase != Phase::Hanging) continue;
            /// @note From the catch on each is planted for itself, and moves by itself.
            const lc::Shimmy::Hand& h = s.hang.Hands().Hands()[i];
            if (h.grip > 0.0f) grips(h.at, h.nx, h.ny);
            else out[i].kind = lc::HoldKind::Top, out[i].normal = { 0.0f, 0.0f, 1.0f }, out[i].at = { h.at.x - h.nx * kIn, h.at.y - h.ny * kIn, h.at.z + 1.0f };
        }
        return true;
    }

}  // namespace CB::feature::controller::hang
