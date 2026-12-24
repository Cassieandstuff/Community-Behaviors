#include "PCH.h"

#include "CharCells.h"
#include "CharNodes.h"
#include "CharTravel.h"
#include "features/Sequence/SequenceModifier.h"
#include <core/debug/Settings.h>
#include <platform/bench/Bench.h>
#include <platform/game/DefaultObjects.h>
#include <platform/game/Movement.h>
#include <platform/hooks/Override.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <mutex>
#include <optional>
#include <unordered_map>
#include <cstdint>
#include <cstring>
#include <format>
#include <functional>
#include <string>
#include <string_view>
#include <thread>

/// @file
/// @brief The engine's own path requests and the paths it builds for them, written to the log and changed in nothing
///        (traversal-cell-build.md step 8a): who asks, from where to where, on which thread the path is built, and what
///        its nodes are (where, on which navmesh triangle, and the movement message each carries).
/// @note  Read only: both hooks call the original and only read what it took or made.
/// @note  The shadow (step 8b): for a human NPC in the player's world, each path the engine built is asked of our own
///        navmesh too (vanilla's floor, our upper layer, our links), on the same path thread, and the two are compared.
///        Ours is only logged, where it did not answer.
/// @note  The answer (step 8c-2), through the engine: its builder plans the long range itself (virtual nodes, one per navmesh), then
///        asks for the detailed way between them (PathBuilder_DetailedBetween). For a human NPC in the player's world, ours answers
///        that ask: the one stretch from start to goal, walking (links left out until NPCs can take them), each corner on the game's
///        navmesh and triangle, or on our own layer with none (as the engine's own start nodes off the mesh are), put on the path with
///        the engine's own append (tangents zero: corners, as it takes at a path's start). Where ours cannot (an end off our tiles, a
///        door at the end, more than one stretch, no whole way walking), the engine's own builder answers, as for everyone else.
/// @note  Arriving (step 8, P0-3): a goal across our links or on our layer keeps a goal radius of its own floor (OnFloors), so the
///        engine's builder does not take the floor under a roof for the player on it.

namespace CB::feature::controller::pathlog {

    namespace {

        namespace game = platform::game;

        /// @brief Whether the requests and paths are logged. DevBench's cb.feature "paths.log".
        std::atomic<bool> g_on{ true };
        [[maybe_unused]] const bool s_switch = platform::bench::AddSwitch(
            "paths.log", "The engine's path requests and the paths it builds for them go to the log (read only, at most a few a second).", g_on);
        /// @brief Whether our way is written in where the engine's is not whole and ours walks all the way on its floor. DevBench's cb.feature "paths.answer".
        std::atomic<bool> g_answer{ true };
        [[maybe_unused]] const bool s_answerSwitch = platform::bench::AddSwitch(
            "paths.answer", "Where the engine finds no whole way for a human NPC and our navmesh does, walking on the game's own floor all the way, ours becomes its path.", g_answer);

        /// @brief At most `kPerSecond` requests and as many paths a second, so a town's sandboxing does not flood the log.
        constexpr int kPerSecond = 6;
        /// @brief Nodes written per path; the rest are counted.
        constexpr std::uint32_t kNodes = 16;

        struct Budget {
            std::atomic<std::int64_t> second{ 0 };
            std::atomic<int>          used{ 0 };
            std::atomic<int>          dropped{ 0 };

            /// @return whether one more line fits this second; `skipped` gets how many were held back since the last that did
            bool Take(int& skipped)
            {
                const std::int64_t now = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
                if (second.exchange(now) != now) used = 0;
                if (used.fetch_add(1) >= kPerSecond) {
                    ++dropped;
                    return false;
                }
                skipped = dropped.exchange(0);
                return true;
            }
        };
        Budget g_requests, g_paths, g_floors;

        /// @brief The class name an engine object's RTTI gives (".?AVMovementMessageJump@@" read as "MovementMessageJump").
        /// @note  MSVC x64: the vtable's slot -1 is the complete object locator; its type descriptor is an image-relative offset at +0x0c
        ///        and the decorated name sits at +0x10 in the descriptor.
        std::string ClassName(const void* object)
        {
            if (!object) return "-";
            const auto  base    = REL::Module::get().base();
            const auto* vtable  = *reinterpret_cast<const std::uintptr_t* const*>(object);
            const auto  locator = vtable[-1];
            const auto  type    = base + *reinterpret_cast<const std::uint32_t*>(locator + 0x0c);
            std::string name    = reinterpret_cast<const char*>(type + 0x10);
            if (name.starts_with(".?AV") || name.starts_with(".?AU")) name = name.substr(4);
            if (const auto at = name.find("@@"); at != std::string::npos) name.resize(at);
            return name;
        }

        std::string Where(const RE::BSPathingLocation& at)
        {
            std::string out = std::format("({:.0f}, {:.0f}, {:.0f})", at.location.x, at.location.y, at.location.z);
            if (at.navMeshInfo) out += std::format(" navmesh {:08X}", at.navMeshInfo->navMeshID);
            else out += " no navmesh";
            if (at.triangle != 0xFFFF) out += std::format(" tri {}", at.triangle);
            if (at.flags) out += std::format(" flags {:02X}", at.flags);
            return out;
        }

        std::uint64_t ThreadNumber() { return std::hash<std::thread::id>{}(std::this_thread::get_id()) % 100000; }

        /// @brief Who sent a request, kept from its submit (an AI thread) to its build (a path thread).
        struct Asker {
            std::string   name;
            std::uint32_t form  = 0;
            bool          shadow = false;   ///< a human NPC in the player's world: our navmesh is asked too
            bool          answered = false; ///< our router answered its detailed way
            /// @brief What its body may take and what each way costs it (QueryOf): every ask of ours for it goes by this.
            hky::nav::NavQuery query;
            /// @brief Where it stood, when that was on our own layer and the engine was asked from the game's floor in its place (OnBuild).
            std::optional<hky::nav::Vec3> stood;
            /// @brief Where it is going, when that is on our own layer and the engine was asked to the game's floor in its place (OnBuild).
            std::optional<hky::nav::Vec3> goal;
        };
        std::mutex                                     g_askersLock;
        std::unordered_map<const void*, Asker>         g_askers;
        /// @brief Requests never built (dropped by the engine) would stay; past this many the map starts again.
        constexpr std::size_t kAskers = 512;

