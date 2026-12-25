#include "PCH.h"

#include "CharTravel.h"

#include "CharCells.h"

#include "CharGraph.h"
#include "CharHands.h"
#include "CharHang.h"
#include "CharNpcMoves.h"
#include "CharRail.h"
#include "features/Sequence/SequenceModifier.h"
#include "features/Path/PathObject.h"
#include "features/Warp/WarpModifier.h"
#include <platform/thread/Thread.h>

#include <platform/profile/Hitch.h>
#include <core/debug/DebugFlags.h>
#include <core/debug/Settings.h>
#include <hky/locomotion/Path.h>
#include <platform/game/Movement.h>
#include <hky/locomotion/Crowd.h>
#include <hky/locomotion/NavGrid.h>
#include <platform/bench/Bench.h>
#include <platform/hooks/Override.h>
#include <platform/physics/GameGraph.h>
#include <platform/thread/Thread.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <future>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <unordered_map>

namespace CB::feature::controller::travel {

    namespace {
        namespace ph   = hky::physics;
        namespace lc   = hky::locomotion;
        namespace game = CB::platform::game;
        using Warp     = platform::hooks::Override<&game::Actor_WarpToLocation>;
        using OnNavmesh = platform::hooks::Override<&game::Actor_MoveOnNavmesh>;

        constexpr float k = ph::kHavokToGame;
        /// @brief This near what they go to they are there; one who was stays till it is this much further (units).
        constexpr float kThere = 110.0f, kLeaves = 60.0f, kLevel = 70.0f;
        /// @brief How far the goal may move before the way to it is asked again, and how old a way may get (units, seconds).
        constexpr float  kMoved = 220.0f;
        constexpr double kOld = 6.0, kAgain = 0.6;
        /// @brief With no way they ask again after so long, and longer each time (seconds): someone may be in it, or she on the last place there is.
        constexpr double kNoWay = 0.8, kNoWayMost = 4.0, kLonger = 1.6;
        constexpr RE::FormID kNazeem = 0x00013BBF;
        constexpr float  kElbow = 48.0f;      ///< in line on foot they stand this far behind one another
        /// @brief Times in a row with no way on from something narrow, and they come down again: someone else may do better there.
        constexpr int    kTries = 5;

        /// @brief What a way is asked for: the next one, one round a place that is taken, or any other once they have given that up.
        enum class Why : std::uint8_t { On, Round, Else };

        lc::Crowd& People()
        {
            static lc::Crowd* p = new lc::Crowd;
            return *p;
        }

        enum class Told : std::uint8_t { Nothing, Wall, Hang };

        struct Traveller {
            std::mutex   lock;
            lc::Travel   way;
            lc::TravelStep step;                  ///< the last physics step's
            ph::Vec3     feet, goal;              ///< goal: the one its way goes to
            std::optional<ph::Vec3> perch;        ///< where the way ended, when that is nowhere to walk about on
            double       seen = -1.0e9, foundAt = -1.0e9, askAt = -1.0e9, freed = -1.0e9;
            lc::HangPoser poser;                  ///< what it plays as it hangs
            float        stepDt = 1.0f / 60.0f;   ///< its last physics step's
            double       steppedAt = -1.0e9;      ///< its last physics step
            std::vector<std::pair<ph::Vec3, double>> stuck;   ///< where something on the floor stopped it, and till when it goes round there
            double       wait = kNoWay;
            int          none = 0;                ///< times in a row it found no way
            bool         there = false, asked = false;
            bool         wanted = false;          ///< it is one of those who are to come
            bool         waits  = false;          ///< it looked about and is as near as it gets
            Told         told = Told::Nothing;
            ph::Vec3     place;                   ///< the next one it goes to
            bool         blocked = false;         ///< ... is not its own now
            bool         tried   = false;         ///< ... and there was no way round worth it: it waits in line
            bool         gaveUp  = false;         ///< ... long enough
            std::optional<ph::Vec3> home;         ///< the floor it set out from
            bool         down    = false;         ///< it goes back there
            /// @brief Its palms off their holds while both are on, for the log: by hand, how often, and how far off its feet were drawn.
            std::array<float, 2> off{}, worst{};
            float        bodyOff = 0.0f, turnOff = 0.0f;
            int          seenOn  = 0;
            float        weight = 0.0f;           ///< its hands', eased
            std::array<ph::Vec3, 2> palms{};
            std::string  name;
            /// @brief On a link of a way our router wrote into its path (8c-3, stage c): its leg is gone here, and its end told to its graph.
            bool         onLink = false;
            bool         newMoves = false;        ///< ... and goes its moves on the player's parkour run (CharNpcMoves), not by the old hang clip
            /// @brief A way of its own (Seek) with the new moves: the link its walk goes to, made on the parkour run once it is there.
            std::optional<hky::nav::Link> nextLink;
            std::atomic<float> lean{ 0.0f };      ///< Lean's last answer, for when the lock is busy
            /// @brief Links begun on the new moves, counted: a way asked before the last began is not handed to it (the review).
            std::uint32_t links = 0;
            /// @brief The frames' time since its physics last stepped it (Steer adds, Step zeroes): a paused game counts nothing, where the
            ///        wall clock runs on through a menu (the review).
            float        sinceStep = 0.0f;
            bool         linkLost = false;        ///< ... and it came off the leg: the step failed
            std::uint32_t linkId = 0;
            ph::Vec3     linkEnd;                 ///< ... where it ends: landing elsewhere is a failed step
            int          steps = 0, stepsDone = 0;   ///< ... the steps sent to its graph, and those it has heard done
            std::size_t  stepAt = 0;              ///< ... the part of its way the steps were last counted at
        };
        /// @brief The links of the ways our router wrote, by NPC, in order: each is taken when the NPC comes to its start.
        struct Legs {
            std::mutex                                           lock;
            std::unordered_map<RE::FormID, std::vector<LinkLeg>> of;
            /// @brief Links each failed, and till when they are left out of its ways.
            std::unordered_map<RE::FormID, std::vector<std::pair<std::uint32_t, double>>> failed;
        };
        /// @brief How long a failed link is left out of the NPC's ways.
        constexpr double kLinkShunned = 30.0;
        Legs& L()
        {
            static Legs* l = new Legs;
            return *l;
        }

        struct Table {
            std::shared_mutex                                          lock;
            std::unordered_map<RE::FormID, std::unique_ptr<Traveller>> all;
        };
        Table& T()
        {
            static Table* t = new Table;
            return *t;
        }
        Traveller& Of(RE::FormID id)
        {
            Table& t = T();
            {
                std::shared_lock read(t.lock);
                if (const auto it = t.all.find(id); it != t.all.end()) return *it->second;
            }
            std::unique_lock write(t.lock);
            auto&            p = t.all[id];
            if (!p) p = std::make_unique<Traveller>();
            return *p;
        }
        Traveller* Known(RE::FormID id)
        {
            Table&           t = T();
            std::shared_lock read(t.lock);
            const auto       it = t.all.find(id);
            return it != t.all.end() ? it->second.get() : nullptr;
        }

        std::atomic<Chasers> g_chase{ Chasers::Nobody };
        std::atomic<bool>    g_called{ false }, g_any{ false };
        struct Goal {
            std::mutex lock;
            ph::Vec3   at;
            bool       have = false;
        };
        Goal g_goal;

        bool Wants(const RE::Actor& npc)
        {
            if (g_called.load(std::memory_order_relaxed)) return true;
            const Chasers who = g_chase.load(std::memory_order_relaxed);
            if (who != Chasers::Nazeems) return who == Chasers::Everyone;
            const auto* base = npc.GetActorBase();
            return base && base->GetFormID() == kNazeem;
        }

