#include "PCH.h"

#include "CharMoves.h"

#include "CharCareful.h"

#include "CharGraph.h"
#include "CharMotionMatching.h"
#include "CharParkourCells.h"

#include <core/debug/Settings.h>
#include <hky/locomotion/Beam.h>
#include <hky/locomotion/ParkourRun.h>
#include <hky/locomotion/TraversalCheck.h>
#include <platform/physics/GameGraph.h>
#include <platform/physics/GameWorld.h>
#include <platform/thread/Thread.h>

#include <BSHavok/bhkCharacterController.h>
#include <Physics/Collide/Agent/Collidable/hkpCollidable.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <mutex>
#include <numbers>
#include <optional>
#include <string>
#include <utility>
#include <vector>

/// @note Declared here as CharDragon.cpp does: CharHang.h and CharRail.h bring Holds.h, whose Hold clashes with Hop.h's.
namespace CB::feature::controller::hang {
    std::uint32_t JumpPresses();
    std::uint32_t SneakPresses();
}
namespace CB::feature::controller::rail {
    bool StickAxes(float& x, float& y);
}
namespace CB::feature::input {
    double GameClock();
}

namespace CB::feature::controller::moves {

    namespace {
        namespace hp = hky::physics;
        namespace lc = hky::locomotion;

        constexpr float k = hp::kHavokToGame;

        /// @brief Seconds of the game without a step of hers, or a jump of her body in one (units), after which she was put elsewhere.
        constexpr double kGone = 0.5;
        constexpr float  kPut  = 400.0f;
        /// @brief Her body further than this from where the move has her for that long (units, seconds): something holds it, and the move is over.
        constexpr float kStuckOff = 80.0f, kStuckFor = 0.4f;
        /// @brief A move that ends on her feet is over once her body is this near its place, or this long after (units, seconds).
        constexpr float kThere = 4.0f, kSettle = 0.15f;
        /// @brief The most her body is asked to go to catch up with the move (units/s).
        constexpr float kFastest = 2000.0f;
        /// @brief An update of the run longer than this is told in the log (milliseconds).
        constexpr double kSlow = 2.0;
        /// @brief The rays an update may cast besides the place graph's own test: the game stops answering picks once their time in a frame is
        ///        spent, her floor's among them.
        constexpr int   kRays = 48;
        /// @brief What her capsule already touches where a sweep starts is not in her way, this deep (units): she stands and hangs against things.
        constexpr float kTouches = 6.0f;

        hp::Vec3 Add(const hp::Vec3& a, const hp::Vec3& b) { return { a.x + b.x, a.y + b.y, a.z + b.z }; }
        hp::Vec3 Sub(const hp::Vec3& a, const hp::Vec3& b) { return { a.x - b.x, a.y - b.y, a.z - b.z }; }
        hp::Vec3 Mul(const hp::Vec3& a, float s) { return { a.x * s, a.y * s, a.z * s }; }
        float    Len(const hp::Vec3& a) { return std::sqrt(a.x * a.x + a.y * a.y + a.z * a.z); }

        platform::physics::QueryTag kMovesTag{ "char.moves" };

        struct State {
            std::mutex                        lock;
            lc::HopBody                       body;
            cells::ParkourCells               cells{ body };
            std::optional<lc::ParkourRun>     run;
            Hull                              hull;   ///< this step's: the world's queries read it, inside Update alone
            int                               rays = 0;
            bool                              spent = false;
            std::optional<lc::TraversalResult> front;  ///< the last press's first look ahead, for the log
            bool                              fresh = false;

            double        clock = 0.0, steppedAt = -1.0;
            std::uint32_t jumps = 0, sneaks = 0;
            bool          counted = false;   ///< the presses before her first step are nobody's
            bool          built = true, answers = true, told = false;
            hp::Vec3      feet;              ///< her body's, last step
            hp::Vec3      want;              ///< where the move had her at the end of it
            bool          has = false;
            float         stuck = 0.0f, worst = 0.0f;
            std::optional<hp::Vec3> settle;  ///< the place her body still goes to after a move onto her feet
            float         settling = 0.0f;
            hp::Vec3      after;             ///< ... and her velocity then
            float         heading = 0.0f;

            /// @brief The event her graph was sent last, until a clip answers it.
            std::string   asked;
            double        askedAt = 0.0;
            std::uint32_t wasPlay = 0;
            std::string   wasClip;