        /// @brief Whether `actor` is a human NPC where the player is: the same worldspace outside, the same cell inside.
        bool Shadowed(RE::Actor* actor)
        {
            static RE::BGSKeyword* const npcKey = platform::game::DefaultObjectOf<RE::BGSKeyword>(platform::game::kKeywordNPC);
            auto* player = RE::PlayerCharacter::GetSingleton();
            if (!player || actor == player || !npcKey) return false;
            const RE::TESRace* race = actor->GetRace();
            if (!race || !race->HasKeyword(npcKey)) return false;
            const auto* world = player->GetWorldspace();
            if (world) return actor->GetWorldspace() == world;
            return player->GetParentCell() && actor->GetParentCell() == player->GetParentCell();
        }

        /// @brief The running totals of the shadow, written once a minute.
        struct Tally {
            std::mutex    lock;
            std::int64_t  since = 0;
            int           asked = 0, bothWhole = 0, oursOnly = 0, theirsOnly = 0, neither = 0, oursShorter = 0, oursLonger = 0, withLinks = 0;
            int           endsAgree = 0, endsDiffer = 0;   ///< both whole: our first and last corner on the engine's first and last node's navmesh and triangle
            int           allOnGame = 0, someOurs = 0;      ///< ours whole: every corner on the game's floor, or some on our layer
            double        oursMs = 0.0;
        };
        Tally g_tally;

        float Length(const std::vector<hky::nav::Vec3>& at)
        {
            float sum = 0.0f;
            for (std::size_t i = 1; i < at.size(); ++i) sum += std::hypot(at[i].x - at[i - 1].x, at[i].y - at[i - 1].y, at[i].z - at[i - 1].z);
            return sum;
        }

        /// @note The member is `unk2A8` on the MIT CommonLib and `navMeshInfoMap` upstream (the same field, renamed).
        template <class Data>
        RE::NavMeshInfoMap* NavMeshInfoMapOf(Data& data)
        {
            if constexpr (requires { data.navMeshInfoMap; })
                return data.navMeshInfoMap;
            else
                return data.unk2A8;
        }

        /// @brief The game's map of navmesh infos (its one NAVI form): TES holds it once pathing has used it; else the data handler's NAVI
        ///        form. Null before either is there.
        /// @note  Asked each time, not kept: TES makes it lazily, so an early ask may find none.
        RE::NavMeshInfoMap* InfoMap()
        {
            if (auto* tes = RE::TES::GetSingleton())
                if (RE::NavMeshInfoMap* map = NavMeshInfoMapOf(tes->GetRuntimeData2())) return map;
            auto* data = RE::TESDataHandler::GetSingleton();
            if (!data) return nullptr;
            auto& forms = data->GetFormArray<RE::NavMeshInfoMap>();
            return forms.empty() ? nullptr : forms[0];
        }

        std::atomic<int> g_answered{ 0 };