        double Now() { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
        float  Level(const ph::Vec3& a, const ph::Vec3& b) { return std::hypot(b.x - a.x, b.y - a.y); }
        bool   LogBudget()
        {
            static std::atomic<int> lines{ 0 };
            return lines.fetch_add(1, std::memory_order_relaxed) < 1500;
        }

        /// @brief Where the player's feet last had something under them: in the air or hanging she is nowhere to go to.
        bool GoalNow(ph::Vec3& out)
        {
            auto*            player = RE::PlayerCharacter::GetSingleton();
            std::scoped_lock lock(g_goal.lock);
            if (Chase() != Chasers::Nobody && player && !player->IsInMidair() && !hang::Busy()) {
                const RE::NiPoint3 p = player->GetPosition();
                g_goal.at = { p.x, p.y, p.z }, g_goal.have = true;
            }
            out = g_goal.at;
            return g_goal.have;
        }

        /// @brief One way asked of the worker.
        struct Found {
            RE::FormID                  who = 0;
            ph::Vec3                    goal;
            std::vector<lc::TravelPart> parts;
            bool                        all = false;   ///< it goes all the way
            bool                        hanging = false;
            bool                        answered = false;   ///< our tiles held both ends: no parts is no way there, not unknown
            Why                         why = Why::On;
            std::optional<hky::nav::Link> link;   ///< with the new moves: where its walk ends, the link to make on the parkour run
            std::uint32_t                 links = 0;   ///< the traveller's Traveller::links as it asked
            float                       ms = 0.0f, seconds = 0.0f;
            std::string                 words;
        };
        struct Desk {
            std::mutex         lock;
            std::future<Found> job;
        };
        Desk& D()
        {
            static Desk* d = new Desk;
            return *d;
        }

        /// @brief What a traveller's parts are made with: one set, for its ways and for the cells' check of which links it can make (Follows).
        lc::RouteAsk FollowRules()
        {
            lc::RouteAsk r;
            r.launch = rail::Launch(), r.places = rail::Rules();
            return r;
        }

        /// @brief A way over our own tiles: its parts, and whether it goes all the way or to the level below the spot.
        struct OurFound {
            lc::PathParts                 parts;
            bool                          all = true;
            std::optional<hky::nav::Link> link;   ///< with the new moves: the parts walk to its start, and it is made on the parkour run
        };

        /// @brief A way over our own tiles, as parts; none when they have no tile, no way all the way or to the level below, or a link that
        ///        cannot be made into parts.
        /// @note  The level below (D1c, a chase): where no way lands on the spot (she hangs on a wall, stands on what our tiles don't hold),
        ///        the way goes to our floor under it, up to 400 down, when that brings them at least 64 nearer. There they wait, as near as
        ///        our tiles get, and ask again as she moves.
        std::optional<OurFound> OurWay(RE::FormID who, const std::shared_ptr<const hky::nav::NavWorld>& own, const lc::WayAsk& ask)
        {
            if (!own || !ask.spot) return std::nullopt;
            /// @note A way by a link this traveller failed lately is none (LinkFailed, as the router's): else it goes back to the same link.
            const auto failed = [&](const hky::nav::PathResult& path) {
                return std::any_of(path.via.begin(), path.via.end(), [&](const auto& v) { return v && LinkFailed(who, v->id); });
            };
            /// @note With the new moves (CharNpcMoves) the way's parts walk only to its first link's start: the link is made on the parkour
            ///       run there, and the way is asked again from where it lands.
            const auto cut = [&](hky::nav::PathResult path, std::optional<hky::nav::Link>& link) {
                if (!npcmoves::On()) return path;
                for (std::size_t i = 0; i < path.via.size() && i + 1 < path.corners.size(); ++i) {
                    if (!path.via[i]) continue;
                    link = *path.via[i];
                    if (i == 0) {
                        path.corners = { ask.feet, link->from }, path.via = { std::nullopt, std::nullopt };
                        path.on      = { path.on.empty() ? std::nullopt : path.on.front(), std::nullopt };
                    } else {
                        path.corners.resize(i + 1), path.via.resize(i + 1), path.on.resize(i + 1);
                        path.via[i].reset();
                    }
                    break;
                }
                return path;
            };
            /// @note Complete is to the polygon the spot was put on, which may be a floor under it (a roof's foot): a way counts only as far
            ///       as it ends where a landing would.
            constexpr float kAcross = 64.0f, kUpDown = 48.0f;
            const auto lands = [&](const hky::nav::PathResult& path, const ph::Vec3& at) {
                return path.complete && path.corners.size() >= 2 && Level(path.corners.back(), at) <= kAcross && std::fabs(path.corners.back().z - at.z) <= kUpDown;
            };
            const auto partsOf = [&](const hky::nav::PathResult& path) -> std::optional<lc::PathParts> {
                lc::PathParts parts = lc::PartsOfPath(path, ask.rules, ask.run, cells::StopsOf);
                if (!parts.whole || parts.parts.empty()) return std::nullopt;
                /// @note Along a narrow top (a beam, a railing) she is carried on its line, not left to the engine's follower (the user's, 2026-12-21).
                parts.parts = lc::BeamsOf(std::move(parts.parts), cells::Fields());
                return parts;
            };
            const ph::Vec3& spot = *ask.spot;
            if (const hky::nav::PathResult path = own->FindPath(ask.feet, spot); lands(path, spot) && !failed(path)) {
                std::optional<hky::nav::Link> link;
                if (auto parts = partsOf(cut(path, link))) return OurFound{ std::move(*parts), true, link };
            }
            constexpr float kDown = 400.0f, kAround = 96.0f, kNearer = 64.0f;
            const auto      below = own->Nearest({ spot.x, spot.y, spot.z - 150.0f }, { kAround, kAround, 250.0f });
            if (!below || below->z > spot.z + kUpDown || below->z < spot.z - kDown) return std::nullopt;
            const hky::nav::PathResult path = own->FindPath(ask.feet, *below);
            if (!lands(path, *below) || failed(path)) return std::nullopt;
            const auto off = [&](const ph::Vec3& p) { return std::hypot(p.x - spot.x, p.y - spot.y, p.z - spot.z); };
            if (off(ask.feet) - off(path.corners.back()) < kNearer) return std::nullopt;
            std::optional<hky::nav::Link> link;
            if (auto parts = partsOf(cut(path, link))) return OurFound{ std::move(*parts), false, link };
            return std::nullopt;
        }

        /// @note One worker, under the game's own threads: a way takes milliseconds, and everyone waits their turn.
        /// @note Our tiles only (D1c): where they have no way, none is found, and its AI goes on with the game's own pathing.
        Found Seek(RE::FormID who, lc::WayAsk ask, std::vector<ph::Vec3> taken, std::vector<lc::BusyPlace> busy, std::vector<ph::Vec3> stuck, Why why, std::uint32_t links)
        {
            const HANDLE self = GetCurrentThread();
            const int    was  = GetThreadPriority(self);
            SetThreadPriority(self, THREAD_PRIORITY_BELOW_NORMAL);
            const ::CB::platform::profile::hitch::Busy hitchBusy("travel: route seek");
            const auto from = std::chrono::steady_clock::now();
            ask.rules.taken = &taken, ask.busy = &busy, ask.stuck = &stuck;
            const auto own = cells::RouteWorld(ask.feet, *ask.spot);
            if (auto ours = OurWay(who, own, ask)) {
                Found out;
                out.who = who, out.goal = *ask.spot, out.all = ours->all, out.answered = true, out.hanging = ask.hanging, out.why = why, out.link = ours->link, out.links = links;
                float length = 0.0f;
                for (const lc::TravelPart& p : ours->parts.parts) {
                    for (std::size_t i = 1; i < p.line.size(); ++i) length += std::hypot(p.line[i].x - p.line[i - 1].x, p.line[i].y - p.line[i - 1].y);
                    const char* name = p.kind == lc::TravelPart::Kind::Walk ? "walk" : p.kind == lc::TravelPart::Kind::Leap ? (p.hangs ? "leap to hang" : "leap") : p.kind == lc::TravelPart::Kind::Climb ? "climb" : "drop";
                    out.words += std::format("{}{}", out.words.empty() ? "ours: " : ", ", name);
                }
                if (ours->link) out.words += std::format(", then our {} link {} on the new moves", hky::nav::Name(ours->link->kind), ours->link->id);
                out.seconds = length / ask.walk + static_cast<float>(ours->parts.leaps + ours->parts.climbs + ours->parts.drops);
                out.parts   = std::move(ours->parts.parts);
                out.ms      = std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - from).count();
                SetThreadPriority(self, was);
                return out;
            }
            Found out;
            out.who = who, out.goal = *ask.spot, out.answered = own != nullptr, out.hanging = ask.hanging, out.why = why, out.links = links;
            out.ms = std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - from).count();
            SetThreadPriority(self, was);
            return out;
        }

        /// @brief Whether who goes `way` stands on a place now, and not on the floor: winding up there for a first leap it is on none yet.
        bool OnPlace(const lc::Travel& way)
        {
            using Kind = lc::TravelPart::Kind;
            if (!way.Going()) return false;
            const auto& parts = way.Parts();
            const auto  at    = way.At();
            return parts[at].kind != Kind::Walk && (parts[at].kind == Kind::Beam || (at > 0 && parts[at - 1].kind != Kind::Walk));
        }

