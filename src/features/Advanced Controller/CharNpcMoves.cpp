#include "PCH.h"

#include "features/Advanced Controller/CharNpcMoves.h"

#include "features/Advanced Controller/CharCells.h"
#include "features/Advanced Controller/CharGraph.h"
#include "features/Advanced Controller/CharMotionMatching.h"
#include "features/Advanced Controller/CharMoves.h"

#include <hky/locomotion/ClipTravel.h>
#include <hky/locomotion/NavCells.h>
#include <hky/locomotion/ParkourRun.h>
#include <platform/bench/Bench.h>
#include <platform/physics/GameGraph.h>

#include <PluginLogger.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <format>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace CB::feature::controller::npcmoves {

    namespace {
        namespace lc = hky::locomotion;
        namespace ph = hky::physics;

        std::atomic<bool>           g_on{ true };
        [[maybe_unused]] const bool s_switch = platform::bench::AddSwitch(
            "travel.newMoves", "NPCs make our links' moves on the player's parkour run, each played by the clip the pose search picks; off: the old hang clip's way, for the comparison.",
            g_on);

        /// @brief How fast a body is moved to where the run has it, units/s at most (as the player's, CharMoves).
        constexpr float kFastest = 1200.0f;
        /// @brief Seconds a move may sit given and not taken before the link is given up.
        constexpr double kNotTaken = 3.0;
        /// @brief Seconds a run is stepped after its moves, telling its graph (ParkourRun's EndAgain is 1.5 s).
        constexpr double kClosing = 1.6;
        /// @brief Feet this far from the last step's were put there (a load, a teleport): the run is told `placed`.
        constexpr float kJumped = 300.0f;
        /// @brief Seconds after its last move with nothing under it (water, physics stopped): the link is given up.
        constexpr double kNoFloor = 3.0;

        struct Run {
            std::mutex                     lock;
            std::unique_ptr<lc::ParkourRun> run;
            std::vector<lc::LinkSpot>      spots;
            std::size_t                    next = 0;      ///< the move to give next
            double                         clock = 0.0, givenAt = 0.0;
            bool                           told = false;  ///< its graph asked for the moves' variables once
            bool                           taken = false;  ///< a move was taken: its graph is in the moves' state
            bool                           closing = false;   ///< done or given up: stepped only to tell its graph, till closeUntil
            double                         closeUntil = 0.0;
            std::optional<ph::Vec3>        lastFeet;
            double                         unheldSince = -1.0;   ///< after the last move: since when nothing is under it
            std::string                    name, clip;    ///< the clip that last answered, for the log
        };
        struct Table {
            std::mutex                                             lock;
            std::unordered_map<RE::FormID, std::shared_ptr<Run>> of;
        };
        Table& T()
        {
            static auto* t = new Table;
            return *t;
        }
        std::shared_ptr<Run> Find(RE::FormID id)
        {
            Table&          t = T();
            std::lock_guard lock(t.lock);
            const auto      it = t.of.find(id);
            return it != t.of.end() ? it->second : nullptr;
        }
        std::string At(const ph::Vec3& p) { return std::format("({:.0f}, {:.0f}, {:.0f})", p.x, p.y, p.z); }
        float       Len(const ph::Vec3& v) { return std::sqrt(v.x * v.x + v.y * v.y + v.z * v.z); }
    }

    bool On() { return g_on.load(std::memory_order_relaxed); }

    bool Begin(RE::Actor& npc, const hky::nav::Link& link)
    {
        std::vector<lc::LinkSpot> spots = cells::SpotsOf(link);
        if (spots.empty()) {
            /// @note Once a second at most: every NPC at such a link would say it each frame.
            static std::atomic<double> saidAt{ -10.0 };
            const double               now = static_cast<double>(std::chrono::steady_clock::now().time_since_epoch().count()) * 1.0e-9;
            if (now - saidAt.load(std::memory_order_relaxed) > 1.0) {
                saidAt.store(now, std::memory_order_relaxed);
                LOG_INFO("travel: {}'s link {} has no moves to give (source {}: {}), so it goes the old way", npc.GetName(), link.id, link.source,
                         link.source < 0 ? "no number" : "no build near its start holds it, or its cell was built again since");
            }
            return false;
        }
        auto r   = std::make_shared<Run>();
        r->run   = std::make_unique<lc::ParkourRun>(lc::ParkourWorld{});
        r->spots = std::move(spots), r->name = npc.GetName();
        {
            Table&          t = T();
            std::lock_guard lock(t.lock);
            t.of[npc.GetFormID()] = r;
        }
        LOG_INFO("travel: {} goes link {} by the new moves: {} move(s), to {}", r->name, link.id, r->spots.size(), At(link.to));
        return true;
    }

    bool Running(RE::FormID npc) { return Find(npc) != nullptr; }

    bool Moving(RE::FormID npc)
    {
        const auto r = Find(npc);
        if (!r) return false;
        std::scoped_lock lock(r->lock);
        return !r->closing;
    }

    void Abort(RE::Actor& npc)
    {
        if (const auto r = Find(npc.GetFormID())) {
            std::scoped_lock lock(r->lock);
            if (r->taken) r->run->Cancel();
            r->closing = true, r->closeUntil = r->clock + kClosing;
            LOG_INFO("travel: {}'s body is not stepped any more: its moves are given up", r->name);
        }
        /// @note Its physics may not come back to tell it: the moves' state is left at once.
        platform::physics::GameGraph(&npc).SendEvent(lc::parkourgraph::kEnd);
    }

    void End(RE::FormID npc)
    {
        std::shared_ptr<Run> gone;
        {
            Table&          t = T();
            std::lock_guard lock(t.lock);
            if (const auto it = t.of.find(npc); it != t.of.end()) gone = std::move(it->second), t.of.erase(it);
        }
    }

    Motion Step(RE::Actor& npc, const ph::Vec3& feet, const ph::Vec3& velocity, bool grounded, float dt)
    {
        Motion     m;
        const auto r = Find(npc.GetFormID());
        if (!r) return m.does = Motion::Do::Failed, m;
        bool over = false;
        {
            std::scoped_lock lock(r->lock);
            over = r->closing && r->clock >= r->closeUntil;
        }
        if (over) {
            End(npc.GetFormID());
            return m;
        }
        std::scoped_lock lock(r->lock);
        r->clock += dt;
        if (!r->told) {
            r->told = true;
            std::int32_t held   = 0;
            const bool   moves  = GetGraphInt(&npc, lc::parkourgraph::kHeld, held);
            r->run->tunables.step.takes = moves ? lc::ParkourRunTunables{}.step.takes : 0.0f;
            if (!moves) LOG_INFO("travel: {}'s graph has none of the moves (no {}): its own motion shows them", r->name, lc::parkourgraph::kHeld);
        }

        lc::ParkourRunAsk ask;
        ask.now = r->clock, ask.dt = dt, ask.feet = feet, ask.velocity = velocity, ask.grounded = grounded, ask.heading = npc.GetAngleZ();
        ask.placed  = r->lastFeet && Len({ feet.x - r->lastFeet->x, feet.y - r->lastFeet->y, feet.z - r->lastFeet->z }) > kJumped;
        r->lastFeet = feet;
        /// @note The clip its graph plays, with its root motion while it is a move's: the run times the move by it.
        ask.plays = motion::Plays(npc.GetFormID(), false);
        if (ask.plays.traversal && !ask.plays.clip.empty()) ask.plays.motion = motion::ClipMotionOf(ask.plays.clip);
        if (motion::Playing p; motion::PlayingOf(npc.GetFormID(), p)) ask.hands = p.hands;

        std::optional<lc::ParkourGiven> given;
        if (!r->closing && r->next < r->spots.size()) {
            const lc::LinkSpot& s = r->spots[r->next];
            lc::ParkourGiven    g;
            g.to.id = static_cast<int>(r->next), g.to.spot = s.spot, g.to.joined = s.joined, g.hold = s.hold;
            given = g;
            if (r->givenAt <= 0.0) r->givenAt = r->clock;
        }
        const lc::ParkourRunOut o = r->run->Update(ask, given);
        moves::TellGraph(npc, o.graph, o.leapt);
        if (r->closing) return m;
        /// @note Done or given up: stepped a while more, the body its own, telling the graph.
        const auto close = [&](Motion::Do how) {
            /// @note Given up after a move was taken: cancelled, and told now, in this step, so a link begun next cannot lose it (the review).
            if (how == Motion::Do::Failed && r->taken) {
                r->run->Cancel();
                const lc::ParkourRunOut end = r->run->Update(ask, std::nullopt);
                moves::TellGraph(npc, end.graph, end.leapt);
            }
            r->closing = true, r->closeUntil = r->clock + kClosing;
            m.does     = how;
            return m;
        };

        if (ask.plays.traversal && !ask.plays.clip.empty() && ask.plays.clip != r->clip) {
            r->clip = ask.plays.clip;
            LOG_INFO("travel: {}'s move plays {} ({:.2f} s)", r->name, r->clip, ask.plays.motion ? lc::ClipRootLength(*ask.plays.motion) : 0.0);
        }
        if (o.took) {
            const lc::TraversalStep& step = r->run->Step();
            LOG_INFO("travel: {} takes move {} of {}: {} to {}, {:.2f} s", r->name, r->next + 1, r->spots.size(), lc::Name(step.kind), At(step.target), step.seconds);
            ++r->next, r->givenAt = 0.0, r->taken = true;
        }
        if (o.refused || (given && !o.took && r->givenAt > 0.0 && r->clock - r->givenAt > kNotTaken && r->run->Stage() != lc::ParkourStage::Moving)) {
            LOG_INFO("travel: {} can't make move {} of {} from {}{}", r->name, r->next + 1, r->spots.size(), At(feet), o.refused ? "" : ": not taken in time");
            return close(Motion::Do::Failed);
        }
        m.heading = o.heading;
        const auto toward = [&](const ph::Vec3& at) {
            const ph::Vec3 d{ at.x - feet.x, at.y - feet.y, at.z - feet.z };
            const float    by = (std::min)(1.0f / (std::max)(dt, 1.0e-4f), kFastest / (std::max)(Len(d), 1.0e-3f));
            return ph::Vec3{ d.x * by, d.y * by, d.z * by };
        };
        if (o.has) return m.does = Motion::Do::Carry, m.velocity = toward(o.feet), m.air = true, m;
        /// @note A let-go (a drop) sets `took` and `freed` at once, the body still in the air: the link is made only once it stands again,
        ///       so the landing is judged where it lands (the review).
        if (r->next >= r->spots.size() && r->run->Stage() == lc::ParkourStage::Free) {
            if (!grounded) {
                if (r->unheldSince < 0.0) r->unheldSince = r->clock;
                if (r->clock - r->unheldSince > kNoFloor) {
                    LOG_INFO("travel: {} found nothing to stand on after the link's moves, at {}", r->name, At(feet));
                    return close(Motion::Do::Failed);
                }
                return m.does = Motion::Do::Own, m.velocity = o.freed ? o.velocity : velocity, m.air = true, m;
            }
            LOG_INFO("travel: {} made the link's {} move(s), at {}", r->name, r->spots.size(), At(feet));
            m.velocity = velocity;
            return close(Motion::Do::Done);
        }
        if (o.freed) return m.does = Motion::Do::Own, m.velocity = o.velocity, m;
        return m.does = r->run->Stage() == lc::ParkourStage::Hanging ? Motion::Do::Wait : Motion::Do::Own, m.velocity = velocity, m;
    }

}  // namespace CB::feature::controller::npcmoves