            int           slow = 0;          ///< looks over kSlow since the last line about them ...
            double        slowest = 0.0, slowAt = 0.0;

            int           noRoom = -1;       ///< the hold the last line about a climb with no room was about

            std::string   doing;             ///< the move under way, for its end's line

            std::mutex    shownLock;
            float         shownHeading = 0.0f;
            std::array<lc::HandAnswer, 2> hands;
            std::string   lose;              ///< Lose's why, until the next step
            std::optional<lc::Beam> beam;    ///< the one she stands on, for the player's frame and the ground step
            float         beamSpeed = 0.0f;  ///< hers along the ground there (units/s)
            int           beamWay   = 0;     ///< which way along it the stick meant last
        };
        State& S()
        {
            static State s;
            return s;
        }
        std::atomic<bool>   g_on{ false };
        std::atomic<bool>   g_beam{ false };   ///< she walks on a beam: her graph is in its moves
        /// @brief The game's clock at her last step: with none for kGone she is on nothing, whatever took her controller without a word.
        std::atomic<double> g_stepped{ -1.0 };

        /// @brief A save loaded ends her move: the game's clock stands still behind the loading screen, so the loaded game would carry it on.
        class LoadEnds final : public RE::BSTEventSink<RE::TESLoadGameEvent> {
        public:
            static LoadEnds& Get()
            {
                static LoadEnds l;
                return l;
            }
            void Register()
            {
                if (m_registered.load(std::memory_order_acquire)) return;
                auto* events   = RE::ScriptEventSourceHolder::GetSingleton();
                bool  expected = false;
                if (events && m_registered.compare_exchange_strong(expected, true)) events->AddEventSink<RE::TESLoadGameEvent>(this);
            }
            RE::BSEventNotifyControl ProcessEvent(const RE::TESLoadGameEvent*, RE::BSTEventSource<RE::TESLoadGameEvent>*) override
            {
                Lose("a save was loaded");
                return RE::BSEventNotifyControl::kContinue;
            }

        private:
            std::atomic<bool> m_registered{ false };
        };

        /// @brief Her capsule with her feet at `feet`, and the filter she looks at the scenery with.
        struct Body {
            explicit Body(const Hull& hull) :
                world(hull.world, kMovesTag), live(hull.collidable), filter(SceneryFilter(*hull.collidable)),
                up((hull.collidable->getTransform().getTranslation()(2) - hull.feetZ) * k)
            {
                filter.rejectLeaving = true, filter.startTolerance = kTouches;
            }
            [[nodiscard]] hp::ShapeRef Shape() const { return hp::ShapeRef(hp::ShapeRef{}, &live); }

            platform::physics::GameWorld world;
            platform::physics::LiveShape live;
            hp::QueryFilter              filter;
            float                        up;   ///< the capsule's origin over her feet
        };

        bool Queries(const Hull& hull) { return hull.valid && hull.world && hull.collidable; }

        bool Clear(State& s, const hp::Vec3& from, const hp::Vec3& to)
        {
            if (!Queries(s.hull)) return true;
            const Body           body(s.hull);
            hp::Transform        at;
            std::vector<hp::Hit> hits;
            at.position = Add(from, { 0.0f, 0.0f, body.up });
            body.world.CastShape(body.Shape(), at, Add(to, { 0.0f, 0.0f, body.up }), body.filter, hits);
            return hits.empty();
        }

        lc::TraversalResult Front(State& s, const hp::Vec3& feet, float heading, float speed)
        {
            if (!Queries(s.hull)) return {};
            const Body         body(s.hull);
            lc::TraversalQuery q;
            q.world = &body.world, q.filter = SceneryFilter(*s.hull.collidable), q.hull = body.Shape(), q.hullOffset = body.up, q.radius = s.hull.radius * k;
            q.feetX = feet.x, q.feetY = feet.y, q.feetZ = feet.z, q.heading = heading, q.forwardSpeed = speed;
            q.t.floorReach = 200.0f;   // as BodySweep::Front
            lc::TraversalResult r = lc::CheckTraversal(q);
            if (std::exchange(s.fresh, false)) s.front = r;
            return r;
        }