        /// @brief Hands out what the worker found, and gives it the next question when it has none.
        void Serve(RE::FormID who, Traveller& t, const ph::Vec3& goal, double now)
        {
            Desk&              d = D();
            std::unique_lock   desk(d.lock, std::try_to_lock);
            if (!desk) return;
            if (d.job.valid()) {
                if (d.job.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return;
                Found      f = d.job.get();
                Traveller* to = Known(f.who);
                if (!to) return;
                /// @note The caller holds its own.
                std::unique_lock<std::mutex> held;
                if (to != &t) held = std::unique_lock(to->lock);
                to->asked = false;
                /// @note Asked before a link's new moves began, or while they go on: not theirs any more (the review).
                if (to->newMoves || f.links != to->links) return;
                /// @note Not in the middle of a leap: what they are on then has its own end. And only from how they were when it was asked.
                const bool idle   = !to->way.Going() || to->way.Waiting() || to->way.Parts()[to->way.At()].kind == lc::TravelPart::Kind::Walk;
                const bool begins = idle && to->way.Airborne() == f.hanging;
                const auto begin  = [&] {
                    if (f.why == Why::On && !f.hanging && !to->perch && !to->down && f.parts.front().kind == lc::TravelPart::Kind::Walk) to->home = to->feet;
                    to->way.Begin(std::move(f.parts), f.hanging), to->goal = f.goal, to->foundAt = now, to->there = false, to->perch.reset(), to->nextLink = f.link;
                    to->askAt = now + kAgain, to->wait = kNoWay, to->waits = to->blocked = to->tried = to->gaveUp = false;
                };
                if (f.why == Why::Round) {
                    /// @note What waiting there would cost is in the question already (WayAsk::busy): a way by that same place is to wait.
                    const auto first = std::find_if(f.parts.begin(), f.parts.end(), [](const lc::TravelPart& p) { return p.kind != lc::TravelPart::Kind::Walk; });
                    const bool round = first == f.parts.end() || Level(first->end, to->place) >= lc::CrowdTunables{}.elbow;
                    if (begins && to->blocked && f.all && !f.parts.empty() && round) {
                        if (LogBudget()) LOG_INFO("travel: {} goes round, ({:.0f}, {:.0f}, {:.0f}) being taken: {:.0f} s, {}", to->name, to->place.x, to->place.y, to->place.z, f.seconds, f.words);
                        begin();
                    } else if (to->blocked) {
                        to->tried = true;
                        if (LogBudget()) LOG_INFO("travel: {} waits in line for ({:.0f}, {:.0f}, {:.0f}){}", to->name, to->place.x, to->place.y, to->place.z, f.all ? ", which is quicker than any way round" : ", there being no way round");
                    }
                    return;
                }
                to->none = f.parts.empty() ? to->none + 1 : 0;
                if (f.parts.empty()) {
                    /// @note No way on tiles that hold both ends is as near as it gets; with either end off them, what is there is not known,
                    ///       and its AI goes on with it.
                    to->askAt = now + to->wait, to->wait = (std::min)(to->wait * kLonger, kNoWayMost), to->waits = f.answered;
                    /// @note Hanging there they let go, and it is the floor's from there.
                    if (f.why == Why::Else && idle && !to->way.Airborne() && OnPlace(to->way)) to->perch = to->feet;
                    if (f.why == Why::Else && idle) to->way.End(), to->gaveUp = to->blocked = to->tried = false;
                    if (to->down) to->down = false, to->none = 0;
                } else if (begins) begin();
                if (to->none < 2 && LogBudget())
                    LOG_INFO("travel: {} ({:.0f} off) {} in {:.1f} ms{}", to->name, Level(to->feet, f.goal),
                             f.words.empty() ? (f.answered ? "finds no way on our tiles" : "is off our tiles") : f.all ? "has a way" : "goes to the level below, as near as our tiles get", f.ms,
                             f.words.empty() ? std::string() : std::format(", {:.0f} s: {}", f.seconds, f.words));
                return;
            }
            if (t.asked || now < t.askAt) return;
            const Why why = t.gaveUp ? Why::Else : t.way.Going() && t.blocked ? Why::Round : Why::On;
            /// @note Our tiles don't hold both ends yet: they will once those cells are built, or they are too far off. Until then nothing of
            ///       ours holds them waiting: their AI has them (the review).
            if (!cells::RouteWorld(t.feet, goal)) {
                t.askAt = now + kAgain, t.waits = false;
                return;
            }
            lc::WayAsk ask;
            ask.feet = t.feet, ask.hanging = t.way.Airborne(), ask.spot = goal, ask.walk = lc::TravelTunables{}.walk;
            ask.rules = FollowRules();
            std::vector<ph::Vec3>      taken;
            std::vector<lc::BusyPlace> busy;
            People().Taken(who, taken, &busy, now);
            std::erase_if(t.stuck, [&](const auto& s) { return s.second <= now; });
            std::vector<ph::Vec3> stuck;
            for (const auto& [at, until] : t.stuck) stuck.push_back(at);
            t.asked = true;
            d.job   = std::async(std::launch::async, Seek, who, std::move(ask), std::move(taken), std::move(busy), std::move(stuck), why, t.links);
        }

        bool Stepped(lc::TravelPart::Kind k) { return k != lc::TravelPart::Kind::Walk && k != lc::TravelPart::Kind::Beam; }

        /// @brief Of eight ways on a wall (0 up, then round to her right: 1 up right, 2 right, ... 7 up left), the one from `from` to `to`
        ///        is, facing `wallward`: which of a catch's reach and leap clips goes there.
        std::int32_t WayOnWall(const ph::Vec3& from, const ph::Vec3& to, float wallward)
        {
            constexpr float kEighth = 0.785398163f;
            const float     right = (to.x - from.x) * std::cos(wallward) - (to.y - from.y) * std::sin(wallward), up = to.z - from.z;
            const int       way   = static_cast<int>(std::lround(std::atan2(right, up) / kEighth));
            return static_cast<std::int32_t>(((way % 8) + 8) % 8);
        }

        /// @brief Its way's moves (each part not walked) to its graph as one sequence from the router (sender 2): what each step's event
        ///        drives is the graph's to say. Each is heard done as the way goes past it (CountSteps), the last as the way ends.
        /// @note  A move is an approach times an arrival, and a catch is a surface as the floor is (traversal-hfw.md, the rule): the kind is
        ///        how a node is come at (Leap, Drop, Scramble, Reach from catch to catch, Climb from a catch on to the top, Down from a top
        ///        to hang from its edge) or `Along` a
        ///        catch, which is no change of node but where on it to go; `arrival` how it ends (0 stand, 1 beam, 2 hang), `from` what
        ///        it leaves (0 standing, 2 hanging).
        void SendSteps(RE::Actor& npc, Traveller& t)
        {
            using Kind = lc::TravelPart::Kind;
            /// @brief From catch to catch this near (units) is a reach, by the hands; further, a leap between them.
            constexpr float kReach = 120.0f;
            std::vector<hky::locomotion::SeqStep> steps;
            ph::Vec3                              was     = t.feet;
            bool                                  hanging = t.way.Airborne();
            float                                 lastWallward = 0.0f;   ///< the face the last part held, for which way a corner goes
            for (std::size_t i = t.way.At(); i < t.way.Parts().size(); ++i) {
                const lc::TravelPart& part = t.way.Parts()[i];
                if (Stepped(part.kind)) {
                    hky::locomotion::SeqStep step;
                    const float        wallward = std::atan2(-part.lip.nx, -part.lip.ny);
                    const bool         onBeam   = i + 1 < t.way.Parts().size() && t.way.Parts()[i + 1].kind == Kind::Beam;
                    const std::int32_t arrival  = part.hangs || part.kind == Kind::Hands ? 2 : onBeam ? 1 : 0;
                    const bool         reach    = part.kind == Kind::Leap && hanging && part.hangs && std::hypot(part.end.x - was.x, part.end.y - was.y, part.end.z - was.z) <= kReach;
                    step.kind = part.kind == Kind::Leap ? (reach ? "Reach" : "Leap") : part.kind == Kind::Drop ? "Drop"
                              : part.kind == Kind::Hands ? (part.corner != 0 ? "Reach" : "Along")
                              : part.kind == Kind::Wall ? "Scramble" : part.down ? "Down" : "Climb";
                    /// @note The clip: by way on the wall for a move between catches (a reach, or a leap from a catch: 1 + the way, 0 being
                    ///       the catch from the air), and for one along a catch which way it goes (0 her left, 1 her right). A leap from a
                    ///       catch that goes away from the wall more than along it is off the wall: 9 to her left, 10 to her right.
                    std::int32_t clip = 0;
                    if (reach) clip = WayOnWall(was, part.end, wallward);
                    else if (part.kind == Kind::Leap && hanging) {
                        constexpr float kOff = 60.0f;
                        const float     dx = part.end.x - was.x, dy = part.end.y - was.y;
                        const float     away = -(dx * std::sin(wallward) + dy * std::cos(wallward)), side = dx * std::cos(wallward) - dy * std::sin(wallward);
                        clip = away > kOff && away > std::fabs(side) ? (side > 0.0f ? 10 : 9) : 1 + WayOnWall(was, part.end, wallward);
                    }
                    /// @note Round a corner from one face of a catch to the next (SplitCorners): a reach, by its clip: 8 inside to her left,
                    ///       9 inside to her right, 10 outside to her left, 11 outside to her right; going right, facing the face it leaves.
                    if (part.kind == Kind::Hands && part.corner != 0 && part.line.size() >= 2) {
                        const float dx = part.line[1].x - part.line[0].x, dy = part.line[1].y - part.line[0].y;
                        clip = (part.corner > 0 ? 8 : 10) + (dx * std::cos(lastWallward) - dy * std::sin(lastWallward) > 0.0f ? 1 : 0);
                    }
                    step.fields = { { "target", std::array<float, 4>{ part.end.x, part.end.y, part.end.z, 0.0f } }, { "rise", part.end.z - was.z }, { "facing", wallward },
                                    { "hold", part.kind == Kind::Hands && part.corner == 0 }, { "arrival", arrival }, { "from", std::int32_t{ hanging ? 2 : 0 } },
                                    /// @note A hang with no wall under it for her feet: the free hang's clips, not the braced.
                                    { "free", arrival == 2 && !part.lip.wall } };
                    /// @note A leap's time in the air: what a warp in its graph lands it in (warp-and-path.md 2a).
                    if (part.kind == Kind::Leap && !reach) step.fields.emplace_back("airTime", part.seconds);
                    /// @note The catch from the air: where in its clip it begins, so that both hands close on the lip as the leap lands;
                    ///       earlier than the clip's own start if the flight is longer than its reach.
                    if (part.kind == Kind::Leap && part.hangs && !hanging)
                        if (const lc::HangClip* hold = hang::Clip()) step.fields.emplace_back("clipStart", (std::max)(0.0f, hold->grip - part.seconds));
                    if (part.kind == Kind::Hands && part.corner == 0 && part.line.size() >= 2) {
                        /// @brief The catch, as the feet go along it: its path (CBPathModifier holds the body to it), facing the wall.
                        std::vector<lc::PathPoint> points;
                        for (const ph::Vec3& q : part.line) points.push_back({ q, wallward });
                        const ph::Vec3& a = part.line.front();
                        const ph::Vec3& b = part.line.back();
                        clip = (b.x - a.x) * std::cos(wallward) - (b.y - a.y) * std::sin(wallward) > 0.0f ? 1 : 0;
                        step.fields.emplace_back("path", std::make_shared<const lc::Path>(std::move(points)));
                    }
                    step.fields.emplace_back("clip", clip);
                    steps.push_back(std::move(step));
                }
                hanging = part.hangs || part.kind == Kind::Hands;
                lastWallward = std::atan2(-part.lip.nx, -part.lip.ny);
                was = part.end;
            }
            t.steps = static_cast<int>(steps.size()), t.stepsDone = 0, t.stepAt = t.way.At();
            if (steps.empty()) return;
            const std::string name = t.name;
            sequence::Send(&npc, "Traversal", { 2, std::move(steps), [name](const hky::locomotion::SeqReply& r) {
                                                   if (LogBudget())
                                                       LOG_INFO("travel: {}'s link {}{}", name, r.outcome == hky::locomotion::SeqReply::Outcome::Done ? "done" : "failed",
                                                                r.why.empty() ? std::string() : std::format(" ({})", r.why));
                                               } });
        }

        void Tell(RE::FormID id, const char* event, int times)
        {
            if (times <= 0) return;
            platform::thread::OnGameThread([id, event, times] {
                if (auto* a = RE::TESForm::LookupByID<RE::Actor>(id))
                    for (int i = 0; i < times; ++i) platform::physics::GameGraph(a).SendEvent(event);
            });
        }

        /// @brief Its graph lets go of the hold's path (CBPathModifier's `hold`, bound to TR_SeqHold), on the game's thread.
        void Unhold(RE::FormID id)
        {
            platform::thread::OnGameThread([id] {
                if (auto* a = RE::TESForm::LookupByID<RE::Actor>(id)) SetGraphBool(a, "TR_SeqHold", false);
            });
        }

        /// @brief The steps its way has gone past since last asked, told done.
        void CountSteps(RE::FormID id, Traveller& t)
        {
            if (!t.way.Going() || t.way.At() == t.stepAt) return;
            int past = 0;
            for (std::size_t i = t.stepAt; i < t.way.At() && i < t.way.Parts().size(); ++i) past += Stepped(t.way.Parts()[i].kind) ? 1 : 0;
            t.stepAt = t.way.At();
            /// @note The body is held to the hold's path only while it goes along it: the sequence sets `hold` at each step, and after the
            ///       last there is none to clear it.
            if (t.way.Parts()[t.way.At()].kind != lc::TravelPart::Kind::Hands) Unhold(id);
            past = (std::min)(past, t.steps - t.stepsDone);
            t.stepsDone += past;
            Tell(id, "TR_StepDone", past);
        }

        /// @brief The graph is told what the player's is told (CharHang.cpp): the hang's clip and its time, or the run up a wall's.
        void Pose(RE::Actor& npc, Traveller& t, const lc::HangClip& clip, float dt)
        {
            constexpr float kOff = 0.50f, kFoot = 0.72f, kUp = 1.02f, kLong = 4.0f;
            const bool      on   = t.way.Going() && t.step.does != lc::TravelStep::Do::Walk;
            /// @note On a link its graph's step states play the catch, the hang, the shimmy, the climb and the scramble (traversal-hfw.md P1.4,
            ///       P1.6, P2): the coded hang and run up a wall stand aside there. How far up the wall it is goes on being told, for both.
            const bool      walls = on && t.step.wall >= 0.0f;
            const Told      want  = walls && !t.onLink ? Told::Wall : !walls && on && t.step.pose >= 0.0f && !t.onLink ? Told::Hang : Told::Nothing;
            if (walls)
                SetGraphFloat(&npc, "TR_WallTime", std::clamp((t.step.wall < 0.5f ? kOff + (kFoot - kOff) * 2.0f * t.step.wall : kFoot + (kUp - kFoot) * (2.0f * t.step.wall - 1.0f)) / kLong, 0.0f, 1.0f));
            if (want == Told::Hang) {
                if (t.told != Told::Hang) t.poser.Clear();
                lc::HangAsk ask = t.step.hang;
                /// @note Told for one step of the physics, and this is a frame.
                ask.along *= dt / (std::max)(t.stepDt, 0.001f);
                hang::Play(npc, t.poser.Step(ask, dt), t.step.pose / (std::max)(clip.Length(), 0.1f));
            }
            if (want == t.told) return;
            t.told = want;
            const bool heard = platform::physics::GameGraph(&npc).SendEvent(want == Told::Hang ? "TR_Hang" : want == Told::Wall ? "TR_Wall" : "TR_HangEnd");
            if (!heard && LogBudget()) LOG_INFO("travel: {}'s graph does not hear that it {}", t.name, want == Told::Hang ? "hangs" : want == Told::Wall ? "goes up a wall" : "is over");
        }

        /// @brief Where its palms go, as the player's are told (CharHands.cpp): eased on and off here.
        void Hands(RE::Actor& npc, Traveller& t, float dt)
        {
            constexpr float kOn = 0.12f, kOff = 0.25f;
            static constexpr const char* kHas[]    = { "TR_HasHandHoldL", "TR_HasHandHoldR" };
            static constexpr const char* kWeight[] = { "TR_HandHoldWeightL", "TR_HandHoldWeightR" };
            static constexpr const char* kTarget[] = { "TR_HandIkTargetL", "TR_HandIkTargetR" };
            static constexpr const char* kNormal[] = { "TR_HandIkNormalL", "TR_HandIkNormalR" };
            static constexpr const char* kTurn[]   = { "TR_HandIkNormalOnL", "TR_HandIkNormalOnR" };
            /// @note Only as it faces the wall: a hand that is on before that is dragged across the body.
            constexpr float kFaces = 0.35f, kAway = 0.9f;
            const float off  = t.step.facing ? std::fabs(lc::HeadingDelta(*t.step.facing, npc.GetHeading(false))) : 0.0f;
            const float want = t.way.Going() && t.step.does != lc::TravelStep::Do::Walk ? t.step.hold * std::clamp((kAway - off) / (kAway - kFaces), 0.0f, 1.0f) : 0.0f, was = t.weight;
            /// @note Against what was drawn last, so against what was asked for then.
            if (was >= 1.0f && want >= 1.0f) {
                const float l = hands::PalmOff(&npc, 0, { t.palms[0].x, t.palms[0].y, t.palms[0].z }), r = hands::PalmOff(&npc, 1, { t.palms[1].x, t.palms[1].y, t.palms[1].z });
                t.off[0] += l, t.off[1] += r, t.worst[0] = (std::max)(t.worst[0], l), t.worst[1] = (std::max)(t.worst[1], r), ++t.seenOn;
                if (const RE::NiAVObject* root = npc.Get3D(false)) t.bodyOff += std::hypot(root->world.translate.x - t.feet.x, root->world.translate.y - t.feet.y, root->world.translate.z - t.feet.z);
                if (t.step.facing) t.turnOff += std::fabs(lc::HeadingDelta(*t.step.facing, npc.GetHeading(false)));
            } else if (t.seenOn > 0) {
                const float n = static_cast<float>(t.seenOn);
                static std::atomic<int> lines{ 0 };
                if (t.seenOn > 5 && lines.fetch_add(1, std::memory_order_relaxed) < 200)
                    LOG_INFO("travel: {}'s palms were {:.1f} and {:.1f} off their holds (at most {:.1f} and {:.1f}) over {} frames; drawn {:.1f} from its feet, {:.0f} deg from the wall", t.name, t.off[0] / n, t.off[1] / n,
                             t.worst[0], t.worst[1], t.seenOn, t.bodyOff / n, t.turnOff / n * 57.29578f);
                t.off = t.worst = {}, t.bodyOff = t.turnOff = 0.0f, t.seenOn = 0;
            }
            if (want > 0.0f) t.palms = t.step.hands;
            t.weight += std::clamp(want - t.weight, -dt / kOff, dt / kOn);
            if (t.weight <= 0.0f && was <= 0.0f) return;
            for (std::size_t i = 0; i < 2; ++i) {
                SetGraphBool(&npc, kHas[i], t.weight > 0.0f);
                SetGraphFloat(&npc, kWeight[i], t.weight);
                SetGraphFloat(&npc, kTurn[i], 0.0f);
                SetGraphPoint(&npc, kTarget[i], RE::NiPoint3{ t.palms[i].x, t.palms[i].y, t.palms[i].z });
                SetGraphPoint(&npc, kNormal[i], RE::NiPoint3{ 0.0f, 0.0f, 1.0f });
            }
            static std::atomic<bool> logged{ false };
            if (!logged.exchange(true)) LOG_INFO("travel: the first hands on a ledge, {}'s", t.name);
        }

        /// @brief Where it is among the others, and where it means to go.
        void Says(RE::FormID self, const Traveller& t)
        {
            lc::Crowd::Here here;
            here.feet = t.feet, here.stays = t.perch && !t.way.Going();
            here.on   = t.perch.has_value() || t.way.Airborne();
            if (t.way.Going()) {
                here.on = here.on || OnPlace(t.way);
                here.to = t.way.To();
                t.way.Ahead(here.next, 2);
            }
            People().Set(self, here, Now());
        }

        /// @brief The failsafe for an NPC whose path keeps failing puts it back on the navmesh: off it is where a way goes.
        std::uint64_t OnWarp(Warp::Next next, RE::Actor* actor, void* message)
        {
            if (!Going(actor)) return next(actor, message);
            if (LogBudget()) LOG_INFO("travel: {} is not warped, being on a way", actor->GetName());
            return 1;
        }
        /// @brief The engine moves an NPC that is out of sight and far off along the navmesh, its height with it. 1: not this one.
        std::int64_t OnMoveOnNavmesh(OnNavmesh::Next next, RE::Actor* actor, float* at, float* by, int flag) { return Going(actor) ? 1 : next(actor, at, by, flag); }

        [[maybe_unused]] const bool s_warp    = Warp::Subscribe(&OnWarp, platform::hooks::Priority::Normal, "CharTravel");
        [[maybe_unused]] const bool s_navmesh = OnNavmesh::Subscribe(&OnMoveOnNavmesh, platform::hooks::Priority::Normal, "CharTravel");
    }