        /// @brief Our navmesh asked the same as the engine was, beside its answer.
        void Shadow(const Asker& who, const RE::BSPathingRequest& asked, const RE::BSPathingSolution& path, bool built, bool logIt)
        {
            const RE::NiPoint3& a = asked.start.location.location;
            const RE::NiPoint3& b = asked.goal.location.location;
            /// @note A "nearest point" request leaves its goal at FLT_MAX: there is no place to ask ours for.
            if (!std::isfinite(b.x) || std::fabs(b.x) > 1.0e7f || std::fabs(b.y) > 1.0e7f) return;
            const auto world = nodes::Known();
            const auto own   = cells::RouteWorld({ a.x, a.y, a.z }, { b.x, b.y, b.z }, world ? world->own : nullptr);
            if (!own) return;
            constexpr float kCell = 4096.0f;
            const auto      has   = [&](const RE::NiPoint3& p) { return own->HasCell(static_cast<int>(std::floor(p.x / kCell)), static_cast<int>(std::floor(p.y / kCell))); };
            if (!has(a) || !has(b)) return;

            std::vector<hky::nav::Vec3> theirs;
            for (std::uint32_t i = 0; i < path.currentPathingNodes.size(); ++i) {
                const auto& at = path.currentPathingNodes[i].location.location;
                theirs.push_back({ at.x, at.y, at.z });
            }
            const auto               t0   = std::chrono::steady_clock::now();
            /// @note Its own costs and rooms, so the comparison is of the ways ours would give it; every link kind, to see where links lead.
            hky::nav::NavQuery any = who.query;
            any.links              = hky::nav::kAllLinkKinds;
            const hky::nav::PathResult ours = own->FindPath({ a.x, a.y, a.z }, { b.x, b.y, b.z }, { 64.0f, 64.0f, 128.0f }, any);
            const double             ms   = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();

            const bool  theirsWhole = built && !path.bIncompletePath && !theirs.empty();
            const float lt = Length(theirs), lo = Length(ours.corners);
            int         leaps = 0, climbs = 0, drops = 0;
            for (const auto& v : ours.via) {
                if (!v) continue;
                if (v->kind == hky::nav::LinkKind::Leap) ++leaps;
                else if (v->kind == hky::nav::LinkKind::Climb) ++climbs;
                else ++drops;
            }
            {
                std::scoped_lock lock(g_tally.lock);
                ++g_tally.asked;
                g_tally.oursMs += ms;
                if (ours.complete && theirsWhole) {
                    ++g_tally.bothWhole;
                    if (lo < lt * 0.8f) ++g_tally.oursShorter;
                    else if (lo > lt * 1.25f) ++g_tally.oursLonger;
                } else if (ours.complete) ++g_tally.oursOnly;
                else if (theirsWhole) ++g_tally.theirsOnly;
                else ++g_tally.neither;
                if (leaps + climbs + drops) ++g_tally.withLinks;
                if (ours.complete) {
                    const bool onGame = std::all_of(ours.on.begin(), ours.on.end(), [](const auto& g) { return g.has_value(); });
                    ++(onGame ? g_tally.allOnGame : g_tally.someOurs);
                }
                if (ours.complete && theirsWhole && !ours.on.empty()) {
                    const auto same = [&](const std::optional<hky::nav::GameSpot>& g, const RE::BSPathingLocation& l) {
                        return g && l.navMeshInfo && g->navmesh == l.navMeshInfo->navMeshID && g->triangle == l.triangle;
                    };
                    const auto& nodes = path.currentPathingNodes;
                    ++(same(ours.on.front(), nodes[0].location) && same(ours.on.back(), nodes[nodes.size() - 1].location) ? g_tally.endsAgree : g_tally.endsDiffer);
                }
                const std::int64_t now = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
                if (!g_tally.since) g_tally.since = now;
                if (now - g_tally.since >= 60) {
                    LOG_INFO("paths: shadow, the last {} s: {} asked of ours ({:.2f} ms each); both whole {} (ours shorter by a fifth {}, longer by a quarter {}; "
                             "ends on the engine's own navmesh and triangle {}, not {}), ours only {}, the engine's only {}, neither {}; ours through links {}; "
                             "ours whole on the game's floor all the way {}, partly on our layer {}",
                             now - g_tally.since, g_tally.asked, g_tally.asked ? g_tally.oursMs / g_tally.asked : 0.0, g_tally.bothWhole, g_tally.oursShorter,
                             g_tally.oursLonger, g_tally.endsAgree, g_tally.endsDiffer, g_tally.oursOnly, g_tally.theirsOnly, g_tally.neither, g_tally.withLinks,
                             g_tally.allOnGame, g_tally.someOurs);
                    const std::int64_t keep = now;
                    g_tally.asked = g_tally.bothWhole = g_tally.oursOnly = g_tally.theirsOnly = g_tally.neither = g_tally.oursShorter = g_tally.oursLonger = g_tally.withLinks = 0;
                    g_tally.endsAgree = g_tally.endsDiffer = g_tally.allOnGame = g_tally.someOurs = 0;
                    g_tally.oursMs = 0.0;
                    g_tally.since  = keep;
                }
            }
            if (logIt) {
                /// @note Ours as the nodes it would be: where, and the game's navmesh and triangle under it (none on our layer), and a link out of it.
                std::string would;
                for (std::size_t i = 0; i < ours.corners.size() && i < 16; ++i) {
                    const auto& c = ours.corners[i];
                    would += std::format("\n    {}: ({:.0f}, {:.0f}, {:.0f})", i, c.x, c.y, c.z);
                    if (i < ours.on.size() && ours.on[i]) would += std::format(" navmesh {:08X} tri {}", ours.on[i]->navmesh, ours.on[i]->triangle);
                    else would += " our layer";
                    if (i < ours.via.size() && ours.via[i]) would += std::format(" then a {}", hky::nav::Name(ours.via[i]->kind));
                }
                LOG_INFO("paths: shadow for {} ({:08X}): the engine's {} {:.0f} over {} node(s); ours {} {:.0f} over {} corner(s), {} leap(s), {} climb(s), {} drop(s), {:.2f} ms{}",
                         who.name, who.form, theirsWhole ? "whole" : "not whole", lt, theirs.size(), ours.complete ? "whole" : "not whole", lo, ours.corners.size(),
                         leaps, climbs, drops, ms, would);
            }
        }

        /// @brief Who asked for `request`, the build still on (OnBuild lets go of them after).
        std::optional<Asker> AskerOf(const void* request)
        {
            std::scoped_lock lock(g_askersLock);
            const auto       it = g_askers.find(request);
            return it == g_askers.end() ? std::nullopt : std::optional<Asker>(it->second);
        }

        void MarkAnswered(const void* request)
        {
            std::scoped_lock lock(g_askersLock);
            if (const auto it = g_askers.find(request); it != g_askers.end()) it->second.answered = true;
        }

        using Detailed = platform::hooks::Override<&game::PathBuilder_DetailedBetween>;

        /// @brief Why a detailed stretch went to the engine's own builder, counted and told once a minute: where 8c-2 stops answering.
        struct Passes {
            std::mutex   lock;
            std::int64_t since = 0;
            int          asked = 0, answered = 0, notOurs = 0, going = 0, notWhole = 0, offTiles = 0, noMap = 0, oursNotWhole = 0, offFloor = 0, noInfo = 0, failedLink = 0;
            void         Count(int Passes::*why)
            {
                std::scoped_lock l(lock);
                ++asked;
                if (why) ++(this->*why);
                const std::int64_t now = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
                if (!since) since = now;
                if (now - since < 60) return;
                LOG_INFO("paths: detailed stretches, the last {} s: {} asked, {} answered by ours; to the engine's: {} not a human NPC of hers, {} on a way of ours already, "
                         "{} not the one whole stretch (start to goal, empty, no door), {} off our tiles, {} no navmesh info map, {} ours not whole walking, {} ours on our layer "
                         "with no navmesh near, {} a navmesh with no info, {} through a link it failed lately",
                         now - since, asked, answered, notOurs, going, notWhole, offTiles, noMap, oursNotWhole, offFloor, noInfo, failedLink);
                asked = answered = notOurs = going = notWhole = offTiles = noMap = oursNotWhole = offFloor = noInfo = failedLink = 0;
                since = now;
            }
        };
        Passes g_passes;