        void Make(State& s)
        {
            lc::ParkourWorld w = s.cells.World();
            /// @note The place graph's test knows closed meshes and the ground alone. The ray finds the open ones too, which she runs into all the same.
            w.blocked = [&s, solid = std::move(w.blocked)](const hp::Vec3& a, const hp::Vec3& b) {
                if (solid)
                    if (const int by = solid(a, b); by != -1) return by;
                if (!Queries(s.hull)) return -1;
                if (s.rays >= kRays) {
                    s.spent = true;
                    return -1;
                }
                ++s.rays;
                constexpr int kByCollision = -3;
                const platform::physics::GameWorld world(s.hull.world, kMovesTag);
                return world.CastRay(a, b, SceneryFilter(*s.hull.collidable)) ? kByCollision : -1;
            };
            w.clear = [&s](const hp::Vec3& from, const hp::Vec3& to) { return Clear(s, from, to); };
            w.front = [&s](const hp::Vec3& feet, float heading, float speed) { return Front(s, feet, heading, speed); };
            s.run.emplace(std::move(w), s.body);
        }

        std::string At(const hp::Vec3& v) { return std::format("({:.0f}, {:.0f}, {:.0f})", v.x, v.y, v.z); }

        /// @brief Why the last look took nothing: how many it weighed, and the commonest reason.
        std::string Why(const State& s)
        {
            std::string out;
            if (s.front) {
                const lc::TraversalResult& f = *s.front;
                out = f.ahead ? std::format("ahead {} high, {} deep, {} away{}{}; ", std::lround(f.obstacleHeight), std::lround(f.obstacleDepth), std::lround(f.distanceToLedge),
                                            f.found ? "" : ", no use: ", f.found ? "" : f.failed)
                              : std::string("nothing upright ahead; ");
            }
            const lc::ParkourRanking& look = s.run->Ranking();
            if (look.letGo) return out + "the stick is let go";
            out += std::format("{} holds near, {} in reach, {} out", s.run->Nodes().size(), look.ranked.size(), look.out.size());
            if (!look.ranked.empty()) {
                const lc::ParkourChoice& best = look.ranked.front();
                return out + std::format(", the cheapest a {} to {} (cost {:.2f}), not taken: no step for it, or no room", lc::Name(best.hop.kind), best.id, best.cost);
            }
            std::vector<std::pair<const char*, int>> why;
            for (const lc::ParkourChoice& c : look.out) {
                const char* name = c.out == lc::ParkourOut::Hop ? lc::Name(c.hop.refused) : lc::Name(c.out);
                const auto  it   = std::ranges::find(why, name, &std::pair<const char*, int>::first);
                if (it != why.end()) ++it->second;
                else why.emplace_back(name, 1);
            }
            if (const auto most = std::ranges::max_element(why, {}, &std::pair<const char*, int>::second); most != why.end()) out += std::format(", mostly {}", most->first);
            return out;
        }

        /// @brief The run's words to her graph, on the game thread in the order they came: every variable, then the events.
        void Tell(State& s, const lc::SeqOut& words, bool leapt, const lc::ClipNow& plays)
        {
            for (const std::string& e : words.events) {
                if (e == lc::parkourgraph::kEnd) {
                    LOG_INFO("moves: her graph is told {}", e);
                    continue;
                }
                s.asked = e, s.askedAt = s.clock, s.wasPlay = plays.play, s.wasClip = plays.clip;
            }
            if (RE::Actor* player = RE::PlayerCharacter::GetSingleton()) TellGraph(*player, words, leapt);
        }

        /// @brief Whether a clip has answered the event sent last, once.
        void Answered(State& s, const lc::ClipNow& plays, float waits)
        {
            if (s.asked.empty()) return;
            const double since = s.clock - s.askedAt;
            if (plays.traversal && !plays.clip.empty() && (plays.play != s.wasPlay || plays.clip != s.wasClip))
                LOG_INFO("moves: '{}' answered after {:.2f} s with {} from {:.2f} s{}", s.asked, since, plays.clip, plays.time, plays.motion ? "" : ", whose own motion isn't known");
            else if (since > waits) LOG_INFO("moves: '{}' not answered in {:.2f} s (her graph shows '{}'): her own motion has the move", s.asked, since, plays.clip);
            else return;
            s.asked.clear();
        }

        void Show(State& s, bool on, const std::array<lc::HandAnswer, 2>& hands)
        {
            std::scoped_lock shown(s.shownLock);
            s.shownHeading = s.heading, s.hands = hands;
            g_on.store(on);
        }