    Chasers Chase() { return g_chase.load(std::memory_order_relaxed); }
    void    SetChase(Chasers who)
    {
        const bool called = g_called.exchange(false, std::memory_order_relaxed);
        if (g_chase.exchange(who, std::memory_order_relaxed) == who && !called) return;
        if (who != Chasers::Nobody) g_any.store(true, std::memory_order_release);
        LOG_INFO("travel: {} after her", who == Chasers::Everyone ? "everyone near comes" : who == Chasers::Nazeems ? "the Nazeems come" : "nobody comes");
    }

    namespace {
        /// @brief The game's thread alone.
        std::vector<RE::ObjectRefHandle>& Sent()
        {
            static auto* sent = new std::vector<RE::ObjectRefHandle>;
            return *sent;
        }
    }
    void SendNazeems(int count)
    {
        SetChase(Chasers::Nazeems);
        platform::thread::OnGameThread([count] {
            auto*       player = RE::PlayerCharacter::GetSingleton();
            auto*       data   = RE::TESDataHandler::GetSingleton();
            auto*       tes    = RE::TES::GetSingleton();
            auto*       base   = RE::TESForm::LookupByID<RE::TESNPC>(kNazeem);
            const auto  tiles  = cells::Tiles();
            auto*       own    = player ? player->GetParentCell() : nullptr;
            if (!data || !tes || !base || !own || !tiles) {
                LOG_WARN("travel: no Nazeems: {}", !base ? "his record is not there" : !tiles ? "no cell of ours is built round her" : "there is no cell");
                return;
            }
            auto& sent = Sent();
            std::erase_if(sent, [](const RE::ObjectRefHandle& h) { const auto ref = h.get(); return !ref || ref->IsDeleted() || ref->IsDisabled(); });
            const RE::NiPoint3    at = player->GetPosition();
            int                   put = 0;
            std::vector<ph::Vec3> used;
            /// @note All round her, from a little way off outward; a golden angle's turn between one and the next.
            for (int i = 0; i < 400 && static_cast<int>(sent.size()) < count; ++i) {
                const float a = 2.3999632f * static_cast<float>(i), r = 350.0f + 2.0f * static_cast<float>(i);
                /// @note On our navmesh's floor (the game's or ours), within 200 over or 600 under her: a place a person stands.
                const auto on = tiles->Nearest({ at.x + r * std::sin(a), at.y + r * std::cos(a), at.z - 200.0f }, { 24.0f, 24.0f, 400.0f });
                if (!on) continue;
                const ph::Vec3 to = *on;
                if (std::any_of(used.begin(), used.end(), [&](const ph::Vec3& u) { return Level(u, to) < 70.0f; })) continue;
                const RE::NiPoint3 p{ to.x, to.y, to.z + 4.0f };
                auto*              cell = own->IsInteriorCell() ? own : tes->GetCell(p);
                if (!cell) continue;
                const auto handle = data->CreateReferenceAtLocation(base, p, { 0.0f, 0.0f, std::atan2(at.x - p.x, at.y - p.y) }, cell, player->GetWorldspace(), nullptr, nullptr, RE::ObjectRefHandle(), false, true);
                if (!handle) continue;
                sent.push_back(handle), used.push_back(to), ++put;
            }
            LOG_INFO("travel: {} more Nazeems, {} in all", put, sent.size());
        });
    }
    void RemoveNazeems()
    {
        if (Chase() == Chasers::Nazeems) SetChase(Chasers::Nobody);
        platform::thread::OnGameThread([] {
            int gone = 0;
            for (const RE::ObjectRefHandle& h : std::exchange(Sent(), {}))
                if (const auto ref = h.get()) ref->Disable(), ref->SetDelete(true), ++gone;
            LOG_INFO("travel: {} Nazeems sent home", gone);
        });
    }