        bool OnDetailed(Detailed::Next next, RE::BSPathBuilder* builder, std::uint32_t from, std::uint32_t to)
        {
            RE::BSPathingSolution*      path  = builder ? builder->solution.get() : nullptr;
            const RE::BSPathingRequest* asked = builder ? builder->request.get() : nullptr;
            if (!g_answer || !path || !asked) return next(builder, from, to);
            const std::optional<Asker> who = AskerOf(asked);
            if (!who || !who->shadow) return g_passes.Count(&Passes::notOurs), next(builder, from, to);
            /// @note On a way of ours (on a link, or the walk to its next one), its package's own asks go to the engine and its way stays (nav-ai
            ///       plan N4b): answering them cost some 3 ms each outside, and threw the way's links away.
            if (travel::Going(RE::TESForm::LookupByID<RE::Actor>(who->form))) return g_passes.Count(&Passes::going), next(builder, from, to);
            /// @note A new way: the last one's links go, whoever builds this one.
            travel::LinkWay(who->form, {});
            auto& virt = path->virtualPathingNodes;
            /// @note The stretch ours takes whole: from the request's start to its goal, onto a path still empty, and no door at its end
            ///       (the engine gives the last node that action; its own builder does doors as ever).
            if (!path->currentPathingNodes.empty() || from != 0 || to + 1 != virt.size() || virt[to].actionAtNode.get())
                return g_passes.Count(&Passes::notWhole), next(builder, from, to);
            /// @note From where it stands and to where it goes, when the engine was asked from or to the game's floor in their place: our
            ///       way leads from the one to the other.
            const RE::NiPoint3 a     = who->stood ? RE::NiPoint3{ who->stood->x, who->stood->y, who->stood->z } : virt[from].location.location;
            const RE::NiPoint3 b     = who->goal ? RE::NiPoint3{ who->goal->x, who->goal->y, who->goal->z } : virt[to].location.location;
            const auto          world = nodes::Known();
            /// @note Our cells' navmesh where both ends are in cells built (master plan round 3), else the height field's, until D1c.
            const auto          own   = cells::RouteWorld({ a.x, a.y, a.z }, { b.x, b.y, b.z }, world ? world->own : nullptr);
            RE::NavMeshInfoMap* map   = InfoMap();
            if (!own) return g_passes.Count(&Passes::offTiles), next(builder, from, to);
            if (!map) return g_passes.Count(&Passes::noMap), next(builder, from, to);
            constexpr float kCell = 4096.0f;
            const auto      has   = [&](const RE::NiPoint3& p) { return own->HasCell(static_cast<int>(std::floor(p.x / kCell)), static_cast<int>(std::floor(p.y / kCell))); };
            if (!has(a) || !has(b)) return g_passes.Count(&Passes::offTiles), next(builder, from, to);
            /// @note Its body's own ask (QueryOf): the links its graph listens for and no others (8c-3, stage c), its costs, its rooms.
            const hky::nav::PathResult ours = own->FindPath({ a.x, a.y, a.z }, { b.x, b.y, b.z }, { 64.0f, 64.0f, 128.0f }, who->query);
            if (!ours.complete || ours.corners.size() < 2 || ours.on.size() != ours.corners.size())
                return g_passes.Count(&Passes::oursNotWhole), next(builder, from, to);
            for (const auto& v : ours.via)
                if (v && travel::LinkFailed(who->form, v->id)) return g_passes.Count(&Passes::failedLink), next(builder, from, to);
            /// @note A corner on the game's floor is named by its navmesh and triangle. One on our own layer (a roof, ground the game never
            ///       meshed) has no triangle of the game's: it goes as the engine's own start nodes off the mesh do, triangle none, with the
            ///       navmesh of the nearest corner that has one (before it, else after it, else the request's start).
            std::vector<RE::BSNavmeshInfo*> infos(ours.corners.size(), nullptr);
            for (std::size_t i = 0; i < ours.on.size(); ++i) {
                if (!ours.on[i]) continue;
                infos[i] = static_cast<RE::BSNavmeshInfoMap*>(map)->GetNavmeshInfo(ours.on[i]->navmesh);
                if (!infos[i]) return g_passes.Count(&Passes::noInfo), next(builder, from, to);
            }
            int onLayer = 0;
            for (std::size_t i = 0; i < infos.size(); ++i) {
                if (infos[i]) continue;
                ++onLayer;
                for (std::size_t k = i; k-- > 0 && !infos[i];) infos[i] = ours.on[k] ? infos[k] : nullptr;
                for (std::size_t k = i + 1; k < infos.size() && !infos[i]; ++k) infos[i] = ours.on[k] ? infos[k] : nullptr;
                if (!infos[i]) infos[i] = virt[from].location.navMeshInfo;
                if (!infos[i]) return g_passes.Count(&Passes::offFloor), next(builder, from, to);
            }
            const RE::NiPoint3 zero{};
            for (std::size_t i = 0; i < ours.corners.size(); ++i) {
                /// @note From the engine's own location at the start, so every field is the engine's; then where, and on what.
                RE::BSPathingLocation at = virt[from].location;
                at.location         = { ours.corners[i].x, ours.corners[i].y, ours.corners[i].z };
                at.navMeshInfo      = infos[i];
                at.navMeshInfoArray = nullptr;
                at.pathingCell      = infos[i]->pathingCell;
                at.triangle         = ours.on[i] ? ours.on[i]->triangle : static_cast<std::uint16_t>(0xFFFF);
                at.flags            = 1;
                at.clientData       = 0;
                if (game::PathingSolution_AppendNode(path, &at, &zero) == 0xFFFFFFFFu) {
                    /// @note Could not grow: what was put on goes again, and the engine builds the stretch itself.
                    while (!path->currentPathingNodes.empty()) path->currentPathingNodes.pop_back();
                    return next(builder, from, to);
                }
            }
            path->bIncompletePath = false;
            MarkAnswered(asked);
            /// @note Its links, for CharTravel to take when the actor comes to each (an empty list clears the last way's).
            std::vector<travel::LinkLeg> legs;
            for (std::size_t i = 0; i + 1 < ours.corners.size(); ++i)
                if (i < ours.via.size() && ours.via[i]) legs.push_back({ ours.corners[i], ours.corners[i + 1], ours.via[i]->kind, ours.via[i]->id, ours.via[i]->chain, {} });
            const std::size_t links = legs.size();
            /// @note And its narrow tops (lc::BeamsOf), each a leg of its own, in their places among the links by how far along the way they begin.
            if (const auto world = nodes::Known()) {
                for (const hky::locomotion::TravelPart& part : hky::locomotion::BeamsOf(hky::locomotion::PartsOfPath(ours, {}).parts, world->field))
                    if (part.kind == hky::locomotion::TravelPart::Kind::Beam && part.line.size() >= 2)
                        legs.push_back({ part.line.front(), part.line.back(), hky::nav::LinkKind::Leap, 0, false, part.line });
                const auto along = [&](const hky::nav::Vec3& at) {
                    float sum = 0.0f, best = 1.0e30f, there = 0.0f;
                    for (std::size_t i = 0; i + 1 < ours.corners.size(); ++i) {
                        const auto& a = ours.corners[i];
                        const auto& b = ours.corners[i + 1];
                        const float dx = b.x - a.x, dy = b.y - a.y, len = std::hypot(dx, dy);
                        const float u = len > 1.0e-3f ? std::clamp(((at.x - a.x) * dx + (at.y - a.y) * dy) / (len * len), 0.0f, 1.0f) : 0.0f;
                        const float off = std::hypot(a.x + dx * u - at.x, a.y + dy * u - at.y) + 0.25f * std::fabs(a.z + (b.z - a.z) * u - at.z);
                        if (off < best) best = off, there = sum + u * len;
                        sum += len;
                    }
                    return there;
                };
                std::stable_sort(legs.begin(), legs.end(), [&](const travel::LinkLeg& x, const travel::LinkLeg& y) { return along(x.from) < along(y.from); });
            }
            travel::LinkWay(who->form, std::move(legs));
            g_passes.Count(&Passes::answered);
            const int n = ++g_answered;
            if (n <= 200 || n % 100 == 0)
                LOG_INFO("paths: answered #{} for {} ({:08X}): our way, {} corner(s), {} of them on our own layer, {} link(s), {:.0f} long, {:.0f}% on the road (off road {:.1f}, "
                         "a leap {:.1f}{})",
                         n, who->name, who->form, ours.corners.size(), onLayer, links, Length(ours.corners), ours.length > 0.0f ? 100.0f * ours.onRoad / ours.length : 0.0f,
                         who->query.offRoad, who->query.linkCost[0], who->query.crouches ? "" : ", upright");
            return true;
        }
        [[maybe_unused]] const bool s_detailed = Detailed::Subscribe(&OnDetailed, platform::hooks::Priority::Normal, "CharPathLog");