        /// @brief The beam she stands on, as her last update left it, and a line in the log as she steps on or off one.
        /// @param now that beam, or the one she is about to come down on: the floor is asked for before the update that has her on it
        void ShowBeam(State& s, const hp::Vec3& feet, std::optional<lc::Beam> now, const char* off)
        {
            std::scoped_lock shown(s.shownLock);
            if (now && !s.beam) {
                const lc::RailSpot at = now->At(feet);
                LOG_INFO("moves: on a {} at {}, {:.0f} wide, {:.0f} of it seen ({} to {}), {} on its left and {} on its right", now->Post() ? "post" : "beam", At(feet), at.width,
                         lc::RailLength(now->rail), lc::Name(now->rail.from), lc::Name(now->rail.to), now->deep.left ? "a drop" : "a step", now->deep.right ? "a drop" : "a step");
            } else if (!now && s.beam) LOG_INFO("moves: off the beam at {}: {}", At(feet), off);
            if (!now) s.beamWay = 0;
            s.beam = std::move(now);
        }

        std::optional<lc::Beam> BeamNow()
        {
            if (!New() || input::GameClock() - g_stepped.load() >= kGone) return std::nullopt;
            State&           s = S();
            std::scoped_lock shown(s.shownLock);
            return s.beam;
        }

        /// @brief She has no move any more. @pre The lock is held.
        void Drop(State& s, const std::string& why)
        {
            if (s.has || s.settle) LOG_INFO("moves: {} is over: {}", s.doing.empty() ? "her move" : s.doing, why);
            else if (s.run && s.run->OnBeam()) LOG_INFO("moves: her beam is over: {}", why);
            if (s.run) s.run->Cancel();
            g_beam.store(false);
            s.has = false, s.settle.reset(), s.stuck = 0.0f, s.asked.clear(), s.doing.clear();
            std::scoped_lock shown(s.shownLock);
            s.beam.reset(), s.beamWay = 0;
        }
    }  // namespace

    bool OnBeam() { return BeamNow().has_value(); }

    bool BeamSteer(const RE::NiPoint3& at, bool, move::State& state, move::Input& in, move::Caps& caps)
    {
        const auto beam = BeamNow();
        if (!beam) return false;
        const hp::Vec3 feet{ at.x, at.y, at.z };
        State&         s = S();
        lc::BeamWish   wish;
        {
            std::scoped_lock shown(s.shownLock);
            wish      = lc::SteerBeam(*beam, feet, in.haveStick && !in.turnInPlace, std::atan2(in.stickX, in.stickY), s.beamSpeed, s.beamWay);
            s.beamWay = wish.way;
        }
        /// @note What the model still has across a thin one would only pull at her: along it alone.
        if (beam->Thin(feet)) {
            const lc::RailSpot on = beam->At(feet);
            const float        v  = beam->Post() ? 0.0f : state.vx * on.dirX + state.vy * on.dirY;
            state.vx = on.dirX * v, state.vy = on.dirY * v;
        }
        if (wish.kind == lc::BeamWish::Kind::None || wish.kind == lc::BeamWish::Kind::Free) return true;
        /// @note The beam turns the stick, not she: none of what reads how the stick itself moves applies.
        in.carve = false, in.stickRate = 0.0f, in.snap = false;
        if (wish.kind == lc::BeamWish::Kind::Turn) {
            in.turnInPlace = true;
            return true;
        }
        in.stickX = std::sin(wish.heading), in.stickY = std::cos(wish.heading);
        caps.forward = (std::min)(caps.forward, wish.most);
        return true;
    }

    bool BeamMove(const Hull& hull, const lc::Surface& ground, float dt, bool, float& vx, float& vy, float& hx, float& hy, float& hz)
    {
        const auto beam = BeamNow();
        if (!beam || !hull.valid || !(dt > 0.0f)) return false;
        const hp::Vec3 feet{ hull.cx * k, hull.cy * k, hull.feetZ * k };
        float          x = vx * k, y = vy * k;
        if (!lc::MoveOnBeam(*beam, feet, dt, x, y)) return false;
        if (!beam->Thin(feet)) {
            vx = x / k, vy = y / k;
            lc::LayAlong(ground, vx, vy, hx, hy, hz);
            return true;
        }
        /// @note What brings her back to its middle moves her, but is no speed of hers: kept, it would carry her over to the other side.
        const lc::RailSpot on    = beam->At(feet);
        const float        speed = (x * on.dirX + y * on.dirY) / k;
        vx = on.dirX * speed, vy = on.dirY * speed;
        float gx = 0.0f, gy = 0.0f;
        lc::LayAlong(ground, vx, vy, gx, gy, hz);
        const float level = std::hypot(vx, vy), flat = level > 1.0e-4f ? std::hypot(gx, gy) / level : 1.0f;
        hx = x / k + (flat - 1.0f) * vx, hy = y / k + (flat - 1.0f) * vy;
        return true;
    }