    void CallHere()
    {
        auto* player = RE::PlayerCharacter::GetSingleton();
        if (!player) return;
        const RE::NiPoint3 p = player->GetPosition();
        {
            std::scoped_lock lock(g_goal.lock);
            g_goal.at = { p.x, p.y, p.z }, g_goal.have = true;
        }
        g_chase.store(Chasers::Nobody, std::memory_order_relaxed), g_called.store(true, std::memory_order_relaxed), g_any.store(true, std::memory_order_release);
        LOG_INFO("travel: everyone near to ({:.0f}, {:.0f}, {:.0f})", p.x, p.y, p.z);
    }

    std::string Words()
    {
        int              going = 0, off = 0, there = 0, waits = 0;
        Table&           t = T();
        std::shared_lock read(t.lock);
        for (const auto& [id, p] : t.all) {
            /// @note Never waited for with the table held: who has it may be waiting for the table.
            std::unique_lock lock(p->lock, std::try_to_lock);
            if (!lock || Now() - p->seen > 2.0) continue;
            if (p->way.Going()) ++going, off += p->way.Parts()[p->way.At()].kind != lc::TravelPart::Kind::Walk;
            else there += p->there, waits += p->waits && p->wanted && !p->there;
        }
        return std::format("{} on their way, {} of them off the ground; {} there; {} in line for a place; {} as near as they get", going, off, there, People().Waiting(Now()), waits);
    }