        using Submit = platform::hooks::Override<&game::Actor_SubmitPathingRequest>;
        using Build  = platform::hooks::Override<&game::BSPathBuilder_Build>;

        /// @brief The link kinds `actor`'s graph listens for on "Traversal" (8c-3, stage c): the router gives it those, and only those.
        hky::nav::LinkKinds KindsOf(RE::Actor* actor)
        {
            namespace seq             = CB::feature::sequence;
            hky::nav::LinkKinds kinds = 0;
            if (seq::Listening(actor, "Traversal", "Leap")) kinds |= hky::nav::KindBit(hky::nav::LinkKind::Leap);
            if (seq::Listening(actor, "Traversal", "Climb")) kinds |= hky::nav::KindBit(hky::nav::LinkKind::Climb);
            if (seq::Listening(actor, "Traversal", "Drop")) kinds |= hky::nav::KindBit(hky::nav::LinkKind::Drop);
            return kinds;
        }

        /// @brief What off-road ground costs an NPC against the game's roads (the triangles its navmesh marks preferred), with the debug
        ///        list's experiment `npcs.roads`: a field is crossed when it saves a third of the way, not for less.
        constexpr float kOffRoad = 1.5f;
        /// @brief What a link costs one who is not the player's follower, against a follower's (the user's, 2026-12-21): a follower keeping
        ///        up with her takes leaps and climbs as she does; a townsperson on an errand keeps to the ground unless a link saves a lot.
        constexpr float kErrandLinks = 2.0f;

        /// @brief What `actor`'s body may take and what each way costs it (nav-ai plan N1c): the link kinds its graph listens for, the game's
        ///        roads preferred, none of our crouched or low room, and links dearer for all but the player's followers (kErrandLinks).
        /// @note  Rooms: an NPC on a way walks upright (it crouches only to sneak), so a way under a slab or a table is one it would stick in.
        ///        Only our own layer's tight room is left out: the game's floor, meshed for walkers, stays whole (NavQuery).
        hky::nav::NavQuery QueryOf(RE::Actor* actor)
        {
            static const bool  roads = core::debug::On("npcs.roads");
            hky::nav::NavQuery q;
            q.links    = KindsOf(actor);
            q.crouches = false;
            q.crawls   = false;
            if (roads) q.offRoad = kOffRoad;
            if (!actor->IsPlayerTeammate())
                for (float& c : q.linkCost) c *= kErrandLinks;
            return q;
        }