    bool BeamStand(const Hull& hull, FloorVerdict& fv)
    {
        const auto beam = BeamNow();
        if (!beam || !Queries(hull)) return false;
        /// @brief How far over and under the beam's top a foot is set down, and how far beside it she may be (units).
        constexpr float    kHeight = 24.0f, kBeside = 8.0f;
        const hp::Vec3     feet{ hull.cx * k, hull.cy * k, hull.feetZ * k };
        const lc::RailSpot on = beam->At(feet);
        if (std::hypot(on.at.x - feet.x, on.at.y - feet.y) > 0.5f * on.width + kBeside || std::fabs(on.at.z - feet.z) > kHeight) return false;
        float                              top = on.at.z;
        const platform::physics::GameWorld world(hull.world, kMovesTag);
        const platform::physics::LiveShape foot(hull.collidable, platform::physics::FootShape());
        if (foot.Shape()) {
            /// @note A foot, not a ray: it spans what the rays fell through. And what the cell was built from may be gone by now.
            std::vector<hp::Hit> hits;
            hp::QueryFilter      f = SceneryFilter(*hull.collidable);
            f.rejectLeaving        = true;
            hp::Transform from;
            from.position = { on.at.x, on.at.y, on.at.z + kHeight };
            world.CastShape(hp::ShapeRef(hp::ShapeRef{}, &foot), from, { on.at.x, on.at.y, on.at.z - kHeight }, f, hits);
            if (hits.empty()) return false;
            top = on.at.z + kHeight * (1.0f - 2.0f * hits.front().fraction);
        }
        fv.ground  = controller::Ground::Grounded;
        fv.support = 1.0f;
        fv.groundNx = fv.groundNy = 0.0f, fv.groundNz = 1.0f;
        fv.supportHits = fv.walkableHits = 1;
        fv.hits[0]     = FloorHit{ true, true, (top - feet.z) / k, 0.0f, 0.0f, 1.0f, 0, nullptr };
        return true;
    }

    void TellGraph(RE::Actor& to, const lc::SeqOut& words, bool leapt)
    {
        if (words.sets.empty() && words.events.empty() && !leapt) return;
        platform::thread::OnGameThread([words, leapt, handle = to.GetHandle()] {
            const auto held  = handle.get();
            RE::Actor* actor = held.get();
            if (!actor) return;
            for (const auto& [variable, value] : words.sets) {
                if (const auto* f = std::get_if<float>(&value)) SetGraphFloat(actor, variable, *f);
                else if (const auto* i = std::get_if<std::int32_t>(&value)) SetGraphInt(actor, variable, *i);
                else if (const auto* b = std::get_if<bool>(&value)) SetGraphBool(actor, variable, *b);
                else if (const auto* v = std::get_if<std::array<float, 4>>(&value))
                    platform::physics::GameGraph(actor).SetVariable(variable, hky::runtime::Variable{ hky::runtime::Float4{ (*v)[0], (*v)[1], (*v)[2], (*v)[3] } });
            }
            platform::physics::GameGraph graph(actor);
            const char* who = actor->IsPlayerRef() ? "her" : actor->GetName();
            for (const std::string& e : words.events)
                if (!graph.SendEvent(e)) LOG_INFO("moves: {} graph took no '{}'", who, e);
            if (leapt && !graph.SendEvent("JumpStandingStart")) LOG_INFO("moves: {} graph took no 'JumpStandingStart'", who);
        });
    }

    bool New() { return core::debug::On("parkour.new-moves"); }
    /// @note Standing on a beam she has no move, but her graph is in its moves: with the old parkour chosen there she is asked for once more, or
    ///       nothing would let it out.
    bool On() { return (g_on.load() || (g_beam.load() && !New())) && input::GameClock() - g_stepped.load() < kGone; }