    bool Follows(const hky::nav::Link& link, std::span<const hky::locomotion::LinkStop> stops) { return lc::FollowsLink(link, stops, FollowRules(), lc::WayAsk{}.run); }

    bool Steer(RE::Actor& npc, float dt, Drive& out)
    {
        if (!g_any.load(std::memory_order_acquire)) return false;
        const bool   wants = Wants(npc);
        Traveller*   known = Known(npc.GetFormID());
        /// @note A link of a way our router wrote: its start within reach, it is looked at here, and taken out below once the traveller is
        ///       free for it (else a way written meanwhile could land behind it: the review).
        const RE::NiPoint3     here = npc.GetPosition();
        std::optional<LinkLeg> leg;
        /// @note Not while a link's new moves go on: the next leg waits for them (the review).
        if (!wants && !npcmoves::Moving(npc.GetFormID())) {
            constexpr float  kReach = 64.0f, kUp = 96.0f;
            Legs&            legs = L();
            std::scoped_lock held(legs.lock);
            if (const auto it = legs.of.find(npc.GetFormID()); it != legs.of.end() && !it->second.empty()) {
                const LinkLeg& next = it->second.front();
                if (std::hypot(next.from.x - here.x, next.from.y - here.y) < kReach && std::fabs(next.from.z - here.z) < kUp) leg = next;
            }
        }
        if (!wants && !known && !leg) return false;
        const auto* clip = hang::Clip();
        if (!clip || !rail::On()) return false;
        Traveller&       t = known ? *known : Of(npc.GetFormID());
        std::scoped_lock lock(t.lock);
        const double     now = Now();
        if (t.name.empty()) t.name = npc.GetName();
        const RE::NiPoint3 p = here;
        t.sinceStep += dt;
        /// @note The last link not judged yet (its moves just ended), or still on a way: the leg stays in its list for a later frame, so a
        ///       failed link is shunned first. Free for it, it is taken out, if it is still the first.
        if (leg && (t.onLink || t.newMoves || t.way.Going())) leg.reset();
        if (leg) {
            Legs&            legs = L();
            std::scoped_lock held(legs.lock);
            const auto       it   = legs.of.find(npc.GetFormID());
            const bool       same = it != legs.of.end() && !it->second.empty() && it->second.front().id == leg->id && it->second.front().from == leg->from;
            if (same) it->second.erase(it->second.begin());
            else leg.reset();
        }
        if (leg && !t.way.Going()) {
            t.onLink = true, t.linkLost = false, t.linkId = leg->id, t.linkEnd = leg->to, t.steps = t.stepsDone = 0;
            t.feet = { p.x, p.y, p.z };
            if (!leg->beam.empty()) {
                /// @note On foot onto its line, then along it, carried (the user's, 2026-12-21: Lydia goes on the beam with the player).
                lc::TravelPart on, along;
                on.kind = lc::TravelPart::Kind::Walk, on.line = { t.feet, leg->beam.front() }, on.end = leg->beam.front();
                along.kind = lc::TravelPart::Kind::Beam, along.line = leg->beam, along.end = leg->beam.back();
                t.way.Begin({ std::move(on), std::move(along) }), t.goal = leg->to, t.foundAt = now, t.there = false, t.perch.reset();
                if (LogBudget()) LOG_INFO("travel: {} goes along a narrow top, {} point(s), to ({:.0f}, {:.0f}, {:.0f})", t.name, leg->beam.size(), leg->to.x, leg->to.y, leg->to.z);
            } else {
                hky::nav::PathResult path;
                hky::nav::Link       link;
                link.kind = leg->kind, link.id = leg->id, link.from = leg->from, link.to = leg->to, link.source = leg->source;
                if (npcmoves::On() && npcmoves::Begin(npc, link)) {
                    ++t.links;
                    t.newMoves = true, t.goal = leg->to, t.foundAt = now, t.there = false, t.perch.reset(), t.step = {}, t.step.heading = npc.GetAngleZ();
                    t.seen = now;
                    out    = { t.step.heading, 0.0f, t.step.heading };
                    return true;
                }
                /// @note From where it stands, on foot to the link's start first: a leap left from up to kReach off would fly another
                ///       arc than the one its clearance was found for (the follower sim: through the edge it climbs onto).
                path.corners = { ph::Vec3{ p.x, p.y, p.z }, leg->from, leg->to }, path.via = { std::nullopt, link, std::nullopt };
                path.on = { std::nullopt, std::nullopt, std::nullopt }, path.complete = true;
                lc::PathParts parts = lc::PartsOfPath(path, FollowRules(), lc::WayAsk{}.run, cells::StopsOf);
                if (!parts.whole || parts.parts.empty()) {
                    t.onLink = false;
                    if (LogBudget()) LOG_INFO("travel: {} cannot take our {} link from ({:.0f}, {:.0f}, {:.0f}): no leg for it", t.name, hky::nav::Name(leg->kind), leg->from.x, leg->from.y, leg->from.z);
                } else {
                    t.way.Begin(std::move(parts.parts)), t.goal = leg->to, t.foundAt = now, t.there = false, t.perch.reset();
                    SendSteps(npc, t);
                    if (LogBudget())
                        LOG_INFO("travel: {} takes our {} link {} from ({:.0f}, {:.0f}, {:.0f}) to ({:.0f}, {:.0f}, {:.0f})", t.name, hky::nav::Name(leg->kind), leg->id, leg->from.x,
                                 leg->from.y, leg->from.z, leg->to.x, leg->to.y, leg->to.z);
                }
            }
        }
        /// @note Its own way's walk has come to the link it goes to (Seek, with the new moves): that link is made on the parkour run now.
        if (t.nextLink && !t.newMoves && !t.way.Going()) {
            const hky::nav::Link link = *t.nextLink;
            t.nextLink.reset();
            constexpr float kReach = 64.0f, kUp = 96.0f;
            if (std::hypot(link.from.x - p.x, link.from.y - p.y) < kReach && std::fabs(link.from.z - p.z) < kUp && npcmoves::Begin(npc, link)) {
                t.onLink = true, t.linkLost = false, t.linkId = link.id, t.linkEnd = link.to, t.steps = t.stepsDone = 0, t.newMoves = true, ++t.links;
                t.feet = { p.x, p.y, p.z }, t.goal = link.to, t.foundAt = now, t.there = false, t.perch.reset(), t.step = {}, t.step.heading = npc.GetAngleZ();
            }
        }
        /// @note On a link's new moves its physics step moves it, and the frame only holds the AI off: while its body is stepped.
        if (t.newMoves && t.sinceStep > 0.5f && now - t.foundAt > 0.5) {
            npcmoves::Abort(npc);
            t.newMoves = false, t.linkLost = true;
        }
        if (t.newMoves) {
            t.seen = now, t.feet = { p.x, p.y, p.z };
            out    = { t.step.heading, 0.0f, t.step.heading };
            return true;
        }
        if (t.onLink) CountSteps(npc.GetFormID(), t);
        /// @note The link gone (or given up): its graph hears its steps are done, on the game's thread, and the engine's follower has it back.
        if (t.onLink && !t.way.Going()) {
            t.onLink            = false;
            Unhold(npc.GetFormID());
            const RE::FormID id = npc.GetFormID();
            /// @note Landing elsewhere than its end is as much a failed step as coming off the leg.
            constexpr float kLanded = 64.0f, kLandedUp = 48.0f;
            if (Level(ph::Vec3{ p.x, p.y, p.z }, t.linkEnd) > kLanded || std::fabs(p.z - t.linkEnd.z) > kLandedUp) t.linkLost = true;
            /// @note A failed step leaves that link out of its ways a while: else the engine asks again, gets the same way, and it comes
            ///       back to the same link (a guard in Riften, 82 times). New moves told their own graph already: no step events then.
            const bool told = t.steps == 0 && t.stepsDone == 0;
            if (t.linkLost) {
                Legs&            legs = L();
                std::scoped_lock held(legs.lock);
                auto&            mine = legs.failed[id];
                std::erase_if(mine, [&](const auto& f) { return f.second <= now; });
                mine.push_back({ t.linkId, now + kLinkShunned });
                legs.of.erase(id);
                if (!told) Tell(id, "TR_StepFailed", t.steps > t.stepsDone ? 1 : 0);
            } else if (!told) Tell(id, "TR_StepDone", t.steps - t.stepsDone);
        }
        if (now - t.seen > 1.0) t.feet = { p.x, p.y, p.z };
        t.seen = now, t.wanted = wants;
        if (t.perch && Level(t.feet, *t.perch) > kLeaves) t.perch.reset();
        /// @note Its physics is not run any more (out of sight, knocked down, another state): what the last step said is not so now.
        constexpr double kStill = 0.5;
        if (t.way.Going() && t.sinceStep > kStill && now - t.foundAt > kStill) {
            if (LogBudget()) LOG_INFO("travel: {}'s body is not moved any more at ({:.0f}, {:.0f}, {:.0f}), so its way is dropped", t.name, p.x, p.y, p.z);
            t.way.End(), t.perch.reset(), t.askAt = now + kNoWayMost, t.feet = { p.x, p.y, p.z };
            t.blocked = t.tried = t.gaveUp = false;
        }
        Hands(npc, t, dt);
        ph::Vec3   goal;
        const bool have = wants && GoalNow(goal);
        if (t.perch && t.home && !t.down && t.none >= kTries) {
            t.down = true, t.none = 0, t.askAt = now;
            if (LogBudget()) LOG_INFO("travel: {} comes down again, with no way on from ({:.0f}, {:.0f}, {:.0f})", t.name, t.feet.x, t.feet.y, t.feet.z);
        }
        if (t.down && t.home) goal = *t.home;
        /// @note Nobody wants them up there any more, and what they wait for they will not get.
        if (!have && t.gaveUp && t.way.Going()) t.way.End(), t.gaveUp = t.blocked = t.tried = false;
        if (!have && !t.way.Going()) return Pose(npc, t, *clip, dt), false;

        const float away = have ? Level(t.feet, goal) : 0.0f, over = have ? std::fabs(t.feet.z - goal.z) : 0.0f;
        const bool  close = have && away < kThere + (t.there ? kLeaves : 0.0f) && over < kLevel;
        const bool  walks = !t.way.Going() || t.way.Parts()[t.way.At()].kind == lc::TravelPart::Kind::Walk;
        if (close && walks && !t.way.Airborne()) {
            t.way.End(), t.there = !t.down, t.down = false, t.none = 0, t.blocked = t.tried = t.gaveUp = false;
            Pose(npc, t, *clip, dt);
            out = { 0.0f, 0.0f, std::atan2(goal.x - t.feet.x, goal.y - t.feet.y) };
            return true;
        }
        t.there = false;
        const bool round = t.way.Going() && (t.gaveUp || (t.blocked && !t.tried));
        if (have && (!t.way.Going() || round || (walks && (Level(t.goal, goal) > (std::max)(kMoved, 0.25f * away) || std::fabs(t.goal.z - goal.z) > kLevel || now - t.foundAt > kOld + 0.002 * away)))) Serve(npc.GetFormID(), t, goal, now);
        Pose(npc, t, *clip, dt);
        if (!t.way.Going()) {
            if (!have || (!t.perch && !t.waits)) return false;
            /// @note With no way on for now they wait for one where they are, and look the way they would go.
            out = { 0.0f, 0.0f, std::atan2(goal.x - t.feet.x, goal.y - t.feet.y) };
            return true;
        }
        const lc::TravelStep& s = t.step;
        switch (s.does) {
        case lc::TravelStep::Do::Walk: out = { s.heading, s.speed, s.facing }; break;
        case lc::TravelStep::Do::Carry: {
            const float v = std::hypot(s.velocity.x, s.velocity.y);
            out           = { v > 20.0f ? std::atan2(s.velocity.x, s.velocity.y) : npc.GetHeading(false), s.pose >= 0.0f || s.wall >= 0.0f ? 0.0f : v, s.facing };
            break;
        }
        default: out = { 0.0f, 0.0f, s.facing }; break;
        }
        /// @note Held to a path by its graph (CBPathModifier, P1.3): it faces as the path faces.
        if (const std::optional<float> faces = CB::feature::path::Facing(npc.GetFormID())) out.facing = faces;
        /// @note On a warp it faces as the warp turns it: the clip's own turn and what is left to the hold, once.
        if (const std::optional<float> faces = warp::Facing(npc.GetFormID())) out.facing = faces;
        /// @note An idle that moves the body itself holds them where they are: they have somewhere to be.
        constexpr double kAsksAgain = 2.0;
        if (out.speed > 0.0f && now - t.freed > kAsksAgain && GraphMovesActor(&npc)[0]) {
            t.freed = now;
            platform::physics::GameGraph(&npc).SendEvent("IdleForceDefaultState");
        }
        return true;
    }