        void OnSubmit(Submit::Next next, RE::Actor* actor, void* request, void* a3, void* a4)
        {
            /// @note Kept whatever is logged: the built path goes to its NPC's pursuit (travel::Built).
            if (actor && request) {
                if (const auto* asked = *static_cast<RE::BSPathingRequest* const*>(request)) {
                    Asker who{ actor->GetName(), actor->GetFormID(), Shadowed(actor) };
                    if (who.shadow) who.query = QueryOf(actor);
                    std::scoped_lock lock(g_askersLock);
                    if (g_askers.size() >= kAskers) g_askers.clear();
                    g_askers[asked] = std::move(who);
                }
            }
            int skipped = 0;
            if (g_on && actor && request && g_requests.Take(skipped)) {
                const auto* asked = *static_cast<RE::BSPathingRequest* const*>(request);
                if (asked) {
                    LOG_INFO("paths: {} ({:08X}) asks {} {:X} on thread {}: from {} to {} within {:.0f}{}", actor->GetName(), actor->GetFormID(),
                             ClassName(asked), reinterpret_cast<std::uintptr_t>(asked), ThreadNumber(), Where(asked->start.location),
                             Where(asked->goal.location), asked->goal.goalRadius, skipped ? std::format(" ({} held back)", skipped) : std::string());
                }
            }
            next(actor, request, a3, a4);
        }

        /// @brief The goal radius a request keeps when its goal is not on the asker's floor: as near as Detour puts a way's ends on the mesh.
        /// @note  The engine's builder reads the radius flat, with a window up and down (PathBuilder_DetailedBetween, 1.6.1170): a goal off
        ///        its navmesh is moved to its floor within the radius and 64 below to 180 above (0x1411eb000, 0x1411ebbc0), and a way that
        ///        ends within the radius, 180 up or down, is "completed" (0x1411edbe0). With a follower's 384, the floor under a roof counts
        ///        as the player on it.
        constexpr float kOnFloorRadius = hky::nav::kOnFloorRadius;

        /// @brief Puts a request's ends where the engine can plan, and its goal radius to what arriving means, from our way (before
        ///        BSPathBuilder::Build, for a human NPC of hers).
        /// @note  The start: the engine plans from its own floor only: from a start on our layer (a railing, a roof, a top a link went up
        ///        to) its long range finds nothing, the build fails, and the detailed stage, where ours answers, is never reached. So it is
        ///        asked from the first corner of our way that is on its floor, and ours answers from where the actor stands (OnDetailed).
        ///        Lydia on a railing 54 up, 2026-12-19: every build failed with no virtual node for a minute, while ours had a walk off.
        /// @note  The goal: arriving counts on the goal's own floor only. Where our way to it takes a link, or ends on our layer, the goal
        ///        radius goes down to kOnFloorRadius, so the engine's own builder (where ours does not answer) cannot call the floor beside
        ///        or under it the goal. A goal on our layer is, as the start, given the engine as the last corner of our way on its floor
        ///        ("Goal Location is not on the navmesh" fails the build before the detailed stage), and ours answers to the goal itself.
        ///        Where ours has no way, nothing changes: the engine takes her as near as it can, and that is the best there is.
        /// @return the goal's location as it was, when it was moved: OnBuild puts it back once the path is built, for the Follow
        ///         procedure compares its request's goal with where the target is to decide whether to ask again (0x140468f10).
        std::optional<RE::BSPathingLocation> OnFloors(RE::BSPathBuilder* builder)
        {
            RE::BSPathingRequest* asked = builder->request.get();
            if (!g_answer || !asked) return std::nullopt;
            hky::nav::NavQuery query;
            std::string        name;
            {
                std::scoped_lock lock(g_askersLock);
                const auto       it = g_askers.find(asked);
                if (it == g_askers.end() || !it->second.shadow) return std::nullopt;
                query = it->second.query, name = it->second.name;
            }
            const RE::NiPoint3 a = asked->start.location.location, b = asked->goal.location.location;
            if (!std::isfinite(b.x) || std::fabs(b.x) > 1.0e7f || std::fabs(b.y) > 1.0e7f) return std::nullopt;
            const auto          world = nodes::Known();
            const auto          own   = cells::RouteWorld({ a.x, a.y, a.z }, { b.x, b.y, b.z }, world ? world->own : nullptr);
            RE::NavMeshInfoMap* map   = InfoMap();
            if (!own || !map) return std::nullopt;
            constexpr float kCell = 4096.0f;
            if (!own->HasCell(static_cast<int>(std::floor(a.x / kCell)), static_cast<int>(std::floor(a.y / kCell)))) return std::nullopt;
            const hky::nav::PathResult ours = own->FindPath({ a.x, a.y, a.z }, { b.x, b.y, b.z }, { 64.0f, 64.0f, 128.0f }, query);
            /// @note Only a whole way: ours then writes the path from where it stands. A part way would have the engine plan from a floor
            ///       ours cannot lead to (Lydia 2026-12-19: asked from 1000 below and 750 away, the end of a way that went nowhere).
            /// @note The decision is HKY's (nav::PlanRequest), so the follower sim offline makes the same one; here it is applied.
            const hky::nav::RequestPlan plan = hky::nav::PlanRequest(ours);
            if (!plan.usable) return std::nullopt;
            auto* infos = static_cast<RE::BSNavmeshInfoMap*>(map);
            const auto put = [&](RE::BSPathingLocation& at, std::size_t k, RE::BSNavmeshInfo* info) {
                at.location         = { ours.corners[k].x, ours.corners[k].y, ours.corners[k].z };
                at.navMeshInfo      = info;
                at.navMeshInfoArray = nullptr;
                at.pathingCell      = info->pathingCell;
                at.triangle         = ours.on[k]->triangle;
                at.flags            = 1;
            };

            std::size_t first = 0;
            if (plan.startCorner) {
                first = *plan.startCorner;
                RE::BSNavmeshInfo* info = infos->GetNavmeshInfo(ours.on[first]->navmesh);
                if (!info) return std::nullopt;
                {
                    std::scoped_lock lock(g_askersLock);
                    const auto       it = g_askers.find(asked);
                    if (it == g_askers.end()) return std::nullopt;
                    it->second.stood = hky::nav::Vec3{ a.x, a.y, a.z };
                }
                put(asked->start.location, first, info);
                int skipped = 0;
                if (g_on && g_floors.Take(skipped))
                    LOG_INFO("paths: {} stands off the game's floor at ({:.0f}, {:.0f}, {:.0f}): the engine is asked from ({:.0f}, {:.0f}, {:.0f}) navmesh {:08X} tri {}, "
                             "corner {} of our way{}",
                             name, a.x, a.y, a.z, ours.corners[first].x, ours.corners[first].y, ours.corners[first].z, ours.on[first]->navmesh,
                             ours.on[first]->triangle, first, skipped ? std::format(" ({} held back)", skipped) : std::string());
            }

            const auto links   = static_cast<std::size_t>(plan.links);
            const bool onLayer = plan.goalOnLayer;
            if (!plan.shrinkRadius) return std::nullopt;
            const float radius = asked->goal.goalRadius;
            if (radius > kOnFloorRadius) asked->goal.goalRadius = kOnFloorRadius;
            std::optional<RE::BSPathingLocation> was;
            std::size_t                          last = 0;
            if (onLayer && plan.goalCorner) {
                last = *plan.goalCorner;
                RE::BSNavmeshInfo* info = infos->GetNavmeshInfo(ours.on[last]->navmesh);
                bool               kept = false;
                if (info) {
                    std::scoped_lock lock(g_askersLock);
                    if (const auto it = g_askers.find(asked); it != g_askers.end()) it->second.goal = hky::nav::Vec3{ b.x, b.y, b.z }, kept = true;
                }
                if (kept) {
                    was = asked->goal.location;
                    put(asked->goal.location, last, info);
                }
            }
            int skipped = 0;
            if (g_on && g_floors.Take(skipped))
                LOG_INFO("paths: {}'s goal ({:.0f}, {:.0f}, {:.0f}) is {}: goal radius {:.0f} -> {:.0f}{}{}", name, b.x, b.y, b.z,
                         onLayer ? std::format("on our layer, {} link(s) on our way there", links) : std::format("across {} link(s) of our way", links),
                         radius, asked->goal.goalRadius,
                         was ? std::format("; the engine is asked to ({:.0f}, {:.0f}, {:.0f}) navmesh {:08X} tri {}, corner {} of our way", ours.corners[last].x,
                                           ours.corners[last].y, ours.corners[last].z, ours.on[last]->navmesh, ours.on[last]->triangle, last)
                             : onLayer ? std::string("; no corner of our way on the game's floor to ask the engine to") : std::string(),
                         skipped ? std::format(" ({} held back)", skipped) : std::string());
            return was;
        }