    void Lose(const char* why)
    {
        if (!g_on.load() && !g_beam.load()) return;
        State&           s = S();
        std::scoped_lock shown(s.shownLock);
        s.lose = why && *why ? why : "?";
        g_on.store(false);
        s.hands = {};
        s.beam.reset(), s.beamWay = 0;
    }

    bool Heading(float& heading)
    {
        if (!On()) return false;
        State&           s = S();
        std::scoped_lock shown(s.shownLock);
        heading = s.shownHeading;
        return true;
    }

    bool Hands(std::array<lc::HandAnswer, 2>& out)
    {
        State&           s = S();
        std::scoped_lock shown(s.shownLock);
        if (s.hands[0].weight <= 0.0f && s.hands[1].weight <= 0.0f) return false;
        out = s.hands;
        return true;
    }

    Out Step(::bhkCharacterController&, const Hull& hull, const hp::Vec3& velocity, bool grounded, float dt)
    {
        State&           s = S();
        std::scoped_lock lock(s.lock);
        RE::Actor*       player = RE::PlayerCharacter::GetSingleton();
        /// @note Counted also while nothing here runs: an old press is not a new one later.
        const std::uint32_t jumps = hang::JumpPresses(), sneaks = hang::SneakPresses();
        const bool          jump = jumps != std::exchange(s.jumps, jumps) && s.counted, letGo = sneaks != std::exchange(s.sneaks, sneaks) && s.counted;
        s.counted = true;
        if (!player || !hull.valid || dt <= 0.0f) return {};
        if (!s.run) Make(s);
        LoadEnds::Get().Register();

        const hp::Vec3 feet{ hull.cx * k, hull.cy * k, hull.feetZ * k };
        const bool     had = s.has || s.settle || s.run->OnBeam();
        std::string    lost;
        {
            std::scoped_lock shown(s.shownLock);
            lost = std::exchange(s.lose, {});
        }
        const double now = input::GameClock();
        if (!lost.empty()) Drop(s, lost);
        else if (!New()) {
            if (had) Drop(s, "the old parkour was chosen");
        } else if (had && s.steppedAt >= 0.0 && now - s.steppedAt > kGone) Drop(s, "her steps stopped");
        else if (had && Len(Sub(feet, s.feet)) > kPut) Drop(s, "she was put elsewhere");
        s.steppedAt = now, s.feet = feet;
        g_stepped.store(now);
        s.clock += dt;

        const auto off = [&](std::string why) {
            Drop(s, why);
            lc::ParkourRunAsk last;
            last.now = s.clock, last.dt = dt, last.feet = feet, last.velocity = velocity, last.heading = player->GetAngleZ(), last.grounded = true;
            Tell(s, s.run->Update(last).graph, false, {});
            Show(s, false, {});
            if (!New()) s.cells.Clear();
            /// @note On her feet if there is a floor: on a move her controller is in the air, whatever is under her.
            return Out{ Does::Off, velocity, true };
        };
        if (had && !s.has && !s.settle && !s.run->OnBeam()) return off("she goes on by herself");
        if (!New()) return {};

        /// @note The move's last place, which her body may still be short of by what it went round on the way.
        if (s.settle) {
            const hp::Vec3 to = Sub(*s.settle, feet);
            s.settling += dt;
            if (Len(to) <= kThere || s.settling >= kSettle) {
                LOG_INFO("moves: {} ended at {}, {:.1f} from its place (at most {:.1f} on the way)", s.doing, At(feet), Len(to), s.worst);
                s.settle.reset(), s.doing.clear();
                Show(s, false, {});
                return { Does::Off, s.after, true };
            }
            const float by = (std::min)(1.0f / dt, kFastest / (std::max)(Len(to), 1.0e-3f));
            return { Does::Has, Mul(to, by) };
        }

        if (s.has) {
            const float d = Len(Sub(feet, s.want));
            s.worst       = (std::max)(s.worst, d);
            s.stuck       = d > kStuckOff ? s.stuck + dt : 0.0f;
            if (s.stuck > kStuckFor) return off(std::format("something keeps her body {:.0f} from it, at {}", d, At(feet)));
        }

        if (!s.told) {
            s.told = true;
            std::int32_t held = 0;
            s.answers = GetGraphInt(player, lc::parkourgraph::kHeld, held);
            s.run->tunables.step.takes = s.answers ? lc::ParkourRunTunables{}.step.takes : 0.0f;
            LOG_INFO("moves: the new parkour has her; her graph {}", s.answers ? "has the moves" : "has none of the moves (no TR_Held): her own motion shows them all");
        }

        s.cells.Update(s.has ? s.want : feet, s.run->On());
        if (const bool built = s.cells.Here(feet); built != s.built) {
            s.built = built;
            LOG_INFO("moves: the cell at {} is {}", At(feet), built ? "built: she can go to its holds" : "not built yet: no holds, only over or onto what stands ahead");
        }

        lc::ParkourRunAsk ask;
        ask.now = s.clock, ask.dt = dt, ask.feet = feet, ask.velocity = velocity, ask.grounded = grounded;
        ask.heading = player->GetAngleZ(), ask.jump = jump, ask.letGo = letGo, ask.careful = careful::Held();
        if (float x = 0.0f, y = 0.0f; rail::StickAxes(x, y)) {
            const float l = (std::max)(std::hypot(x, y), 1.0f);
            ask.stick     = { x / l, y / l, 0.0f };
        }
        /// @note A clip's motion only while one of the moves' own plays: the first ask for a clip reads and measures its file here.
        ask.plays = motion::Plays(player->GetFormID(), false);
        if (ask.plays.traversal && !ask.plays.clip.empty()) ask.plays.motion = motion::ClipMotionOf(ask.plays.clip);
        if (motion::Playing p; motion::PlayingOf(player->GetFormID(), p)) ask.hands = p.hands, ask.pointing = p.pointing;

        s.hull = hull, s.rays = 0, s.spent = false, s.fresh = true, s.front.reset();
        const lc::ParkourStage  was   = s.run->Stage();
        const int               from  = s.run->On();
        const auto              began = std::chrono::steady_clock::now();
        const lc::ParkourRunOut o     = s.run->Update(ask);
        const double            took  = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - began).count();
        const lc::ParkourStage  stage = s.run->Stage();
        /// @brief She comes down on it: her fall takes her to its top by the next step, or her move has set her on it.
        std::optional<lc::Beam> beam = s.run->OnBeam();
        g_beam.store(beam.has_value());
        if (o.freed && s.run->Step().arrival == lc::StepHold::Beam) beam = s.run->BeamAt(o.feet);
        else if (!beam && !o.has && !grounded && velocity.z <= 0.0f) {
            constexpr float kSoon = 4.0f;
            beam = s.run->BeamAt(feet);
            if (beam && (!beam->Thin(feet) || feet.z - beam->At(feet).at.z > kSoon - 2.0f * velocity.z * dt)) beam.reset();
        }
        s.hull = {};
        ShowBeam(s, feet, std::move(beam), o.has ? "she goes on by a move" : !grounded ? "in the air" : ask.careful ? "careful" : "it is over, or down a low side");
        {
            std::scoped_lock shown(s.shownLock);
            s.beamSpeed = std::hypot(velocity.x, velocity.y);
        }
        /// @note Once a second at most, the worst of them: told each time, the log itself costs.
        if (took > kSlow) ++s.slow, s.slowest = (std::max)(s.slowest, took);
        if (s.slow > 0 && s.clock - s.slowAt >= 1.0) {
            LOG_INFO("moves: {} slow look(s), the longest {:.1f} ms (now {} holds near, {} rays)", s.slow, s.slowest, s.run->Nodes().size(), s.rays);
            s.slow = 0, s.slowest = 0.0, s.slowAt = s.clock;
        }
        if (const int none = s.run->NoWay(); none > 0 && (jump || was == lc::ParkourStage::Free))
            LOG_INFO("moves: {} at {}: {} left out, her body has no way there{}", jump ? "Jump" : "in the air", At(feet), none, s.run->Stage() == was ? "" : "; the next best is free");
        /// @note Once for each hold she takes: it is looked at ten times a second.
        if (!s.run->NoRoom()) {
            if (s.run->On() != s.noRoom) s.noRoom = -1;
        } else if (stage == lc::ParkourStage::Hanging && s.run->On() != s.noRoom) {
            s.noRoom = s.run->On();
            LOG_INFO("moves: no climb from hold {} at {}: her body doesn't fit where it ends. She stays hanging", s.noRoom, At(feet));
        }
        if (s.spent) LOG_INFO("moves: more than {} rays in one look: the rest went by the cells alone", kRays);