    bool Step(const ::bhkCharacterController& ctrl, const Hull& hull, float dt, lc::TravelStep& out)
    {
        if (!g_any.load(std::memory_order_acquire) || !hull.valid) return false;
        const auto actor = ManagedActor(ctrl);
        Traveller* t     = actor ? Known(actor->GetFormID()) : nullptr;
        const auto* clip = hang::Clip();
        if (!t) return false;
        const RE::FormID      self = actor->GetFormID();
        std::unique_lock      lock(t->lock);
        const ph::Vec3        was = t->feet;
        t->feet = { hull.cx * k, hull.cy * k, hull.feetZ * k }, t->steppedAt = Now(), t->stepDt = dt, t->sinceStep = 0.0f;
        const ph::Vec3 velocity{ (t->feet.x - was.x) / (std::max)(dt, 1.0e-4f), (t->feet.y - was.y) / (std::max)(dt, 1.0e-4f), (t->feet.z - was.z) / (std::max)(dt, 1.0e-4f) };
        /// @note Flag 8 is kSupport: something under its feet holds it.
        const bool grounded = ctrl.IsFlagSet(8);
        /// @note After its moves the run tells its graph a while more (CharNpcMoves), the body its own.
        if (!t->newMoves && npcmoves::Running(self)) npcmoves::Step(*actor, t->feet, velocity, grounded, dt);
        /// @note A link's new moves (CharNpcMoves): the run has the body, or lets it go on its own, until the moves are made or given up.
        if (t->newMoves) {
            const npcmoves::Motion m = npcmoves::Step(*actor, t->feet, velocity, grounded, dt);
            t->step.heading          = m.heading;
            using Do                 = npcmoves::Motion::Do;
            if (m.does == Do::Done || m.does == Do::Failed) {
                t->newMoves = false, t->linkLost = m.does == Do::Failed;
                return false;
            }
            if (m.does == Do::Own) return false;
            out = {}, out.does = m.does == Do::Carry ? lc::TravelStep::Do::Carry : lc::TravelStep::Do::Wait, out.velocity = m.velocity, out.air = m.air;
            out.heading = m.heading, out.facing = m.heading, t->step = out;
            return true;
        }
        if (!clip) return false;
        Says(self, *t);
        if (!t->way.Going()) {
            /// @note Where a way ended on something narrow the floor's rays may miss it, and there they stay put.
            constexpr float kOn = 30.0f;
            if (!t->wanted || !t->perch || Level(t->feet, *t->perch) > kOn || std::fabs(t->feet.z - t->perch->z) > kOn) return false;
            out = {}, out.does = lc::TravelStep::Do::Wait, t->step = out;
            return true;
        }
        const std::size_t part = t->way.At();
        const ph::Vec3    feet = t->feet;
        const double      now  = Now();
        const auto        kind = t->way.Parts()[part].kind;
        std::vector<ph::Vec3> ahead;
        t->way.Ahead(ahead, 1);
        if (!ahead.empty() && Level(ahead.front(), t->place) + std::fabs(ahead.front().z - t->place.z) > 1.0f) t->place = ahead.front(), t->tried = t->gaveUp = false;
        const auto free = [&](const ph::Vec3& at) {
            if (t->gaveUp) return false;
            const lc::Crowd::Turn turn = People().Ask(self, at, now);
            if (turn == lc::Crowd::Turn::GiveUp) {
                t->gaveUp = true, t->askAt = now;
                if (LogBudget()) LOG_INFO("travel: {} gives up on ({:.0f}, {:.0f}, {:.0f}), and looks elsewhere", t->name, at.x, at.y, at.z);
            }
            return turn == lc::Crowd::Turn::Go;
        };
        if (kind == lc::TravelPart::Kind::Walk && !ahead.empty() && t->blocked)
            if (const int before = People().InLine(self, ahead.front(), now); before > 0 && Level(feet, t->way.Parts()[part].end) < kElbow * static_cast<float>(before) && !free(ahead.front())) {
                out = {}, out.does = lc::TravelStep::Do::Wait, out.blocked = true;
                out.facing = std::atan2(ahead.front().x - feet.x, ahead.front().y - feet.y);
                t->step    = out;
                return true;
            }
        /// @note Its graph's warp flies its leaps (CharStateWrapper's TravelStep): another arc than the way's own, to the same landing.
        t->way.CarriedByAnother(warp::Carries(self));
        out        = t->way.Step(*clip, feet, dt, free, [&](lc::LipPoint& lip) { return hang::LipNow(hull, lip); });
        /// @note Still on foot to it they can look for a way round already.
        t->blocked = out.blocked || (kind == lc::TravelPart::Kind::Walk && !ahead.empty() && People().Blocked(self, ahead.front(), now));
        /// @note Never handed on: what is no number stays one in everything it touches.
        if (!std::isfinite(out.velocity.x) || !std::isfinite(out.velocity.y) || !std::isfinite(out.velocity.z)) {
            if (LogBudget()) LOG_WARN("travel: {} was to go at no speed there is, on leg {} of {}", t->name, part + 1, t->way.Parts().size());
            out = {}, out.does = lc::TravelStep::Do::Lost;
        }
        const float went = t->step.heading;
        t->step = out;
        if (out.does == lc::TravelStep::Do::Lost) t->step.heading = went;
        const bool narrow = part < t->way.Parts().size() && t->way.Parts()[part].kind != lc::TravelPart::Kind::Walk;
        if (out.does == lc::TravelStep::Do::Lost) {
            if (t->onLink) t->linkLost = true;
            if (LogBudget()) LOG_INFO("travel: {} is off the way at leg {} of {}, at ({:.0f}, {:.0f}, {:.0f})", t->name, part + 1, t->way.Parts().size(), feet.x, feet.y, feet.z);
            /// @note Not there again for a while, by the same rule as a place they waited for too long.
            if (kind == lc::TravelPart::Kind::Walk) {
                constexpr float kBefore = 30.0f;
                const float     h = t->step.heading;
                t->stuck.push_back({ { feet.x + kBefore * std::sin(h), feet.y + kBefore * std::cos(h), feet.z }, now + lc::CrowdTunables{}.shuns });
            } else if (!ahead.empty()) People().Shun(self, ahead.front(), now);
            t->way.End(), t->askAt = Now() + kAgain, t->blocked = t->tried = t->gaveUp = false;
        } else if (!t->way.Going()) {
            if (narrow) t->perch = feet;
            t->blocked = t->tried = t->gaveUp = false;
            if (LogBudget()) LOG_INFO("travel: {} is at the end of the way, at ({:.0f}, {:.0f}, {:.0f})", t->name, feet.x, feet.y, feet.z);
        }
        return true;
    }