        bool OnBuild(Build::Next next, RE::BSPathBuilder* builder)
        {
            const std::optional<RE::BSPathingLocation> goal = builder ? OnFloors(builder) : std::nullopt;
            const bool                                 built = next(builder);
            if (goal && builder->request) builder->request->goal.location = *goal;
            if (!builder) return built;
            const RE::BSPathingRequest*  asked = builder->request.get();
            const RE::BSPathingSolution* path  = builder->solution.get();
            Asker                        who;
            {
                std::scoped_lock lock(g_askersLock);
                if (const auto it = g_askers.find(asked); it != g_askers.end()) who = std::move(it->second), g_askers.erase(it);
            }
            /// @note What it is to follow, for its pursuit of it (traversal-hfw.md P1.7).
            if (built && path && who.form != 0 && path->currentPathingNodes.size() >= 2) {
                std::vector<hky::physics::Vec3> nodes;
                nodes.reserve(path->currentPathingNodes.size());
                for (std::uint32_t i = 0; i < path->currentPathingNodes.size(); ++i) {
                    const RE::NiPoint3& at = path->currentPathingNodes[i].location.location;
                    nodes.push_back({ at.x, at.y, at.z });
                }
                travel::Built(who.form, std::move(nodes));
            }
            if (!g_on && !g_answer) return built;
            int        skipped = 0;
            const bool logIt   = g_on && g_paths.Take(skipped);
            /// @note Where ours answered, the path is ours: nothing to set beside it.
            if (who.shadow && !who.answered && asked && path) Shadow(who, *asked, *path, built, logIt);
            if (!logIt) return built;
            if (!path) {
                LOG_INFO("paths: {} {:X} built on thread {}: {} and no solution", ClassName(asked), reinterpret_cast<std::uintptr_t>(asked), ThreadNumber(),
                         built ? "done" : "failed");
                return built;
            }
            const std::uint32_t count = path->currentPathingNodes.size();
            std::string         nodes;
            for (std::uint32_t i = 0; i < count && i < kNodes; ++i) {
                const RE::BSPathingNode& node = path->currentPathingNodes[i];
                nodes += std::format("\n    {}: {} tangent ({:.2f}, {:.2f}, {:.2f})", i, Where(node.location), node.tangent.x, node.tangent.y, node.tangent.z);
                if (const RE::MovementMessage* action = node.actionAtNode.get()) {
                    nodes += " action " + ClassName(action);
                    /// @note MovementMessageJump keeps its height as a float at +0x18 (its constructor, 0x1411fe850).
                    if (ClassName(action) == "MovementMessageJump")
                        nodes += std::format(" height {:.0f}", *reinterpret_cast<const float*>(reinterpret_cast<const std::uint8_t*>(action) + 0x18));
                }
            }
            if (count > kNodes) nodes += std::format("\n    ... {} more", count - kNodes);
            LOG_INFO("paths: {} {:X} built on thread {}: {}{}, {} node(s), virtual {} ({} to {}){}{}", ClassName(asked), reinterpret_cast<std::uintptr_t>(asked),
                     ThreadNumber(), built ? "done" : "failed", path->bIncompletePath ? ", incomplete" : "", count, path->virtualPathingNodes.size(),
                     path->firstLoadedVirtualNodeIndex, path->lastLoadedVirtualNodeIndex, skipped ? std::format(" ({} held back)", skipped) : std::string(), nodes);
            return built;
        }

        using FollowDistance = game::FollowDistanceToTargetCall;