        Answered(s, ask.plays, s.run->tunables.step.takes);
        const bool begins = stage == lc::ParkourStage::Moving && (was != stage || s.run->On() != from || (o.took && jump));
        if (begins) {
            const lc::TraversalStep& step = s.run->Step();
            const auto&              look = s.run->Ranking();
            const auto               it   = std::ranges::find(look.ranked, s.run->On(), &lc::ParkourChoice::id);
            s.doing = std::format("{} {}", lc::Name(step.kind), s.run->On() < 0 ? std::string("over or onto what is ahead") : std::format("to hold {}", s.run->On()));
            LOG_INFO("moves: {} from {} at {}{}, to {}, rise {:.0f}, {:.2f} s{}{}", s.doing, lc::Name(was), At(feet), o.hopped ? " by herself, the stick held at the gap" : jump ? " by Jump" : "", At(step.target), step.rise, step.seconds,
                     it != look.ranked.end() ? std::format(" ({}, cost {:.2f}, {} in reach)", lc::Name(it->hop.kind), it->cost, look.ranked.size()) : std::string(),
                     s.run->On() < 0 && s.front ? std::format("; ahead {:.0f} high, {:.0f} deep", s.front->obstacleHeight, s.front->obstacleDepth) : std::string());
            if (step.arrival == lc::StepHold::Hang) motion::FreeHands(player, step.seconds);
            s.worst = 0.0f;
        } else if (stage != was && stage == lc::ParkourStage::Hanging)
            LOG_INFO("moves: hangs from hold {} at {}, her body {:.1f} from it (at most {:.1f} on the way)", s.run->On(), At(o.feet), Len(Sub(feet, o.feet)), s.worst);
        else if (stage != was && stage == lc::ParkourStage::Scrambling) {
            s.doing = "the run up a wall", s.worst = 0.0f;
            LOG_INFO("moves: runs up the wall from {}: no hold in reach ({})", At(feet), Why(s));
        }
        if (jump && !o.took && !o.freed && stage == was && grounded && was == lc::ParkourStage::Free)
            LOG_INFO("moves: Jump at {} is her plain jump: {}", At(feet), (s.built ? std::string() : std::string("her cell isn't built, so no holds; ")) + Why(s));
        else if (jump && was == lc::ParkourStage::Hanging && stage == was) LOG_INFO("moves: Jump on hold {}: {}", from, Why(s));