    float Lean(const RE::Actor* actor)
    {
        if (!actor || !g_any.load(std::memory_order_acquire)) return 0.0f;
        Traveller* t = Known(actor->GetFormID());
        if (!t) return 0.0f;
        /// @note Never waited for: the graph's update asks this holding the graph manager's lock, and a traveller's lock may be held
        ///       by one asking the graph (the review: a freeze). Busy, the last answer stands.
        std::unique_lock lock(t->lock, std::try_to_lock);
        if (!lock) return t->lean.load(std::memory_order_relaxed);
        const float lean = t->way.Going() && t->step.does != lc::TravelStep::Do::Walk ? t->step.lean : 0.0f;
        t->lean.store(lean, std::memory_order_relaxed);
        return lean;
    }

    bool Going(const RE::Actor* actor)
    {
        if (!actor || !g_any.load(std::memory_order_acquire)) return false;
        Traveller* t = Known(actor->GetFormID());
        if (!t) return false;
        std::scoped_lock lock(t->lock);
        /// @note Once nobody is wanted up there any more the engine may fetch them down.
        return (t->way.Going() || t->newMoves || (t->wanted && (t->perch || t->there || t->waits))) && Now() - t->seen < 1.0;
    }

    namespace {
        struct Leaping {
            std::mutex lock;
            ph::Vec3   to;
            double     until = -1.0e9;
        };
        Leaping g_hers;
    }
    void HerLeap(const ph::Vec3& to, float seconds)
    {
        std::scoped_lock lock(g_hers.lock);
        g_hers.to = to, g_hers.until = Now() + seconds + 0.1;
    }
    void Her(const ph::Vec3& feet, bool on)
    {
        lc::Crowd::Here here{ .feet = feet, .on = on, .first = true };
        {
            std::scoped_lock lock(g_hers.lock);
            if (Now() < g_hers.until) here.to = g_hers.to;
        }
        People().Set(move::kPlayerId, here, Now());
    }

    void Taken(RE::FormID self, std::vector<ph::Vec3>& out)
    {
        out.clear();
        if (g_any.load(std::memory_order_acquire)) People().Taken(self, out, nullptr, Now());
    }

    void Lines(std::vector<std::vector<ph::Vec3>>& out)
    {
        if (!g_any.load(std::memory_order_acquire)) return;
        Table&           t = T();
        std::shared_lock read(t.lock);
        for (const auto& [id, p] : t.all) {
            std::unique_lock lock(p->lock, std::try_to_lock);
            if (!lock || Now() - p->seen > 2.0 || !p->way.Going()) continue;
            std::vector<ph::Vec3> line{ p->feet };
            for (std::size_t i = p->way.At(); i < p->way.Parts().size(); ++i) line.insert(line.end(), p->way.Parts()[i].line.begin() + (i == p->way.At()), p->way.Parts()[i].line.end());
            out.push_back(std::move(line));
        }
    }

    bool LinkFailed(RE::FormID npc, std::uint32_t id)
    {
        Legs&            l = L();
        std::scoped_lock held(l.lock);
        const auto       it = l.failed.find(npc);
        if (it == l.failed.end()) return false;
        const double now = Now();
        return std::any_of(it->second.begin(), it->second.end(), [&](const auto& f) { return f.first == id && f.second > now; });
    }

    void LinkWay(RE::FormID npc, std::vector<LinkLeg> legs)
    {
        {
            Legs&            l = L();
            std::scoped_lock held(l.lock);
            if (legs.empty()) l.of.erase(npc);
            else l.of[npc] = std::move(legs);
        }
        g_any.store(true, std::memory_order_release);
    }

    namespace {
        /// @brief Each NPC's latest built path, and when.
        struct BuiltPath {
            std::shared_ptr<const lc::Path> path;
            double                          at = 0.0;
        };
        std::mutex                                      g_builtLock;
        std::unordered_map<RE::FormID, BuiltPath>       g_built;
        /// @brief A path older than this is no longer the one it follows (seconds).
        constexpr double kBuiltKept = 30.0;
    }

    void Built(RE::FormID npc, std::vector<ph::Vec3> nodes)
    {
        if (nodes.size() < 2) return;
        std::vector<lc::PathPoint> points;
        points.reserve(nodes.size());
        for (const ph::Vec3& n : nodes) points.push_back({ n });
        auto             path = std::make_shared<const lc::Path>(std::move(points));
        std::scoped_lock held(g_builtLock);
        /// @note A town's sandboxing builds paths for everyone: past this many the oldest go.
        if (g_built.size() > 512)
            std::erase_if(g_built, [now = std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count()](const auto& e) {
                return now - e.second.at > kBuiltKept;
            });
        g_built[npc] = { std::move(path), std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count() };
    }

    std::shared_ptr<const lc::Path> Following(RE::FormID npc)
    {
        static const bool on = core::debug::On("npcs.pursuit");
        if (!on) return nullptr;
        std::scoped_lock held(g_builtLock);
        const auto       it = g_built.find(npc);
        if (it == g_built.end() || std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count() - it->second.at > kBuiltKept) return nullptr;
        return it->second.path;
    }

    std::optional<ph::Vec3> Pursue(RE::FormID npc, const ph::Vec3& feet, float speed, float want)
    {
        const std::shared_ptr<const lc::Path> path = Following(npc);
        if (!path) return std::nullopt;
        const auto p = lc::Pursue(*path, feet, speed, want);
        if (!p) return std::nullopt;
        return p->velocity;
    }

}  // namespace CB::feature::controller::travel