        /// @brief What our way said of a follower and its target, kept a short while: the Follow procedure asks every update.
        struct FloorCheck {
            std::int64_t  ms = 0;
            RE::NiPoint3  at, to;
            float         way   = 0.0f;   ///< our way's length while the target is off her floor; 0 when it is on it, or ours has no say
            int           links = 0;
            bool          layer = false;  ///< the target stands on our layer
        };
        std::mutex                                       g_checksLock;
        std::unordered_map<RE::FormID, FloorCheck>       g_checks;
        /// @brief How long a check holds, and how far either end may move before it is made again.
        constexpr std::int64_t kCheckMs   = 500;
        constexpr float        kCheckMove = 32.0f;

        /// @brief Our way from `actor` to `target` when the target is not on her floor (a link on the way, or the target on our layer),
        ///        whole and with no link she failed: its length, else 0.
        FloorCheck OffFloor(RE::Actor* actor, const RE::NiPoint3& at, const RE::NiPoint3& to)
        {
            FloorCheck check{ std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count(), at, to };
            const auto world = nodes::Known();
            const auto own   = cells::RouteWorld({ at.x, at.y, at.z }, { to.x, to.y, to.z }, world ? world->own : nullptr);
            if (!own) return check;
            constexpr float kCell = 4096.0f;
            const auto      has   = [&](const RE::NiPoint3& p) { return own->HasCell(static_cast<int>(std::floor(p.x / kCell)), static_cast<int>(std::floor(p.y / kCell))); };
            if (!has(at) || !has(to)) return check;
            const hky::nav::PathResult  ours = own->FindPath({ at.x, at.y, at.z }, { to.x, to.y, to.z }, { 64.0f, 64.0f, 128.0f }, QueryOf(actor));
            const hky::nav::RequestPlan plan = hky::nav::PlanRequest(ours);
            /// @note Off her floor: our whole way takes a link, or ends on our layer from a start on the game's floor. Both on our layer
            ///       with no link between (beside him on the roof) is her floor.
            const bool startOnLayer = !ours.on.empty() && !ours.on.front();
            if (!plan.usable || !(plan.links > 0 || (plan.goalOnLayer && !startOnLayer))) return check;
            for (const auto& v : ours.via)
                if (v && travel::LinkFailed(actor->GetFormID(), v->id)) return check;
            check.way   = Length(ours.corners);
            check.links = plan.links;
            check.layer = plan.goalOnLayer;
            return check;
        }

        /// @brief The follower's distance to its target, as the Follow procedure takes it: along our way when the target is off her floor.
        /// @note  The procedure measures in 3D (0x140468f10, 1.6.1170): standing within its max distance of a player on a roof, she
        ///        never asks for a way up, and the floor under him is as near as the request's goal radius lets the builder take her.
        ///        Where the target is off her floor and ours has a whole way to it she can take, that way's length is the distance: past
        ///        the max she asks (and OnFloors keeps the request's arrival on his floor), and walking, she is not stopped below him.
        ///        The larger of the two is kept, as the procedure itself does with the length left on her path. Anywhere else, vanilla's.
        float OnFollowDistance(FollowDistance::Next next, RE::TESObjectREFR* follower, RE::TESObjectREFR* target, bool a3, bool a4)
        {
            const float d2 = next(follower, target, a3, a4);
            if (!g_answer || !follower || !target || !(d2 < 3.0e38f)) return d2;
            RE::Actor* actor = follower->As<RE::Actor>();
            if (!actor || !Shadowed(actor)) return d2;
            const RE::NiPoint3 at = follower->GetPosition(), to = target->GetPosition();
            const std::int64_t now = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
            const RE::FormID   form = actor->GetFormID();
            std::optional<FloorCheck> was;
            {
                std::scoped_lock lock(g_checksLock);
                if (const auto it = g_checks.find(form); it != g_checks.end()) {
                    const FloorCheck& c = it->second;
                    if (now - c.ms < kCheckMs && c.at.GetDistance(at) < kCheckMove && c.to.GetDistance(to) < kCheckMove) return c.way > 0.0f ? std::max(d2, c.way * c.way) : d2;
                    was = c;
                }
            }
            const FloorCheck check = OffFloor(actor, at, to);
            {
                std::scoped_lock lock(g_checksLock);
                if (g_checks.size() >= kAskers) g_checks.clear();
                g_checks[form] = check;
            }
            /// @note Logged when it turns: off her floor (with how far), or back on it.
            const bool off = check.way > 0.0f, wasOff = was && was->way > 0.0f;
            int        skipped = 0;
            if (g_on && off != wasOff && g_floors.Take(skipped)) {
                if (off)
                    LOG_INFO("paths: {}'s follow target {:08X} is off her floor ({}, {} link(s) on our way): distance {:.0f} -> our way {:.0f}{}", actor->GetName(),
                             target->GetFormID(), check.layer ? "on our layer" : "across our links", check.links, std::sqrt(d2), check.way,
                             skipped ? std::format(" ({} held back)", skipped) : std::string());
                else
                    LOG_INFO("paths: {}'s follow target {:08X} is on her floor again: distance {:.0f}{}", actor->GetName(), target->GetFormID(), std::sqrt(d2),
                             skipped ? std::format(" ({} held back)", skipped) : std::string());
            }
            return off ? std::max(d2, check.way * check.way) : d2;
        }

        [[maybe_unused]] const bool s_follow = FollowDistance::Subscribe(&OnFollowDistance, platform::hooks::Priority::Normal, "CharPathLog");
        [[maybe_unused]] const bool s_submit = Submit::Subscribe(&OnSubmit, platform::hooks::Priority::Normal, "CharPathLog");
        [[maybe_unused]] const bool s_build  = Build::Subscribe(&OnBuild, platform::hooks::Priority::Normal, "CharPathLog");

    }  // namespace

}  // namespace CB::feature::controller::pathlog