        Tell(s, o.graph, o.leapt, ask.plays);
        s.heading = o.heading;

        if (o.freed) {
            const lc::TraversalStep& step  = s.run->Step();
            const bool               lands = was == lc::ParkourStage::Moving && step.arrival != lc::StepHold::Hang && !o.falling;
            s.has = false, s.stuck = 0.0f;
            /// @note Over something with a drop behind it the step ends in the air: there is no floor for her to stand on, and the controller finds that.
            if (lands) {
                s.settle = o.feet, s.settling = 0.0f, s.after = o.velocity;
                Show(s, true, o.hands);
                const hp::Vec3 to = Sub(o.feet, feet);
                return { Does::Has, Mul(to, (std::min)(1.0f / dt, kFastest / (std::max)(Len(to), 1.0e-3f))) };
            }
            const float missed = was == lc::ParkourStage::Hanging && !letGo ? Len(Sub(feet, s.want)) : 0.0f;
            LOG_INFO("moves: {} at {}, going {}", missed > s.run->tunables.missed ? std::format("lets go: something kept her body {:.0f} from the hold", missed)
                                                  : o.falling && letGo ? std::string("lets go") : std::string("off the hold or the wall"), At(feet), At(o.velocity));
            s.doing.clear();
            Show(s, false, o.hands);
            return { Does::Off, o.velocity, false };
        }
        Show(s, o.has, o.hands);
        s.has = o.has;
        if (!o.has) return {};
        s.want            = o.feet;
        const hp::Vec3 to = Sub(o.feet, feet);
        return { Does::Has, Mul(to, (std::min)(1.0f / dt, kFastest / (std::max)(Len(to), 1.0e-3f))) };
    }

}  // namespace CB::feature::controller::moves
