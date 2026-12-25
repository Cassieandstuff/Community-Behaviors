#include "PCH.h"

#include "CharGraph.h"

#include "CharDebugHud.h"
#include "CharFeet.h"
#include "CharGround.h"
#include "CharHang.h"
#include "CharMoves.h"
#include "CharJumpTakeoff.h"
#include "CharMotionMatching.h"
#include "CharPoseQuery.h"
#include <platform/profile/Hitch.h>
#include <hky/codec/format/AnimationYamlLoader.h>
#include <hky/locomotion/ChooserInputs.h>
#include <hky/locomotion/PosePicker.h>
#include "CharMovementModel.h"
#include "CharPoseSearch.h"
#include "CharSkeletonWatch.h"
#include "features/Advanced Input/History.h"
#include "features/Limb Hold/LimbHoldDriver.h"
#include "features/Root Offset/RootOffsetDriver.h"
#include "features/Talking/Talking.h"
#include <hky/locomotion/StepSounds.h>
#include <platform/relay/BehaviorVariables.h>

#include <core/debug/Settings.h>
#include <core/resolve/LoadOrderReader.h>
#include <platform/relay/Relay.h>
#include <hky/compile/MotionMatchingCache.h>
#include <hky/decompile/BehaviorDecompile.h>
#include <hky/locomotion/PoseSearch.h>
#include <core/discover/ServeKey.h>
#include <core/resolve/CacheKey.h>
#include <hky/disk/Disk.h>
#include <platform/game/Character.h>
#include <platform/game/Movement.h>
#include <platform/hooks/Override.h>
#include <platform/physics/GameGraph.h>
#include <platform/profile/Profile.h>

#include <Common/Base/hkBase.h>
#include <Behavior/Behavior/BehaviorGraph/hkbBehaviorGraph.h>
#include <Behavior/Behavior/BehaviorGraph/hkbBehaviorGraphData.h>
#include <Behavior/Behavior/BehaviorGraph/hkbBehaviorGraphStringData.h>
#include <Behavior/Behavior/Character/hkbCharacter.h>
#include <Behavior/Behavior/Context/hkbContext.h>
#include <Behavior/Behavior/Event/hkbEventQueue.h>
#include <Behavior/Behavior/Generator/Clip/hkbClipGenerator.h>
#include <Behavior/Behavior/Utils/hkbSymbolIdMap.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstddef>
#include <cstring>
#include <deque>
#include <format>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <optional>
#include <string>
#include <string_view>
#include <limits>
#include <thread>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

/// @file
/// @brief Motion matching: CBPoseSearchGenerator's search, and the character's side of it.
/// @note  The node searches. In its update it reads this frame's inputs and query from its graph's variables, runs the
///        chooser and the character's Matcher over the database its own loaded data states, and writes what plays next to
///        the variables its graph binds, which the engine copies into it and its children. So the node is the whole of
///        it, and a character needs only to have those variables set.
/// @note  The character's side is the frame hook and the predictor, which set them. Only the player has one so far.
/// @note  The search runs on the job updating the character's graph, holding its animation graph manager's lock.
/// @note  THE ADD-ON CONTRACT (Motion Matching.hky, shipped apart from CB): any behavior a mod adds whose root is a
///        CBPoseSearchGenerator over clip generators (MM_Clip = the child index; a clip listed in several databases is
///        one child per database), each child a row naming its database and carrying its flags and searched range,
///        `channels` and `profiles` (the search space and its weights), `databases` with Unreal's cost biases (condition
///        expressions), and a `chooser` whose rows each hold a condition; the search rules bound to MM_* variables and
///        the pick output-bound to MM_Clip / MM_Time; `kEnableVar`, declared in 0_master and mt_behavior, switches
///        mt_behavior's LocomotionDefault to that graph; and the inputs declared on it (compile/MotionMatchingBundle.h). Its database is built in the startup
///        warm-up (BuildAll), so the game never runs the node before it exists. Without one, nothing is
///        served, nothing is built, and the controller runs exactly as before.

namespace CB::feature {

    namespace {

        namespace hooks = platform::hooks;
        namespace ch    = CB::feature::controller;
        namespace relay = CB::platform::relay;
        namespace mv    = CB::feature::controller::move;
        namespace game  = CB::platform::game;
        namespace ea    = hky::anim;
        namespace ps    = hky::locomotion;
        using Frame     = hooks::Override<&game::MovementControllerNPC_ComputeFrameMovement>;
        using Choose    = hooks::Override<&game::MovementControllerNPC_SelectIdle>;
        using Clock     = std::chrono::steady_clock;
        using ps::Biases;
        using ps::Clip;
        using ps::Database;
        using ps::Expression;
        using ps::PoseDatabase;
        using ps::FrameOf;
        using ps::IsActive;

        constexpr std::string_view kProjectDir = "meshes/actors/character/";   ///< a clip's animationName is below this
        constexpr const char*      kEnableVar  = "MM_Enable";

        /// @brief When `node`'s playing pick may be replaced: its rule fields (bound to MM_SearchInterval, MM_MinDwell,
        ///        MM_ForcedDwell, MM_SwitchFloor, MM_SwitchMargin and MM_IgnoreSurrounding), each clamped.
        /// @note  GASP's rules (search every update, any gain switches, no dwell) are these all 0: our dead blend coasts the
        ///        clip it leaves to a stop, and under them the feet skated (in game, 2026-11-16).
        ps::SwitchRules RulesOf(const ch::motion::PoseSearchGenerator& node)
        {
            const auto clamp = [](float v, float lo, float hi, float def) { return std::isfinite(v) ? std::clamp(v, lo, hi) : def; };
            const ps::SwitchRules d;
            ps::SwitchRules       out;
            out.searchInterval    = clamp(node.m_searchInterval, 0.0f, 1.0f, static_cast<float>(d.searchInterval));
            out.minDwell          = clamp(node.m_minDwell, 0.0f, 2.0f, static_cast<float>(d.minDwell));
            out.forcedDwell       = clamp(node.m_forcedDwell, 0.0f, 2.0f, static_cast<float>(d.forcedDwell));
            out.switchFloor       = clamp(node.m_switchFloor, 0.0f, 1.0f, static_cast<float>(d.switchFloor));
            out.margin            = clamp(node.m_switchMargin, 0.0f, 1.0f, d.margin);
            out.ignoreSurrounding = std::clamp(node.m_ignoreSurrounding, 0, 60);
            return out;
        }
        /// @brief `node`'s reselect time (bound to MM_ReselectTime): seconds a pick's neighbourhood stays banned.
        float ReselectTimeOf(const ch::motion::PoseSearchGenerator& node)
        {
            return std::isfinite(node.m_reselectTime) ? std::clamp(node.m_reselectTime, 0.0f, 5.0f) : ps::kReselectTime;
        }

        /// @brief The retired [Character] keys and what replaced them: logged once when settings.ini still sets one.
        void WarnRetiredKeys()
        {
            static std::once_flag once;
            std::call_once(once, [] {
                constexpr std::pair<const char*, const char*> kRetired[] = {
                    { "fMMSearchInterval", "MM_SearchInterval" }, { "fMMMinDwell", "MM_MinDwell" },       { "fMMForcedDwell", "MM_ForcedDwell" },
                    { "fMMSwitchFloor", "MM_SwitchFloor" },       { "fMMSwitchMargin", "MM_SwitchMargin" }, { "iMMIgnoreSurrounding", "MM_IgnoreSurrounding" },
                    { "fMMReselectTime", "MM_ReselectTime" },     { "fMMBlendTimeGround", "MM_BlendTimeGround" }, { "fMMBlendTimeLand", "MM_BlendTimeLand" },
                    { "fMMBlendTimeJump", "MM_BlendTimeJump" },   { "fMMBlendTimeAir", "MM_BlendTimeAir" },  { "fMMBlendDecay", "MM_BlendDecay" },
                    { "bMMGaspSwitching", "MM_SearchInterval, MM_MinDwell, MM_ForcedDwell, MM_SwitchFloor, MM_SwitchMargin and MM_IgnoreSurrounding at 0" },
                };
                for (const auto& [key, now] : kRetired)
                    if (!core::debug::Value("Character", key).empty())
                        LOG_WARN("motion matching: settings.ini [Character] {} is retired and ignored - set {} under [GraphVariables]", key, now);
            });
        }

        /// @brief settings.ini [GraphVariables] (`Name = value`, read again whenever the settings change) written to
        ///        `actor`'s graph through the game's variable interface: only a variable the graph declares takes a value.
        /// @note  The type is the graph's: a bool reads true / false / 1 / 0, an int or a real a number, a vector "x, y, z".
        void ApplyGraphVariables(RE::Actor* actor)
        {
            static std::mutex                                       lock;
            static std::uint32_t                                    generation = ~0u;
            static std::vector<std::pair<std::string, std::string>> values;
            std::vector<std::pair<std::string, std::string>>        now;
            {
                std::scoped_lock held(lock);
                if (generation != core::debug::Generation()) {
                    generation = core::debug::Generation();
                    values     = core::debug::Values("GraphVariables");
                }
                now = values;
            }
            for (const auto& [name, text] : now) {
                const char* const   begin = text.data();
                const char* const   end   = begin + text.size();
                float               f     = 0.0f;
                const auto          number = std::from_chars(begin, end, f);
                const bool          isNumber = number.ec == std::errc{};
                hky::runtime::Variable current = false;
                if (!platform::physics::GameGraph(actor).GetVariable(name, current)) continue;
                if (std::holds_alternative<bool>(current)) {
                    const bool b = text == "true" || text == "True" || text == "TRUE" || (isNumber && f != 0.0f);
                    ch::SetGraphBool(actor, name, b);
                } else if (std::holds_alternative<std::int32_t>(current)) {
                    if (isNumber) ch::SetGraphInt(actor, name, static_cast<std::int32_t>(std::lround(f)));
                } else if (std::holds_alternative<float>(current)) {
                    if (isNumber) ch::SetGraphFloat(actor, name, f);
                } else {
                    RE::NiPoint3 v;
                    float*       parts[3] = { &v.x, &v.y, &v.z };
                    const char*  at       = begin;
                    for (int k = 0; k < 3 && at < end; ++k) {
                        while (at < end && (*at == ' ' || *at == ',')) ++at;
                        at = std::from_chars(at, end, *parts[k]).ptr;
                    }
                    ch::SetGraphPoint(actor, name, v);
                }
            }
        }
        /// @brief iMMDatabaseLOD (settings.ini [Character], read once): the MM_DatabaseLOD the chooser sees.
        int DatabaseLod()
        {
            static const int lod = static_cast<int>(std::lround(ch::SettingFloat("iMMDatabaseLOD", 0.0f)));
            return lod;
        }

        /// @brief Seconds airborne before the chooser's movement mode says air: the controller drops into InAir for a frame
        ///        or two on downslopes and steps, which interrupted the search into a jump. A jump, or a real fall, says air at once.
        constexpr float kAirDebounce  = 0.15f;
        constexpr float kFallingSpeed = 250.0f;   ///< game units/s downward: falling, whatever the time
        constexpr float kGameUnitsPerHavok = 69.991251f;

        /// @brief The chooser's inputs, as the MotionMatching graph declares them.
        using Inputs         = ps::ChooserInputs;
        using InputVariables = ps::ChooserVariables;
        using ps::kMovementMode, ps::kRotationMode, ps::kMovementState, ps::kGait, ps::kStance, ps::kIsStarting, ps::kIsPivoting;
        using ps::kJustLandedLight, ps::kJustLandedHeavy, ps::kShouldTurnInPlace, ps::kShouldSpinTransition, ps::kJustTraversed, ps::kDatabaseLOD;
        using ps::kWalkedOff;
        using ps::kSlidePhase;
        using ps::kSpeed2D, ps::kTimeToLand, ps::IsBoolInput;
        constexpr int kInputs = ps::kChooserInputs, kRealInputs = ps::kChooserRealInputs;
        constexpr const auto& kInputNames = ps::kChooserInputNames;
        constexpr const auto& kRealInputNames = ps::kChooserRealInputNames;
        constexpr Inputs InitialInputs() { return ps::InitialChooserInputs(); }

        /// @brief GASP's thresholds (its AnimBP's), centimetres at 0.7 game units each.
        /// @brief Seconds JustLanded* stays true after touching down.
        /// @note  Only long enough to get into a landing clip: its own cost keeps it after that (AL's Lands weigh on the loops'
        ///        profile). While it holds only Lands are searched, so at 0.4 a turn on landing waited out the window
        ///        (mm-blend --landing: 1.05 s of landing through a 90 degree turn, 0.35 s at 0.2).
        constexpr float kLandHold        = 0.2f;
        /// @brief JustLanded* follows only a real fall: airborne this long, or touching down at kFallingSpeed or faster.
        /// @note  Why: air mode says air after kAirDebounce (or a jump, or kFallingSpeed), so a stair or a kerb dropped
        ///        off opened a JustLanded window where only Idle_Lands was searchable, and a stop played a land. GASP
        ///        sets it only from the CMC's Landed event after Falling. The air mode itself is unchanged.
        constexpr float kLandMinAir      = 0.3f;
        /// @brief JustTraversed: seconds it holds once the traversal montage blends out (TR_End's 0.3 s transition;
        ///        GASP's montage blend-out, while its MovingTraversal curve is still above 0).
        constexpr float kTraversedHold   = 0.3f;
        /// @brief JustTraversed only while the request is at most this far off the velocity (GASP's
        ///        |Get_TrajectoryTurnAngle| <= 50 deg).
        constexpr float kTraversedTurn   = 0.87266463f;
        /// @brief A node that ran within this has run "lately" for JustTraversed (a frame or a hitch).
        constexpr auto  kNodeRecent      = std::chrono::milliseconds(100);
        /// @brief JustLandedHeavy's vertical speed (700 cm/s). @warning Assumed: GASP's HeavyLandSpeedThreshold was not
        ///        exported with the sample's assets.
        constexpr float kHeavyLandSpeed  = 490.0f;

        /// @brief The player's database: read by the frame hook and the predictor's Rate, lock-free.
        /// @note  The add-on's once it is warm, then whichever the player's node asks for.
        std::atomic<const Database*> g_db{ nullptr };

        /// @brief What plays: a clip and the time in it.
        struct Playback {
            int    clip = -1;
            double time = 0;
        };
        constexpr double kQueryStale = 0.25;   ///< seconds without a query from the predictor before there is none
        /// @brief The player's node's search interval (seconds), which ShouldTurnInPlace holds its verdict for: the frame hook
        ///        has no node to read it from.
        std::atomic<float> g_searchInterval{ static_cast<float>(ps::kSearchInterval) };
        /// @brief When the last switch was chosen (steady_clock ticks; 0 = none yet), for Describe.
        std::atomic<Clock::rep> g_lastSwitch{ 0 };
        std::atomic<int>   g_logs{ 0 };
        std::atomic<std::uint32_t> g_plays{ 0 };   ///< Playing::play
        bool LogBudget() { return g_logs.fetch_add(1, std::memory_order_relaxed) < 400; }

        /// @brief The searches' biased costs since the last report: the best candidate's and the playing row's.
        struct CostLog {
            std::mutex         lock;
            std::vector<float> winning, playing;
        };
        CostLog g_costs;
        constexpr std::size_t kCostLogCap = 4096;

        std::filesystem::path CachePath()
        {
            return std::filesystem::current_path() / "Data" / core::discover::kConsolidatedCacheDir / core::discover::kMotionMatchingCacheFile;
        }

        /// @brief The cache's clips by animationName (byte-exact); empty when there is none or it cannot be read.
        std::map<std::string, ea::MmCachedClip> LoadCache()
        {
            std::map<std::string, ea::MmCachedClip> out;
            std::error_code ec;
            if (!std::filesystem::exists(CachePath(), ec)) return out;
            std::string err;
            const auto  t0    = Clock::now();
            const auto  bytes = hky::disk::ReadBytes(CachePath());
            if (!bytes) err = "unreadable";
            std::vector<ea::MmCachedClip> clips;
            if (!bytes || !ea::ReadMmCache(*bytes, clips, err)) {
                LOG_INFO("motion matching: cache not used ({}) - measuring every clip", err);
                return out;
            }
            LOG_INFO("motion matching: cache read in {:.2f} s - {} clip(s), {:.1f} MB", std::chrono::duration<double>(Clock::now() - t0).count(),
                     clips.size(), bytes->size() / 1.0e6);
            for (auto& c : clips) {
                std::string name = c.name;
                out.emplace(std::move(name), std::move(c));
            }
            return out;
        }

        /// @brief The clip `name` (an animationName), from `cache` when its unit is unchanged, else measured now.
        /// @warning Throws when it cannot be measured.
        /// @note  The fingerprint folds in `compiler` (the plugin DLL + schema): a rebuild may measure differently, so it
        ///        measures every clip once.
        /// @note  A cached clip lacking `needs`' layout is measured again, under it.
        ea::MmCachedClip MeasureOrCached(const core::resolve::LoadOrderReader& reader, const std::string& name, std::string_view compiler,
                                         const std::map<std::string, ea::MmCachedClip>& cache, bool& hit, const ps::ClipNeeds& needs)
        {
            std::string path = std::string(kProjectDir) + name;
            std::replace(path.begin(), path.end(), '\\', '/');
            const auto text = reader.nativeAnimation(path);
            if (!text) throw std::runtime_error("not shipped by any bundle");
            const std::uint64_t fp = ea::MmFingerprint(std::string(compiler) + '\n' + *text);
            if (const auto it = cache.find(name); it != cache.end() && it->second.fingerprint == fp &&
                std::all_of(needs.keys.begin(), needs.keys.end(), [&](std::uint64_t k) { return it->second.RowsFor(k) != nullptr; })) {
                hit = true;
                return it->second;
            }
            hit = false;
            return ea::MeasureMmClip(name, path, *text, fp, needs.rig, needs.schemas);
        }

        /// @brief Says once of each clip whose root lacks a track (its place, its turn or both) that it was measured as standing still in it. Right for a
        ///        rider's or an arm's clip; one that should carry her has lost it.
        void TellStill(const ea::MmCachedClip& clip)
        {
            if (clip.hasRoot) return;
            static std::mutex            lock;
            static std::set<std::string> told;
            std::scoped_lock             held(lock);
            if (told.insert(clip.name).second) LOG_WARN("motion matching: '{}' lacks a track of the root's place, its turn or both - measured as standing still in what it lacks", clip.name);
        }

        /// @brief Every database asked for, by the selector it was built from (DatabaseSpec::Key).
        /// @note  A node asks with what it loaded, so its database is the one its own graph states. Published entries
        ///        are never freed (process lifetime), so a slot's pointer outlives anything.
        struct Store {
            std::mutex                                       lock;
            std::optional<core::resolve::LoadOrderReader>    reader;
            std::map<std::string, std::unique_ptr<Database>> entries;
            struct Job {
                std::string      key;
                ps::DatabaseSpec spec;
                ea::Rig          rig;
            };
            std::deque<Job>                                  queue;
            bool                                             building = false;
        };
        Store g_store;

        /// @brief Measure every clip `spec` plays and publish its database.
        /// @note Runs on the build thread: the add-on's authored YAML takes seconds to parse. Each distinct animationName
        ///       is measured once (a clip may be a child of several databases) and its rows are appended once per child
        ///       that plays it.
        /// @param exec runs the clips' measurements in parallel first (the warm-up's pool); null: one by one, as asked
        void Build(const core::resolve::LoadOrderReader& reader, const std::string& key, const ps::DatabaseSpec& spec, const ea::Rig& rig,
                   const core::resolve::WarmUpExecutor* exec = nullptr)
        {
            const auto t0 = Clock::now();
            /// @note The cache holds the first build's clips and whatever later ones add: only the first can tell a clip
            ///       is no longer played, and later ones are rare (a node the add-on did not ship).
            static std::map<std::string, ea::MmCachedClip> cache = LoadCache();
            static bool                                    first = true;
            const std::string             compiler = core::resolve::CompilerIdentity(std::filesystem::current_path() / "Data");
            std::vector<ea::MmCachedClip> fresh;
            std::size_t                   cacheHits  = 0;
            bool                          cacheDirty = false;
            /// @note With a pool, every distinct clip is measured up front, each job into its own slot (the cache is only
            ///       read meanwhile); the build then takes them by name.
            std::map<std::string, std::size_t> early;
            std::vector<std::optional<ea::MmCachedClip>> earlyClips;
            std::vector<std::string>         earlyErrors;
            if (exec && *exec) {
                ps::ClipNeeds needs;
                needs.rig = rig.bones.empty() ? nullptr : &rig;
                if (needs.rig && !spec.channels.empty()) {
                    needs.schemas.push_back(ps::LayoutOf(spec));
                    needs.keys.push_back(ea::SchemaKey(needs.schemas.back(), rig));
                }
                for (const auto& c : spec.children)
                    if (!c.clip.empty()) early.emplace(c.clip, early.size());
                earlyClips.resize(early.size());
                earlyErrors.resize(early.size());
                std::vector<char>                  hits(early.size(), 0);
                std::vector<std::function<void()>> jobs;
                for (const auto& [name, slot] : early)
                    jobs.push_back([&, name, slot] {
                        try {
                            bool hit = false;
                            earlyClips[slot] = MeasureOrCached(reader, name, compiler, cache, hit, needs);
                            hits[slot]       = hit;
                        } catch (const std::exception& e) {
                            earlyErrors[slot] = e.what();
                        }
                    });
                (*exec)(std::move(jobs));
                for (std::size_t i = 0; i < hits.size(); ++i) {
                    if (hits[i]) ++cacheHits;
                    else if (earlyClips[i]) cacheDirty = true;
                }
            }
            const auto clipOf = [&](const std::string& name, const ps::ClipNeeds& needs) -> const ea::MmCachedClip& {
                if (const auto it = early.find(name); it != early.end()) {
                    if (!earlyClips[it->second]) throw std::runtime_error(earlyErrors[it->second]);
                    fresh.push_back(*earlyClips[it->second]);
                    return fresh.back();
                }
                bool hit = false;
                fresh.push_back(MeasureOrCached(reader, name, compiler, cache, hit, needs));
                if (hit) ++cacheHits;
                else cacheDirty = true;
                return fresh.back();
            };
            ps::BuildReport report;
            auto db = ps::BuildDatabase(spec, rig.bones.empty() ? nullptr : &rig, clipOf, [](const std::string& message) { LOG_WARN("motion matching: {}", message); }, &report);

            if (first && fresh.size() != cache.size()) cacheDirty = true;
            if (first) cache.clear();
            first = false;
            const std::size_t played = fresh.size();
            for (auto& c : fresh) {
                TellStill(c);
                std::string name = c.name;
                cache.insert_or_assign(std::move(name), std::move(c));
            }
            if (cacheDirty) {
                std::vector<ea::MmCachedClip> all;
                all.reserve(cache.size());
                for (const auto& [name, c] : cache) all.push_back(c);
                std::vector<std::uint8_t> bytes;
                std::string               err;
                std::error_code           ec;
                std::filesystem::create_directories(CachePath().parent_path(), ec);
                const auto tw = Clock::now();
                /// @note Atomic: a crash mid-write leaves the previous cache, never a truncated one.
                if (!ea::WriteMmCache(all, bytes, err) || !hky::disk::WriteFile(CachePath(), bytes, { .atomic = true }, &err))
                    LOG_WARN("motion matching: cache not written ({})", err);
                else
                    LOG_INFO("motion matching: cache written in {:.2f} s - {} clip(s), {:.1f} MB",
                             std::chrono::duration<double>(Clock::now() - tw).count(), all.size(), bytes.size() / 1.0e6);
            }
            LOG_INFO("motion matching: {} of {} clip(s) from the cache", cacheHits, played);
            if (!db) {
                LOG_WARN("motion matching: no clip of a selector could be measured - that node follows its selected index");
                return;
            }

            const double secs = std::chrono::duration<double>(Clock::now() - t0).count();
            LOG_INFO("motion matching: database built in {:.1f} s - {} child(ren) over {} distinct clip(s) ({} measured), {} database(s), "
                     "chooser {}; {} frames x {} features; clip speeds walk {:.0f} ({} frames), run {:.0f} ({}), sprint {:.0f} ({}) "
                     "game units/s",
                     secs, db->clips.size(), report.distinctClips, report.measuredClips, db->databases.size(),
                     db->chooser.have ? std::format("{} row(s), {} fallback", db->chooser.rows.size(), db->chooser.fallback.size()) : std::string("none"),
                     report.frames, db->spaces.size() > 1 ? db->spaces[1].dims : db->spaces[0].dims, db->gaitSpeed[1], report.gaitFrames[1], db->gaitSpeed[2], report.gaitFrames[2],
                     db->gaitSpeed[3], report.gaitFrames[3]);
            const auto text = [](const Expression& e) { return e.text.empty() ? std::string("0") : "`" + e.text + "`"; };
            for (const PoseDatabase& d : db->databases)
                LOG_INFO("motion matching: database '{}' - profile {}{}, bias base {}, continuing {}, looping {}{}", d.name,
                         d.profile >= 0 ? "'" + db->profiles[d.profile].name + "'" : std::string("none"),
                         d.blendProfile >= 0 ? std::format(" blending toward '{}' by {:.2f}", db->profiles[d.blendProfile].name, d.blend) : std::string(),
                         text(d.base), text(d.continuing), text(d.looping), d.pivots ? ", Pivots" : "");
            for (const ps::ChannelSpan& c : db->channels)
                LOG_INFO("motion matching: channel '{}' - dims {}..{} ({} x {})", c.name, c.first, c.first + c.elements * c.width - 1, c.elements, c.width);
            std::scoped_lock lock(g_store.lock);
            const Database* built = db.get();
            g_store.entries[key]  = std::move(db);
            if (!g_db.load(std::memory_order_acquire)) g_db.store(built, std::memory_order_release);
        }

        /// @brief The build thread: one database at a time, then gone until the next is asked for.
        void BuildQueued()
        {
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
            const ::CB::platform::profile::hitch::Busy hitchBusy("motion matching: database build");
            for (;;) {
                Store::Job                               job;
                core::resolve::LoadOrderReader           reader = [&] {
                    std::scoped_lock lock(g_store.lock);
                    if (g_store.queue.empty()) {
                        g_store.building = false;
                        return core::resolve::LoadOrderReader{};
                    }
                    job = std::move(g_store.queue.front());
                    g_store.queue.pop_front();
                    return *g_store.reader;
                }();
                if (job.key.empty()) return;
                Build(reader, job.key, job.spec, job.rig);
            }
        }

        /// @brief The store's key: the selector, and the rig it is measured through.
        /// @note  Without its chooser: a node compiles its character's chooser against the database itself, so the warm-up
        ///        (which reads the chooser's text) and the node (which asks its conditions) find the same database.
        std::string StoreKey(ps::DatabaseSpec spec, const ea::Rig& rig)
        {
            spec.haveChooser = false;
            spec.rows.clear();
            spec.fallback.clear();
            return spec.Key() + std::format("\x1c{:016x}", rig.bones.empty() ? 0ull : ea::SchemaKey({}, rig));
        }

        /// @brief Build every pose search database the load order holds, during the warm-up: each behavior a mod adds whose
        ///        graph holds CBPoseSearchGenerators (its root, or nested: a traversal montage state beside it), each once
        ///        per rig of the characters that run it (male and female skeletons differ, and the node keys its database by
        ///        the live skeleton). A node then finds its database built when the game first runs it.
        void BuildAll(const core::resolve::LoadOrderReader& reader, const core::resolve::WarmUpExecutor* exec)
        {
            if (!reader.addedBehaviors) return;
            std::size_t built = 0;
            for (const std::string& key : reader.addedBehaviors()) {
                hky::decompile::ParsedHky graph;
                if (!reader.mergedGraph(key, graph)) continue;
                /// @note Each character running the graph, with its rig: its properties name the bone sets. Without the
                ///       reader's characters (an older host), each rig with the sets read inline.
                std::vector<std::pair<std::string, std::string>> characters = reader.charactersOf ? reader.charactersOf(key)
                                                                                                  : std::vector<std::pair<std::string, std::string>>{};
                if (characters.empty())
                    for (const std::string& rigKey : reader.rigUnitsOf ? reader.rigUnitsOf(key) : std::vector<std::string>{}) characters.emplace_back("", rigKey);
                if (characters.empty()) characters.emplace_back();
                for (const auto* selector : ps::Selectors(graph)) {
                    for (const auto& [characterKey, rigKey] : characters) {
                        ea::Rig                   rig;
                        hky::decompile::ParsedHky skeleton, character;
                        if (!rigKey.empty() && reader.mergedGraph(rigKey, skeleton))
                            if (auto r = ps::RigFromSkeleton(skeleton)) rig = std::move(*r);
                        const bool haveCharacter = !characterKey.empty() && reader.mergedGraph(characterKey, character);
                        const ps::DatabaseSpec spec = ps::SpecOf(*selector, ps::CharacterBoneNames(graph, haveCharacter ? &character : nullptr, rig));
                        if (rig.bones.empty() && !spec.channels.empty())
                            LOG_WARN("motion matching: no rig found for '{}' ('{}') - its channels weigh the classic layout", key, rigKey);
                        const std::string storeKey = StoreKey(spec, rig);
                        {
                            std::scoped_lock lock(g_store.lock);
                            if (g_store.entries.contains(storeKey)) continue;
                            g_store.entries.emplace(storeKey, nullptr);
                        }
                        LOG_INFO("motion matching: building '{}' in the warm-up ({} child(ren), character '{}', rig '{}', {} bone(s))", key,
                                 spec.children.size(), characterKey, rigKey, rig.bones.size());
                        Build(reader, storeKey, spec, rig, exec);
                        ++built;
                    }
                }
            }
            LOG_INFO("motion matching: {} database(s) built in the warm-up", built);
        }

        bool IsMatching(const RE::Actor* actor);

        /// @note Registers whatever the flag says: this runs while the DLL loads, before the log is open and before the
        ///       compatibility check can force `char_motion_matching` off. Each callback asks On() when it runs instead.
        [[maybe_unused]] const bool s_build = [] {
            ::CB::platform::relay::ProvideMotionMatching(&IsMatching);
            core::resolve::OnLoadOrderReady([](const core::resolve::LoadOrderReader& reader) {
                if (!ch::motion::On()) return;
                std::scoped_lock lock(g_store.lock);
                g_store.reader = reader;
            });
            core::resolve::OnWarmUp([](const core::resolve::LoadOrderReader& reader, const core::resolve::WarmUpExecutor* exec) {
                if (ch::motion::On()) BuildAll(reader, exec);
            });
            return true;
        }();

        /// @brief The events a node is asked for: each a moment in the action history, where it waits as Asked until a node takes it.
        /// @note  Named here because moments register during static initialization. An Event channel by another name hears nothing (MatchSlot::hears).
        struct MoveEvent {
            const char*     name;
            bool            place = true;   ///< it wants her somewhere: a channel that doesn't say where hears nothing
            input::MomentId moment = input::kNoMoment;
        };
        const std::array<MoveEvent, 10> kMoveEvents = [] {
            std::array<MoveEvent, 10> out{ { { "reach" }, { "leap" }, { "catch" }, { "grab" }, { "climb" }, { "vault" }, { "letGo" }, { "through" }, { "attack", false }, { "powerAttack", false } } };
            for (MoveEvent& e : out) e.moment = input::RegisterMoment(e.name);
            return out;
        }();

        /// @brief One event a node answers: its moment and the variable that says where it wants her.
        struct Hears {
            int             event  = -1;   ///< Database::events
            input::MomentId moment = input::kNoMoment;
            std::string     variable;      ///< byte-exact; empty: it wants her nowhere (an attack, EventAsk::placed)
        };

        /// @brief One node's matcher for one character, kept apart from the node as the crossfade is.
        struct MatchSlot {
            ps::Matcher        matcher;
            std::vector<Hears> hears;
            ps::EventWait      wait;
            const Database*    db    = nullptr;
            float              retry = 0;   ///< seconds until asking for the database again
            Inputs             before = InitialInputs();
            relay::EvalContext ctx;
            std::vector<char>  lastActive;
            Clock::time_point  used{};
            ch::motion::NodeBinds binds;                         ///< what the node's channels, profiles and databases bind, by name
            bool               speedBound = false;
            bool               traversal = false;            ///< a database is tagged "Traversal": the search reads the ledge distance
            Clock::time_point  activatedAt{};                ///< when the node last activated (RunMatcher's restart): the newest owns what she shows
            /// @brief A database is tagged "Part": a part of her, over what another node plays, in time with the rest of her (`keep`). What goes by the character
            ///        (her steps, the foot hold, the turns, the HUD, the handoff) is the other node's.
            bool               part = false;
            ps::TimeKeeper     keep;
            /// @brief The character's chooser (its property's, else the node's own) and the chooser rows' databases, compiled
            ///        against `db`; its rows' conditions are asked each update.
            const ch::motion::PoseSearchChooser* chooser = nullptr;
            ps::Chooser        compiled;
            std::vector<char>  holds;
            /// @brief Runtime weights: per profile per weight, and per database the blend; NaN = the authored value.
            std::vector<std::vector<float>> weightValues;
            std::vector<float>              blends;
            bool               anyWeightBound = false;
            /// @brief The channels that measure bones, their bones (the character's rig's indices) and the bone everything is measured from.
            std::vector<ps::PoseChannel> poses;
            std::vector<int>             poseBones;
            std::vector<ps::ContactChannel> contacts;   ///< the channels that say what is down
            std::array<int, 2>           feet{ -1, -1 };   ///< of their bones, the left foot and the right
            ps::StepSounds               steps;
            std::array<ps::FootScuff, 2> scuffs;
            /// @brief What the last switch blends from, and the seconds it is still most of what is drawn.
            int                          fromClip = -1;
            double                       fromTime = 0.0;
            float                        fromFor  = 0.0f;
            int                          rootBone = 0;
            std::uint32_t      graphVariables = ~0u;   ///< the settings generation [GraphVariables] was last written at
            float              rate = 1.0f, rateVelocity = 0.0f;   ///< the node's own playback rate, while its speed is bound
            int                playingClip = -1;
            double             playingTime = 0;
            /// @brief The child left running by itself at the last update, -1 = none, and how.
            int                running = -1;
            ps::ClipPlay       run;
            /// @brief The live child that plays, -1 = the search does; the database whose live child has run out (LiveChild's `done`); the seconds it has played.
            int                live = -1, liveDone = -1;
            float              liveFor = 0.0f;
            int                pushed = -1;     ///< the foot she last stood on alone, as LastDown has it: the one that pushed her off
            double             windupFrom    = 0.0;   ///< where in the playing clip the last switch in the air's situation entered it
            std::uint32_t      windupClipGen = 0;   ///< the jump wind-up (ch::takeoff::Generation) the playing clip was switched to for
            std::uint32_t      play = 0;            ///< Playing::play of the last pick, which shows an update later
            bool               airbornePick  = false;   ///< the pick was made with the chooser airborne, as it still is
        };
        constexpr float  kDatabaseRetry = 1.0f;   ///< seconds between asking for a database not built yet
        /// @brief Seconds unused before a slot is dropped (its node gone).
        /// @note  A node that comes back restarts through its own activate (RunMatcher's restart), not on a clock: the wall
        ///        clock also ran through pauses and menus, and every unpause reset the matcher and popped.
        constexpr double kSlotDrop      = 300.0;
        /// @brief Seconds after the character's last node ran within which an activating node carries on its playback.
        /// @note  The PoseSearchBFR references (1hm_locomotion, magicbehavior, mt_behavior, sprintbehavior) are NOT separate
        ///        nodes. The loader hands every reference to one path the same hkbBehaviorGraph (BSResourceAssetLoader::Load
        ///        140bc4d30, assigned to each reference by 140bc9070), and a character clones each template node once (its
        ///        root's template-to-clone map; collectNodesLeafFirst 140ad6ce0 reuses a template's entry). So an actor has
        ///        one node per template, and an activation is that same node coming back: no reference was active for an
        ///        update (a state change without a blend), or a parent reset its subtree. Its own slot still holds what it
        ///        played; another slot hands over only when the graph was rebuilt (3D reload: new clones). Past the window
        ///        the character left locomotion (a jump, a ride): what played then no longer shows.
        /// @warning Not what the log shows (2026-12-17): nearly every activation is another node's address, so count on no node coming back.
        constexpr double kHandoffWindow = 0.25;

        /// @brief Gives `to` what `from` plays: the matcher (clip, time, pending pick, search clock), the node's rate and
        ///        the inputs it last saw (so the handoff raises no interrupt).
        /// @pre   Both are one character's over the same database; a character updates on one thread at a time.
        void HandOver(const MatchSlot& from, MatchSlot& to)
        {
            to.matcher       = from.matcher;
            to.wait          = from.wait;
            to.playingClip   = from.playingClip;
            to.playingTime   = from.playingTime;
            to.rate          = from.rate;
            to.rateVelocity  = from.rateVelocity;
            to.before        = from.before;
            to.windupFrom    = from.windupFrom;
            to.windupClipGen = from.windupClipGen;
            to.airbornePick  = from.airbornePick;
            to.play          = from.play;
            to.pushed        = from.pushed;
            to.fromClip = from.fromClip, to.fromTime = from.fromTime, to.fromFor = from.fromFor;
        }

        struct SlotTable {
            std::mutex                                                 lock;
            std::unordered_map<const void*, std::shared_ptr<MatchSlot>> slots;
            std::uint32_t                                              calls = 0;
        };
        SlotTable& Slots()
        {
            static SlotTable* t = new SlotTable;
            return *t;
        }

        /// @brief `node`'s slot: a clone is one character's, and a character may hold several nodes, each with its own database.
        /// @note  A character updates on one thread at a time and different ones update in parallel, so the table's lock
        ///        covers finding a slot and nothing done with it.
        std::shared_ptr<MatchSlot> SlotOf(const void* node, const RE::Actor*)
        {
            auto& [lock, slots, calls] = Slots();
            const auto       now = Clock::now();
            std::scoped_lock held(lock);
            auto&            slot = slots[node];
            if (!slot) slot = std::make_shared<MatchSlot>();
            slot->used = now;
            std::shared_ptr<MatchSlot> out = slot;
            if (++calls % 600 == 0)
                std::erase_if(slots, [&](const auto& kv) { return std::chrono::duration<double>(now - kv.second->used).count() > kSlotDrop; });
            return out;
        }

        /// @brief Says once whether a clip has taken this frame's step before its node is updated, and the first times one did not run as it was told.
        void TellOrder(const MatchSlot& s, double at, float timestep, bool ranOn)
        {
            static std::atomic<bool> told{ false };
            if (timestep > 0.0f && s.run.start && s.run.speed > 0.1f && !told.load(std::memory_order_relaxed) && !told.exchange(true))
                LOG_INFO("motion matching: a clip started at {:.4f} s is at {:.4f} s a frame of {:.4f} s later: {}", s.run.time, at, timestep,
                         at > s.run.time + 1.0e-5 ? "it is updated before its node" : "its node is updated before it");
            static std::atomic<int> stuck{ 0 };
            if (!ranOn && timestep > 0.0f && stuck.fetch_add(1, std::memory_order_relaxed) < 20)
                LOG_INFO("motion matching: clip {} was left at {:.3f} s x{:.2f} and is at {:.3f} s - started again", s.running, s.run.time, s.run.speed, at);
        }

        using platform::game::ActorOf;

        RE::Actor* PlayerOf(RE::MovementControllerNPC* controller)
        {
            auto* player = RE::PlayerCharacter::GetSingleton();
            if (!player) return nullptr;
            const auto& mc = player->GetActorRuntimeData().movementController;
            return mc && static_cast<void*>(mc.get()) == controller ? player : nullptr;
        }

        /// @brief Frame-to-frame memory of the chooser inputs. @note The frame hook's alone: no lock.
        struct InputMemory {
            bool  haveZ = false;
            float lastZ = 0;
            float airVz = 0;          ///< the vertical speed on the latest airborne frame, game units/s
            float airSpan = 0;        ///< seconds the movement mode has said air without a break (the latest air time)
            bool  wasAirborne = false;
            bool  climbed = false;    ///< on the latest airborne frame she had hold of something
            bool  walkedOff = false;  ///< this air time began without a jump, and none has come since (MM_WalkedOff)
            float airFor = 0;         ///< seconds the controller has been airborne without a break
            float landedFor = -1;     ///< seconds since touching down, -1 = not landed since the last air time
            float downFor = -1;       ///< the same, after however short a time in the air (NoteLanding)
            bool  heavy = false;
            float turnHold = 0;       ///< seconds ShouldTurnInPlace stays raised
            ps::InputSteadying steady;    ///< SteadyInputs' gait hold
            ps::LandingSteadying landing; ///< SteadyTimeToLand's held landing
            float slideExitHold = 0;  ///< seconds MM_SlidePhase still reads Exiting
            bool  traversing = false;     ///< the traversal node ran without the motion matching node, until either changes
            float traversedHold = 0;      ///< seconds MM_JustTraversed may still read true
        };

        /// @brief One character's side of the matching, by FormID: what the predictor, the frame hook and the node hand each other.
        /// @note  Entries stay, a small one per character met.
        struct CharacterMatch {
            /// @brief The node's current clip, for the frame hook and Describe.
            std::mutex        shownLock;
            Playback          shown;
            /// @note `shown.clip` indexes this and no other: characters run different nodes, and g_db is whichever the player ran last.
            const Database*   shownDb = nullptr;
            std::string       stepNode;            ///< the step state's node that last showed a clip, and which (the log's)
            int               stepClip = -1;
            Clock::time_point shownAt{};
            float             shownRate = 1.0f;   ///< clip seconds a second
            /// @brief The activation of the node that shows `shown`, and whether it is a Traversal node. In a blend both states' nodes run; the one
            ///        entered last owns what she shows, the other's writes are passed over (Owns).
            Clock::time_point shownSince{};
            bool              shownTraversal = false;
            std::uint32_t     shownPlay = 0;   ///< Playing::play
            /// @brief What the graph shows, the frame's own (MatchStep::nextClip, nextTime), and how its root went to get there.
            Playback          drawn;
            const Database*   drawnDb = nullptr;
            hky::locomotion::RootAsk ask;
            std::vector<ps::BoneDown> contacts;   ///< with `drawn`: ContactsOf
            std::optional<ps::BodyAsk> body;      ///< likewise: BodyAskOf
            std::optional<ps::SlopeAsk> slope;    ///< likewise: SlopeAskOf
            /// @brief The predictor's latest query, which the character's query object is filled from (FillQuestion).
            std::mutex        queryLock;
            ch::motion::Query query;
            bool              queryValid = false;
            Clock::time_point queryAt{};
            float             down = 0;           ///< with the query: Question::down and downAsked
            bool              downAsked = false;
            std::atomic<std::uint64_t> frame{ 0 };   ///< movement frames it has had: 0 = nobody drives it
            /// @brief The predictor's landing time (SetTimeToLand), read by the frame hook's MM_TimeToLand while airborne.
            std::atomic<float> timeToLand{ controller::motion::kNoLanding };
            /// @brief The movement model's distances for distance matching (DistancesOf).
            std::mutex        distancesLock;
            ch::motion::Distances distances;
            bool              haveDistances = false;
            /// @brief When a node searching a Traversal-tagged database (the traversal montage) and one searching none (motion
            ///        matching) last ran for this character, steady_clock ticks (0 = never): RunMatcher writes them, the
            ///        frame hook's JustTraversed reads them.
            std::atomic<Clock::rep> traversalAt{ 0 }, matchingAt{ 0 };
            /// @brief The slot of the node that last ran for this character and when (RunMatcher), so a node activating right
            ///        after carries on what it played (HandOver).
            std::mutex                 handoffLock;
            std::shared_ptr<MatchSlot> lastSlot;
            Clock::time_point          lastAt{};
            /// @brief The frame hook's alone: the inputs as of the previous frame, and what they remember.
            Inputs            inputs = InitialInputs();
            InputMemory       memory;
            /// @brief Whether the frame hook switched the graph on; OnChoose reads it from the job that plans the path.
            std::atomic<bool> enabled{ false };
            /// @brief When a sheathe is to be cut short (FreeHands; steady_clock ticks, 0 = none), and when that is given up.
            std::atomic<Clock::rep> cutAt{ 0 }, cutUntil{ 0 };
        };

        struct CharacterTable {
            std::mutex                                                 lock;
            std::unordered_map<RE::FormID, std::unique_ptr<CharacterMatch>> byActor;
        };

        CharacterMatch& MatchOf(RE::FormID actor)
        {
            static CharacterTable t;
            std::scoped_lock lock(t.lock);
            std::unique_ptr<CharacterMatch>& match = t.byActor[actor];
            if (!match) match = std::make_unique<CharacterMatch>();
            return *match;
        }

        /// @return whether node `s` may write what `match` shows: the node entered last owns it (a blend runs both states' nodes), and any
        ///         node does once the owner has shown nothing for a tenth of a second (it has stopped).
        /// @note  Called under `match.shownLock`.
        bool Owns(const CharacterMatch& match, const MatchSlot& s)
        {
            return s.activatedAt >= match.shownSince || std::chrono::duration<double>(Clock::now() - match.shownAt).count() > 0.1;
        }

        bool IsMatching(const RE::Actor* actor)
        {
            if (!ch::motion::On()) return false;
            const Clock::rep t = MatchOf(actor->GetFormID()).matchingAt.load(std::memory_order_relaxed);
            return t != 0 && Clock::now() - Clock::time_point(Clock::duration(t)) < kNodeRecent;
        }

        /// @brief `actor`'s character controller's vertical speed, game units/s (0 without one).
        float VerticalSpeed(RE::Actor* actor)
        {
            const auto* cc = actor ? actor->GetCharController() : nullptr;
            if (!cc) return 0.0f;
            ::hkVector4 v;
            const_cast<::bhkCharacterController*>(reinterpret_cast<const ::bhkCharacterController*>(cc))->GetLinearVelocityImpl(v);
            return v(2) * kGameUnitsPerHavok;
        }

        /// @brief GASP's chooser inputs for this frame into `io` (its previous values on entry).
        /// @param playingPivots the playing child's database is tagged "Pivots".
        /// @return false without a fresh movement-model frame: `io` keeps its values.
        bool ComputeInputs(RE::Actor* player, CharacterMatch& match, float dt, bool playingPivots, Inputs& io)
        {
            InputMemory& m = match.memory;
            const float z  = player->GetPosition().z;
            const float vz = m.haveZ && dt > 0.0f ? (z - m.lastZ) / dt : 0.0f;
            m.lastZ = z, m.haveZ = true;

            mv::Snapshot snap;
            if (!mv::Current(player->GetFormID(), snap)) return false;
            const mv::State& s      = snap.state;
            const mv::Input& in     = snap.input;
            ps::MovementInputs(s, in, snap.caps, snap.profile, snap.px, snap.py, playingPivots, io);
            const auto* cc = player->GetCharController();
            /// @note The body's velocity (the controller's), which follows the model through the ground velocity spring:
            ///       what the character actually slides at, so what a stop or pivot clip is played by.
            float bodyVx = s.vx, bodyVy = s.vy;
            if (cc) {
                ::hkVector4 v;
                const_cast<::bhkCharacterController*>(reinterpret_cast<const ::bhkCharacterController*>(cc))->GetLinearVelocityImpl(v);
                bodyVx = v(0) * kGameUnitsPerHavok, bodyVy = v(1) * kGameUnitsPerHavok;
            }
            ps::SteadyInputs(m.steady, s, in, std::hypot(bodyVx, bodyVy), dt, io);
            {
                const ch::motion::Distances d{ ps::PredictStopDistance(s, in, snap.caps, snap.profile, snap.px, snap.py, bodyVx, bodyVy),
                                               ps::PredictPivotDistance(s, in, snap.caps, snap.profile, snap.px, snap.py, bodyVx, bodyVy),
                                               std::hypot(bodyVx, bodyVy) };
                std::scoped_lock lock(match.distancesLock);
                match.distances     = d;
                match.haveDistances = true;
            }
            const bool moving = io[kMovementState] == 1;
            io[kStance]       = player->IsSneaking() ? 1 : 0;

            /// @note CB's own launch (CharStateWrapper) commits InAir, never Jumping, and marks the controller kJumping until
            ///       it lands: without that bit the jump waited out kAirDebounce and entered the jump starts past their takeoff.
            const auto* body    = reinterpret_cast<const ::bhkCharacterController*>(cc);
            /// @note A pending wind-up counts too (the player's): the jump starts then play from their first frame.
            const bool  jumping = cc && (cc->context.currentState == RE::hkpCharacterStateType::kJumping || (body->m_flags & ch::kJumping) != 0 ||
                                        (player->IsPlayerRef() && (ch::takeoff::Pending() || ch::hang::Busy() || (ch::moves::New() && ch::moves::On()))));
            /// @note On her way to a hold she is off the ground from the first step: her stick is not asked then, and waiting for kAirDebounce read her as
            ///       one who stands, so a turn on the spot played in mid leap.
            const bool  holds   = player->IsPlayerRef() && (ch::hang::Holding() || (ch::moves::New() && ch::moves::On()));
            m.airFor            = in.airborne ? m.airFor + dt : 0.0f;
            const bool air      = jumping || (in.airborne && (m.airFor >= kAirDebounce || vz <= -kFallingSpeed));
            io[kMovementMode]   = air ? 1 : 0;

            /// @note The landing's vertical speed is the player's height change over the last airborne frame (the
            ///       touch-down frame's own is already cut short by the floor).
            /// @note Only a real fall lands (kLandMinAir): a short drop touches down with no landing window.
            if (air) {
                m.airSpan   = m.wasAirborne ? m.airSpan + dt : dt;
                m.airVz     = vz;
                m.landedFor = -1.0f;
                m.climbed   = holds;
            } else if (m.wasAirborne) {
                /// @note She climbed up off a hold: she put her feet there, and landed on nothing.
                const bool fell = !m.climbed && (m.airSpan >= kLandMinAir || std::fabs(m.airVz) >= kFallingSpeed);
                m.landedFor     = fell ? 0.0f : -1.0f;
                m.heavy         = std::fabs(m.airVz) >= kHeavyLandSpeed;
            } else if (m.landedFor >= 0.0f) {
                m.landedFor += dt;
            }
            /// @note Latched where the air time begins, so a jump launched mid-air (a coyote or double jump) clears it for
            ///       the rest of the fall, and the jump's own airborne frames never read as a walk-off.
            if (!air || jumping) m.walkedOff = false;
            else if (!m.wasAirborne) m.walkedOff = true;
            io[kWalkedOff]    = m.walkedOff ? 1 : 0;
            m.wasAirborne     = air;
            const bool landed = m.landedFor >= 0.0f && m.landedFor < kLandHold;
            io[kJustLandedLight] = landed && !m.heavy;
            io[kJustLandedHeavy] = landed && m.heavy;
            io.real[ps::kLandSpeed] = landed ? std::fabs(m.airVz) : 0.0f;

            io[kShouldTurnInPlace] = ps::ShouldTurnInPlace(m.turnHold, moving, ps::TurnIntent(s), s.yaw, g_searchInterval.load(std::memory_order_relaxed), dt);

            io[kSlidePhase]           = ps::SlidePhase(m.slideExitHold, s, dt);
            /// @note GASP's JustTraversed: true while the traversal montage blends out and the request is within
            ///       kTraversedTurn of the velocity, which adds the *_FromTraversal databases. CB's montage is the traversal
            ///       state's node: once it has run alone, the window opens when the motion matching node runs again (TR_End's
            ///       blend) or the traversal node stops, and holds kTraversedHold.
            {
                const Clock::time_point now       = Clock::now();
                const auto              ranLately = [&](const std::atomic<Clock::rep>& at) {
                    const Clock::rep t = at.load(std::memory_order_relaxed);
                    return t != 0 && now - Clock::time_point(Clock::duration(t)) < kNodeRecent;
                };
                const bool traversal = ranLately(match.traversalAt), matching = ranLately(match.matchingAt);
                if (traversal && !matching) m.traversing = true;
                else if (m.traversing) m.traversing = false, m.traversedHold = kTraversedHold;
                else m.traversedHold = (std::max)(0.0f, m.traversedHold - dt);
                io[kJustTraversed] = m.traversedHold > 0.0f && ps::RequestTurnAngle(s, in) <= kTraversedTurn ? 1 : 0;
            }
            io[kDatabaseLOD]          = DatabaseLod();
            io.real[kTimeToLand] = air ? ps::SteadyTimeToLand(m.landing, match.timeToLand.load(std::memory_order_relaxed), controller::motion::kNoLanding, dt)
                                       : 0.0f;
            if (!air) m.landing = ps::LandingSteadying{};
            return true;
        }

        const std::array<RE::BSFixedString, kInputs>& InputNames()
        {
            static const std::array<RE::BSFixedString, kInputs> names = [] {
                std::array<RE::BSFixedString, kInputs> a;
                for (int i = 0; i < kInputs; ++i) a[i] = kInputNames[i];
                return a;
            }();
            return names;
        }

        const std::array<RE::BSFixedString, kRealInputs>& RealInputNames()
        {
            static const std::array<RE::BSFixedString, kRealInputs> names = [] {
                std::array<RE::BSFixedString, kRealInputs> a;
                for (int i = 0; i < kRealInputs; ++i) a[i] = kRealInputNames[i];
                return a;
            }();
            return names;
        }

        void WriteInputs(RE::Actor* player, const Inputs& in)
        {
            const auto& names = InputNames();
            for (int i = 0; i < kInputs; ++i) {
                if (IsBoolInput(i)) ch::SetGraphBool(player, names[i], in[i] != 0);
                else ch::SetGraphInt(player, names[i], in[i]);
            }
            const auto& realNames = RealInputNames();
            for (int i = 0; i < kRealInputs; ++i) ch::SetGraphFloat(player, realNames[i], in.real[i]);
        }

        /// @brief In how many seconds a foot comes down, while she is in the air, and for a moment after how long it has been (below 0); else nothing is asked.
        /// @note  Nothing else tells the search when she lands: it took the frame of a landing whose pose was nearest, and that was as often the wrong foot as
        ///        the right one, or well into the clip (measured offline, 2026-12-16).
        void NoteLanding(CharacterMatch& match, float dt)
        {
            constexpr float  kMoment = 0.15f;   ///< the search that answers the landing may come an update later
            InputMemory&     m       = match.memory;
            const Inputs&    in      = match.inputs;
            const bool       air     = in[kMovementMode] == 1;
            m.downFor = air ? 0.0f : m.downFor >= 0.0f && m.downFor < kMoment ? m.downFor + dt : -1.0f;
            std::scoped_lock lock(match.queryLock);
            match.down      = air ? (std::min)(in.real[kTimeToLand], static_cast<float>(hky::anim::kContactCap)) : -m.downFor;
            match.downAsked = controller::motion::FreeFoot() && m.downFor >= 0.0f;
        }

        /// @brief The chooser's inputs as `actor`'s graph holds them; one it cannot read keeps its value in `in`.
        void ReadInputs(RE::Actor* actor, Inputs& in)
        {
            const auto& names = InputNames();
            for (int i = 0; i < kInputs; ++i) {
                if (IsBoolInput(i)) {
                    bool b = false;
                    if (ch::GetGraphBool(actor, names[i], b)) in[i] = b ? 1 : 0;
                } else {
                    ch::GetGraphInt(actor, names[i], in[i]);
                }
            }
            const auto& realNames = RealInputNames();
            for (int i = 0; i < kRealInputs; ++i) ch::GetGraphFloat(actor, realNames[i], in.real[i]);
        }

        /// @return whether the predictor has a query for the character: its stopping (it stepped none for kQueryStale) is none
        /// @pre    `match.queryLock` is held
        bool HasQuery(const CharacterMatch& match)
        {
            return match.queryValid && std::chrono::duration<double>(Clock::now() - match.queryAt).count() < kQueryStale;
        }

        std::string ActiveNames(const Database& db, const std::vector<char>& active)
        {
            std::string out;
            for (std::size_t d = 0; d < db.databases.size(); ++d)
                if (IsActive(active, static_cast<int>(d))) out += (out.empty() ? "" : ", ") + db.databases[d].name;
            return out.empty() ? std::string("none") : out;
        }

        std::string InputsText(const Inputs& in)
        {
            static constexpr const char* kGaits[3] = { "walk", "run", "sprint" };
            std::string out = std::format("{} {} {} {} {}", in[kMovementMode] ? "air" : "ground", in[kRotationMode] ? "strafe" : "orient",
                                          in[kMovementState] ? "moving" : "idle", kGaits[std::clamp(in[kGait], 0, 2)],
                                          in[kStance] ? "crouch" : "stand");
            static constexpr std::pair<int, const char*> kFlags[] = {
                { kIsStarting, "starting" },    { kIsPivoting, "pivoting" },          { kJustLandedLight, "landed" },
                { kJustLandedHeavy, "landed-heavy" }, { kShouldTurnInPlace, "turn-in-place" }, { kShouldSpinTransition, "spin" },
                { kJustTraversed, "traversed" }, { kWalkedOff, "walked-off" }
            };
            for (const auto& [i, name] : kFlags)
                if (in[i]) out += std::string(" ") + name;
            if (in[kDatabaseLOD]) out += std::format(" lod{}", in[kDatabaseLOD]);
            static constexpr const char* kSlides[4] = { "", " slide-entering", " sliding", " slide-exiting" };
            out += kSlides[std::clamp(in[kSlidePhase], 0, 3)];
            out += std::format(" {:.0f}/s", in.real[kSpeed2D]);
            if (in[kMovementMode]) out += in.real[kTimeToLand] >= controller::motion::kNoLanding
                                              ? std::string(" no-landing")
                                              : std::format(" lands-in {:.2f}s", in.real[kTimeToLand]);
            return out;
        }

        void CountFrame();

        /// @brief The character's side of motion matching: everything the node reads, set as the graph's variables each
        ///        frame, as the engine hands the graph its `Speed`.
        /// @note  Only the player so far: the inputs' memory here and the predictor's query are the player's alone.
        /// @brief An NPC whose graph holds the add-on, the frame hook having no other way to tell: an NPC of a mod's own
        ///        behavior project holds no MM_Enable.
        RE::Actor* MatchingNpcOf(RE::MovementControllerNPC* controller)
        {
            static const bool on = core::debug::FlagOn("npc_controller");
            RE::Actor* actor = on && controller ? controller->actor : nullptr;
            if (!actor || actor == RE::PlayerCharacter::GetSingleton() || !actor->Is(RE::FormType::ActorCharacter)) return nullptr;
            const auto& mc = actor->GetActorRuntimeData().movementController;
            if (!mc || static_cast<void*>(mc.get()) != controller) return nullptr;
            static const RE::BSFixedString enableName(kEnableVar);
            std::int32_t enable = 0;
            return ch::GetGraphInt(actor, enableName, enable) ? actor : nullptr;
        }

        void OnFrame(Frame::Next next, RE::MovementControllerNPC* controller, float deltaTime, game::MovementFrame* out)
        {
            next(controller, deltaTime, out);
            RE::Actor*       player = out ? PlayerOf(controller) : nullptr;
            RE::Actor*       actor  = player ? player : out ? MatchingNpcOf(controller) : nullptr;
            if (!actor) return;
            if (player) ch::motion::QueueSkeletonWatch();
            if (player) CountFrame();
            static const RE::BSFixedString enableName(kEnableVar);
            CharacterMatch& match = MatchOf(actor->GetFormID());
            /// @note An NPC its frame driver has let go (it sat down, mounted, died) goes back to the graph's own locomotion.
            const auto* character = reinterpret_cast<const ::bhkCharacterController*>(actor->GetCharController());
            if (!player && !ch::IsManagedNpc(character)) {
                if (!match.enabled) return;
                ch::SetGraphInt(actor, enableName, 0);
                match.enabled = false;
                /// @note Where the graph blocks moveStop while this is on, one that stands is still in its walking state, and the stop it
                ///       missed does not come again: vanilla's walk then plays on at no speed. Told once more, it stands.
                constexpr float kStands = 10.0f;
                if (out->speed < kStands) platform::physics::GameGraph(actor).SendEvent("moveStop");
                return;
            }

            /// @note The node masks what a Pivots database's playing frame rules out (NodeInputs): the controller never reads it.
            ComputeInputs(actor, match, deltaTime, false, match.inputs);
            WriteInputs(actor, match.inputs);
            NoteLanding(match, deltaTime);
            match.frame.fetch_add(1, std::memory_order_acq_rel);
            {
                static const RE::BSFixedString toStop("MM_DistanceToStop"), toPivot("MM_DistanceToPivot");
                ch::motion::Distances d;
                if (ch::motion::DistancesOf(actor->GetFormID(), d)) {
                    ch::SetGraphFloat(actor, toStop, d.toStop);
                    ch::SetGraphFloat(actor, toPivot, d.toPivot);
                }
            }

            /// @note Until there is a query to search with, MM_Enable stays at its declared 0: vanilla locomotion plays.
            {
                std::scoped_lock lock(match.queryLock);
                if (!HasQuery(match)) return;
            }
            ch::SetGraphInt(actor, enableName, 1);
            match.enabled = true;
        }

        [[maybe_unused]] const bool s_subscribed =
            Frame::Subscribe(&OnFrame, hooks::Priority::Normal, "CharMotionMatching", "char_motion_matching");

        /// @brief An NPC that motion matches gets none of the AI's canned starts, stops and turns: those clips would play
        ///        over the search, which has starts, stops and turns of its own.
        /// @note  What it would have turned by goes to the movement model (WantFacing), for the search's own turns.
        /// @note  Refusing is an answer vanilla knows (a race with no such clip): the path is walked without one, so the
        ///        AI's heading and speed reach the frame hook as they do for the rest of the way.
        bool OnChoose(Choose::Next next, RE::IMovementSelectIdle* chooser, const void* request, void* filter, void* picked)
        {
            RE::Actor* npc = chooser ? MatchingNpcOf(static_cast<RE::MovementControllerNPC*>(chooser)) : nullptr;
            if (!npc || !MatchOf(npc->GetFormID()).enabled.load(std::memory_order_relaxed)) return next(chooser, request, filter, picked);
            using Request = game::SelectIdleRequest;
            const Request& asked = *static_cast<const Request*>(request);
            if (asked.kind != Request::Kind::PathStart && asked.kind != Request::Kind::PathEnd) return next(chooser, request, filter, picked);
            mv::WantFacing(npc->GetFormID(), npc->GetHeading(false) + asked.turn[2]);
            static std::atomic<int> logged{ 0 };
            if (logged.fetch_add(1, std::memory_order_relaxed) < 40)
                LOG_INFO("motion matching: {} {} without the AI's canned clip, {:.0f} deg to turn, {:.0f}/s now and {:.0f}/s wanted", npc->GetName(),
                         asked.kind == Request::Kind::PathStart ? "sets off" : "arrives", asked.turn[2] * 57.29578f,
                         std::hypot(asked.velocity[0], asked.velocity[1], asked.velocity[2]), asked.wanted[1]);
            return false;
        }

        [[maybe_unused]] const bool s_chooseSubscribed = Choose::Subscribe(&OnChoose, hooks::Priority::Normal, "CharMotionMatching NPC clips", "npc_controller");

        /// @brief How often clips are sampled, every character's: the engine samples every active clip each frame (its
        ///        generate walk ignores a child's skip-generate flag), so this is what keeping a node's children active costs.
        using ClipGenerate = hooks::Override<&::hkbClipGenerator::generate>;
        constexpr double kReportEvery = 5.0;   ///< seconds
        struct GenerateCount {
            std::atomic<std::uint64_t> all{ 0 }, frames{ 0 };
            std::atomic<std::uint64_t> allThisFrame{ 0 };   ///< clip samples since the last player frame (the plot)
        };
        GenerateCount g_generates;

        void OnClipGenerate(ClipGenerate::Next next, ::hkbClipGenerator* clip, const ::hkbContext& context,
                            const ::hkbGeneratorOutput** activeChildrenOutput, ::hkbGeneratorOutput& output,
                            ::hkReal timeOffset)
        {
            g_generates.all.fetch_add(1, std::memory_order_relaxed);
            g_generates.allThisFrame.fetch_add(1, std::memory_order_relaxed);
            next(clip, context, activeChildrenOutput, output, timeOffset);
        }

        [[maybe_unused]] const bool s_countSubscribed =
            ClipGenerate::Subscribe(&OnClipGenerate, hooks::Priority::Normal, "CharMotionMatching", "char_motion_matching");

        /// @brief "min / median / max (count)" of `v`, which it reorders.
        std::string Range(std::vector<float>& v)
        {
            if (v.empty()) return "none";
            std::sort(v.begin(), v.end());
            return std::format("{:.2f} / {:.2f} / {:.2f} ({})", v.front(), v[v.size() / 2], v.back(), v.size());
        }

        /// @brief Count a player frame; every kReportEvery seconds, log the clip samples per frame and the searches'
        ///        biased cost ranges since the last report (the scale the databases' biases act on).
        void CountFrame()
        {
            g_generates.frames.fetch_add(1, std::memory_order_relaxed);
            CB_PLOT("Clip samples / frame", g_generates.allThisFrame.exchange(0, std::memory_order_relaxed));
            static Clock::time_point last = Clock::now();
            const auto               now  = Clock::now();
            if (std::chrono::duration<double>(now - last).count() < kReportEvery) return;
            last               = now;
            const auto frames  = g_generates.frames.exchange(0);
            const auto all     = g_generates.all.exchange(0);
            std::vector<float> winning, playing;
            {
                std::scoped_lock lock(g_costs.lock);
                winning.swap(g_costs.winning);
                playing.swap(g_costs.playing);
            }
            static int reports = 0;
            if (reports == 0)
                LOG_INFO("motion matching: switching - additive database cost biases, forced on {:.0f} units/s or 30 deg, database LOD {}",
                         ps::kForceSpeed, DatabaseLod());
            if (frames > 0 && reports++ < 60)
                LOG_INFO("motion matching: clip samples per frame (every character) {:.1f} (over {} frames); "
                         "biased cost min / median / max - best candidate {}, playing {}",
                         static_cast<double>(all) / frames, frames, Range(winning), Range(playing));
        }

    }  // namespace

    bool controller::motion::On()
    {
        static const bool on = core::debug::FlagOn("char_motion_matching");
        return on;
    }

    void controller::motion::SetTimeToLand(RE::FormID actor, float seconds) { MatchOf(actor).timeToLand.store(seconds, std::memory_order_relaxed); }

    namespace {
        std::atomic<bool>& FreeFootFlag()
        {
            static std::atomic<bool> on{ core::debug::FlagOn("char_free_foot") };
            return on;
        }
        struct Gap {
            std::mutex    lock;
            ps::GapLimits limits;
        };
        Gap& GapOf()
        {
            static Gap* gap = new Gap;
            return *gap;
        }
    }
    bool controller::motion::FreeFoot() { return FreeFootFlag().load(std::memory_order_relaxed); }
    ps::GapLimits controller::motion::GapLimits()
    {
        std::scoped_lock held(GapOf().lock);
        return GapOf().limits;
    }
    void controller::motion::SetGapLimits(const ps::GapLimits& limits)
    {
        std::scoped_lock held(GapOf().lock);
        GapOf().limits = limits;
    }
    void controller::motion::SetFreeFoot(bool on)
    {
        if (FreeFootFlag().exchange(on, std::memory_order_relaxed) == on) return;
        core::debug::SetValue("Character", "bFreeFoot", on ? "true" : "false");
        LOG_INFO("config: landing on the free foot is {}", on ? "on" : "off");
    }

    bool controller::motion::PlayerFeet(hky::locomotion::FeetPlaying& out)
    {
        if (!g_db.load(std::memory_order_acquire)) return false;
        CharacterMatch&  match = MatchOf(ch::move::kPlayerId);
        std::scoped_lock lock(match.shownLock);
        if (!match.shownDb || match.shown.clip < 0) return false;
        const Clip&  c   = match.shownDb->clips[static_cast<std::size_t>(match.shown.clip)];
        const double ago = std::chrono::duration<double>(Clock::now() - match.shownAt).count();
        if (!c.feet.Has() || ago > 0.25) return false;
        out.feet = &c.feet, out.dt = c.dt, out.loop = c.loopPeriod, out.end = c.End(), out.rate = match.shownRate;
        out.time = match.shown.time + ago * match.shownRate;
        if (c.loopPeriod > 0.0) out.time = std::fmod(out.time, c.loopPeriod);
        return true;
    }

    bool controller::motion::AskOf(RE::FormID actor, hky::locomotion::RootAsk& out)
    {
        if (!g_db.load(std::memory_order_acquire)) return false;
        CharacterMatch&  match = MatchOf(actor);
        std::scoped_lock lock(match.shownLock);
        if (!match.drawnDb || std::chrono::duration<double>(Clock::now() - match.shownAt).count() > 0.1) return false;
        out = match.ask;
        return true;
    }

    bool controller::motion::ContactsOf(RE::FormID actor, std::vector<ps::BoneDown>& out)
    {
        out.clear();
        if (!g_db.load(std::memory_order_acquire)) return false;
        CharacterMatch&  match = MatchOf(actor);
        std::scoped_lock lock(match.shownLock);
        if (!match.drawnDb || std::chrono::duration<double>(Clock::now() - match.shownAt).count() > 0.1) return false;
        out = match.contacts;
        return !out.empty();
    }

    bool controller::motion::BodyAskOf(RE::FormID actor, ps::BodyAsk& out)
    {
        if (!g_db.load(std::memory_order_acquire)) return false;
        CharacterMatch&  match = MatchOf(actor);
        std::scoped_lock lock(match.shownLock);
        if (!match.drawnDb || !match.body || std::chrono::duration<double>(Clock::now() - match.shownAt).count() > 0.1) return false;
        out = *match.body;
        return true;
    }

    bool controller::motion::SlopeAskOf(RE::FormID actor, ps::SlopeAsk& out)
    {
        if (!g_db.load(std::memory_order_acquire)) return false;
        CharacterMatch&  match = MatchOf(actor);
        std::scoped_lock lock(match.shownLock);
        if (!match.drawnDb || !match.slope || std::chrono::duration<double>(Clock::now() - match.shownAt).count() > 0.1) return false;
        out = *match.slope;
        return true;
    }

    std::string controller::motion::Describe()
    {
        if (!g_db.load(std::memory_order_acquire)) return "no database";
        CharacterMatch& match = MatchOf(ch::move::kPlayerId);
        Playback        p;
        const Database* db = nullptr;
        {
            std::scoped_lock lock(match.shownLock);
            p  = match.shown;
            db = match.shownDb;
        }
        if (!db || p.clip < 0) return "no clip chosen yet";
        const Clip&      c    = db->clips[p.clip];
        const Clock::rep at   = g_lastSwitch.load(std::memory_order_relaxed);
        const double     ago  = at ? std::chrono::duration<double>(Clock::now() - Clock::time_point(Clock::duration(at))).count() : -1.0;
        return std::format("clip {} '{}' ({}) frame {}, blend left {:.2f} s, last switch {:.2f} s ago", p.clip, c.name,
                           c.database >= 0 ? db->databases[c.database].name : std::string("no database"),
                           c.frames > 0 ? FrameOf(c, p.time) : 0, BlendRemaining(), ago);
    }


    void controller::motion::Publish(RE::FormID actor, const Query& q)
    {
        CharacterMatch&  match = MatchOf(actor);
        std::scoped_lock lock(match.queryLock);
        match.query      = q;
        match.queryValid = true;
        match.queryAt    = Clock::now();
    }

    void controller::motion::PublishNoQuery(RE::FormID actor)
    {
        CharacterMatch&  match = MatchOf(actor);
        std::scoped_lock lock(match.queryLock);
        match.queryValid = false;
    }

    namespace {

        /// @brief A channel that reads an object, and the one this character has there.
        struct Source {
            const ch::motion::SourceBind* bind = nullptr;
            ch::motion::Question*         question = nullptr;
        };

        /// @brief What `node`'s channels ask of this character, each from the object its source is bound to, filled for this frame.
        /// @param out the objects found, in the channels' order; a channel whose variable holds none is left out
        void ReadSources(const ::hkbContext& context, RE::Actor* actor, ch::motion::NodeBinds& binds, std::vector<Source>& out)
        {
            out.clear();
            for (ch::motion::SourceBind& b : binds.sources) {
                ch::motion::Question* q = ch::motion::QuestionOf(context, b.variable, b.at);
                if (!q) {
                    static std::atomic<int> warned{ 0 };
                    if (warned.fetch_add(1, std::memory_order_relaxed) < 8)
                        LOG_WARN("motion matching: '{}' holds no query object for {} yet - a CBPoseSearchQueryModifier in the character's graph has to be bound to it",
                                 b.variable, actor->GetName());
                    continue;
                }
                ch::motion::FillQuestion(actor, *q);
                out.push_back({ &b, q });
            }
        }

        /// @brief Puts the event `name` into the queue `context`'s node runs with, as a clip's trigger does.
        /// @note  Not Actor::NotifyAnimationGraph: that hands an event to the graph's nodes alone. What listens outside (footsteps, sounds) hears only what was
        ///        in the queue (BShkbAnimationGraph's drain of it, 0x140bb0460).
        /// @note  The queue holds external ids, which the character's root graph maps its own to.
        /// @return false when the root graph declares no such event
        bool Raise(const ::hkbContext& context, const char* name)
        {
            const ::hkbBehaviorGraph*           root  = context.m_character ? context.m_character->m_behaviorGraph : nullptr;
            const ::hkbBehaviorGraphData*       data  = root ? root->m_data.val() : nullptr;
            const ::hkbBehaviorGraphStringData* names = data ? data->m_stringData.val() : nullptr;
            ::hkbEventQueue*                    queue = context.m_character ? context.getEventQueue() : nullptr;
            if (!names || !queue) return false;
            int id = -1;
            for (int i = 0; i < names->m_eventNames.getSize() && id < 0; ++i)
                if (const char* n = names->m_eventNames[i].cString(); n && std::strcmp(n, name) == 0) id = i;
            if (id < 0) return false;
            if (const ::hkbSymbolIdMap* map = root->m_eventIdMap.val()) id = map->m_internalToExternalMap[id];
            queue->enqueue(::hkbEvent(id, nullptr, nullptr));
            return true;
        }

        /// @brief A foot that comes down is heard: the event a vanilla clip has at that moment, and everything after it (the boots, the ground, who hears it)
        ///        is the game's.
        void Footsteps(const ::hkbContext& context, RE::Actor* actor, MatchSlot& s, const std::vector<ps::BoneDown>& contacts, bool air, bool sprint, float dt)
        {
            std::array<std::optional<bool>, 2> down;
            for (const ps::BoneDown& b : contacts)
                for (std::size_t side = 0; side < 2; ++side)
                    if (b.bone >= 0 && b.bone == s.feet[side]) down[side] = b.down;
            const std::array<bool, 2> heard = s.steps.Step(down, air || actor->IsInMidair(), dt);
            for (std::size_t side = 0; side < 2; ++side) {
                if (!heard[side]) continue;
                const char* name  = sprint ? (side ? "FootSprintRight" : "FootSprintLeft") : (side ? "FootRight" : "FootLeft");
                const bool  asked = Raise(context, name);
                static std::atomic<int> said{ 0 };
                if (actor->IsPlayerRef() && said.fetch_add(1, std::memory_order_relaxed) < 6) LOG_INFO("footsteps: {}{}", name, asked ? "" : " is no event of her graph");
            }
            for (std::size_t side = 0; side < 2; ++side) {
                const auto stray = CB::feature::limbhold::TakeStray(context.m_character, s.feet[side]);
                const bool stays = stray && down[side].value_or(false) && !actor->IsInMidair();
                if (!s.scuffs[side].Step(stays, stays ? stray->moved : 0.0f, stays ? stray->turned : 0.0f, dt)) continue;
                const char* name  = side ? "FootScuffRight" : "FootScuffLeft";
                const bool  asked = Raise(context, name);
                static std::atomic<int> said{ 0 };
                if (actor->IsPlayerRef() && said.fetch_add(1, std::memory_order_relaxed) < 12)
                    LOG_INFO("footsteps: {}{}, it went {:.1f} units and {:.0f} degrees in the frame", name, asked ? "" : " is no event of her graph", stray->moved, stray->turned * 57.29578f);
            }
        }

        /// @brief The values asked for, into `given` (the channels' space, NaN where nothing is): each channel's part of its object, then what is
        ///        bound to a variable in its place; and each bound weight and blend into `weightValues` and `blends`.
        /// @note  By name, for this character: one channel or profile object serves every clone of the node.
        /// @param asking  whose path `s`'s request already asks with: its channels read that
        /// @param covers  she is drawn `offset` off the capsule: the places ahead are asked from there (AimFromDrawn)
        /// @return whether a contact is asked for
        bool ReadBinds(RE::Actor* actor, MatchSlot& s, const std::vector<Source>& sources, const ch::motion::Question* asking, bool covers,
                       const hky::locomotion::RootTravel& offset, float catchUp, std::vector<std::vector<float>>& given)
        {
            namespace F = hky::anim::features;
            constexpr float              kNone = std::numeric_limits<float>::quiet_NaN();
            constexpr float              kCap  = static_cast<float>(hky::anim::kContactCap);
            const Database&              db    = *s.db;
            const ch::motion::NodeBinds& binds = s.binds;
            bool                         asked = false;
            if (db.spaces.size() > 1) {
                if (given.size() < db.spaces.size()) given.resize(db.spaces.size());
                auto& out = given[1];
                out.assign(static_cast<std::size_t>(db.spaces[1].dims), kNone);
                const auto down = [&](const ps::ChannelSpan& span, float seconds) {
                    asked = true;
                    for (int e = 0; e < span.elements; ++e) out[span.first + e * span.width] = std::clamp(seconds, -kCap, kCap);
                };
                const auto spanOf = [&](int channel) { return channel >= 0 && channel < static_cast<int>(db.channels.size()) ? &db.channels[channel] : nullptr; };
                /// @note What plays is the pose the search goes on from. With nothing playing (it starts over: off a ledge, out of another state) it is the
                ///       one she was drawn in last.
                const bool starts = !s.matcher.Plays();
                for (const Source& from : sources) {
                    const ps::ChannelSpan* span = spanOf(from.bind->channel);
                    ch::motion::Question&  q    = *from.question;
                    if (!span) continue;
                    if (span->trajectory) {
                        if (&q == asking || !q.have) continue;
                        ps::QueryTrajectory path = q.path;
                        if (covers) ps::AimFromDrawn(path, offset, catchUp);
                        ps::GivePath(db, from.bind->channel, path, out);
                    } else if (span->contact) {
                        if (q.downAsked) down(*span, q.down);
                    } else if (const auto at = std::find_if(s.poses.begin(), s.poses.end(), [&](const ps::PoseChannel& c) { return c.channel == from.bind->channel; });
                               at != s.poses.end()) {
                        q.pose.Watch(s.rootBone, s.poseBones);
                        /// @note A part is asked with the rest of her, which its own clip does not show.
                        if ((starts || s.part) && q.wantsPose) ps::GivePose(db, *at, q.pose, out);
                    }
                }
                for (const ch::motion::ContactBind& b : binds.contacts) {
                    const ps::ChannelSpan* span = spanOf(b.channel);
                    RE::NiPoint3           p;
                    if (span && span->contact && ch::GetGraphPoint(actor, b.variable, p) && p.z > 0.0f) down(*span, p.x);
                }
                /// @note A curve asked for by the graph: the clips whose curve is nearest it are nearest. Unbound or unset, it asks nothing.
                for (const ch::motion::CurveBind& b : binds.curves) {
                    const ps::ChannelSpan* span = spanOf(b.channel);
                    if (float v = 0.0f; span && !span->trajectory && !span->contact && span->elements == 1 && ch::GetGraphFloat(actor, b.variable, v) && std::isfinite(v))
                        out[span->first] = v;
                }
                for (const ch::motion::SampleBind& b : binds.samples) {
                    const ps::ChannelSpan* span = spanOf(b.channel);
                    if (!span || !span->trajectory || b.sample >= span->elements) continue;
                    const int    dim = span->first + b.sample * span->width;
                    RE::NiPoint3 p;
                    if (!ch::GetGraphPoint(actor, b.variable, p)) continue;
                    if (b.pose) {
                        const float share = covers ? hky::locomotion::CoveredBy(b.time, catchUp) : 0.0f;
                        out[dim + F::kSamplePos] = p.x - offset.right * share, out[dim + F::kSamplePos + 1] = p.y - offset.ahead * share;
                        out[dim + F::kSampleFacing] = -std::sin(p.z), out[dim + F::kSampleFacing + 1] = std::cos(p.z);
                    } else {
                        /// @note The velocity, the height, then the velocity's direction, normalized as the rows are.
                        out[dim + F::kSampleVelocity] = p.x, out[dim + F::kSampleVelocity + 1] = p.y, out[dim + F::kSampleHeight] = p.z;
                        double dx = 0.0, dy = 0.0;
                        hky::anim::VelocityDirection(p.x, p.y, dx, dy);
                        out[dim + F::kSampleDirection]     = static_cast<float>(dx);
                        out[dim + F::kSampleDirection + 1] = static_cast<float>(dy);
                    }
                }
            }
            s.weightValues.resize(binds.weights.size());
            for (std::size_t p = 0; p < binds.weights.size(); ++p) {
                s.weightValues[p].assign(binds.weights[p].size(), kNone);
                for (std::size_t w = 0; w < binds.weights[p].size(); ++w)
                    if (float v = 0.0f; !binds.weights[p][w].empty() && ch::GetGraphFloat(actor, binds.weights[p][w], v)) s.weightValues[p][w] = v;
            }
            s.blends.assign(binds.blends.size(), kNone);
            for (std::size_t d = 0; d < binds.blends.size(); ++d)
                if (float v = 0.0f; !binds.blends[d].empty() && ch::GetGraphFloat(actor, binds.blends[d], v)) s.blends[d] = v;
            return asked;
        }

    }  // namespace

    void controller::motion::FillQuestion(RE::Actor* actor, Question& question)
    {
        CharacterMatch&     match = MatchOf(actor->GetFormID());
        const std::uint64_t frame = match.frame.load(std::memory_order_acquire);
        if (frame == question.frame) return;
        question.frame = frame;
        std::scoped_lock lock(match.queryLock);
        question.have      = question.wantsPath && HasQuery(match);
        question.downAsked = question.wantsContacts && match.downAsked;
        question.down      = match.down;
        if (question.have) question.path = match.query.samples, question.desiredX = match.query.desiredX, question.desiredY = match.query.desiredY;
    }

    void controller::motion::FreeHands(RE::Actor* actor, float seconds)
    {
        /// @brief Seconds before the hands are wanted that a sheathe is cut: they reach for the hold over the last of it.
        constexpr float kCutBefore = 0.3f, kGiveUp = 1.0f;
        if (!actor || !actor->AsActorState()->IsWeaponDrawn()) return;
        const bool      heard = platform::physics::GameGraph(actor).SendEvent("HandsFree");
        CharacterMatch& match = MatchOf(actor->GetFormID());
        const auto      at    = Clock::now() + std::chrono::duration_cast<Clock::duration>(std::chrono::duration<float>((std::max)(seconds - kCutBefore, 0.0f)));
        match.cutAt.store(at.time_since_epoch().count(), std::memory_order_relaxed);
        match.cutUntil.store((at + std::chrono::duration_cast<Clock::duration>(std::chrono::duration<float>(kGiveUp))).time_since_epoch().count(), std::memory_order_relaxed);
        LOG_INFO("hands: '{}' wants them free in {:.2f} s - HandsFree {}", actor->GetName(), seconds, heard ? "heard" : "NOT heard by the graph");
    }

    void controller::motion::ForgetNode(const void* node)
    {
        SlotTable&       t = Slots();
        std::scoped_lock held(t.lock);
        t.slots.erase(node);
    }

    namespace {
        /// @brief What of the events sent to her the node may still answer, nothing taken since. The first sent first.
        /// @note  The history calls one expired after kEventWait; one that waits for a clip to let it in is kept by `s.wait`.
        std::vector<ps::EventAsk> AsksOf(const RE::Actor* actor, MatchSlot& s)
        {
            std::vector<ps::EventAsk> out;
            if (s.hears.empty()) return out;
            constexpr float                  kNever = 1.0e6f;
            std::vector<ps::EventWait::Sent> sent;
            double                           clock = input::GameClock();
            float                            taken = kNever;
            input::ReadHistory(actor, [&](const hky::locomotion::ActionHistory& history, double now) {
                using Phase = hky::locomotion::HistoryPhase;
                clock       = now;
                for (const Hears& h : s.hears) taken = (std::min)(taken, history.Since(h.moment, Phase::Taken, now, kNever));
                hky::locomotion::HistoryEntry e;
                for (int i = 0; history.Newest(i, e) && now - e.time <= ps::kEventWait; ++i) {
                    const auto h = std::find_if(s.hears.begin(), s.hears.end(), [&](const Hears& x) { return x.moment == e.kind; });
                    if (e.phase != Phase::Asked || h == s.hears.end()) continue;
                    const float age = static_cast<float>(now - e.time);
                    if (taken <= age || history.Since(e.kind, Phase::Refused, now, kNever) <= age || history.Since(e.kind, Phase::Expired, now, kNever) <= age) continue;
                    sent.push_back({ static_cast<std::uint64_t>(e.time * 1.0e6) + 1, h->event, e.time });
                }
            });
            std::reverse(sent.begin(), sent.end());
            for (const ps::EventWait::Sent& e : s.wait.Open(sent, clock)) {
                /// @note Another of her nodes may have answered one that is kept here.
                if (taken <= static_cast<float>(clock - e.at)) continue;
                const auto   h = std::find_if(s.hears.begin(), s.hears.end(), [&](const Hears& x) { return x.event == e.event; });
                ps::EventAsk ask;
                ask.id     = e.id;
                ask.event  = e.event;
                ask.placed = !h->variable.empty();
                if (ask.placed) {
                    /// @note An event whose place cannot be read goes nowhere: she must not leap at where she stands.
                    hky::runtime::Float4 place;
                    if (!ch::GetGraphFloat4(actor, h->variable, place) || !std::isfinite(place.x) || !std::isfinite(place.y) || !std::isfinite(place.z)) continue;
                    ask.right = place.x, ask.ahead = place.y, ask.up = place.z, ask.turn = place.w;
                }
                out.push_back(ask);
            }
            return out;
        }
    }  // namespace

    int controller::motion::RunMatcher(const ::hkbContext& context, PoseSearchGenerator& node, float timestep, bool restart)
    {
        if (!On()) return -1;
        RE::Actor* actor = ActorOf(context.m_character);
        if (!actor) return -1;
        const std::shared_ptr<MatchSlot> held = SlotOf(&node, actor);
        MatchSlot&                       s    = *held;
        if (!s.db) {
            s.retry -= timestep;
            if (s.retry > 0.0f) return -1;
            s.retry = kDatabaseRetry;
            std::optional<ch::motion::NodeDescription> desc = node.Describe(context);
            if (!desc) {
                static std::atomic<bool> warned{ false };
                if (!warned.exchange(true)) LOG_WARN("motion matching: a CBPoseSearchGenerator clone has no template - it follows its selected index");
                return -1;
            }
            s.db = DatabaseFor(desc->spec, desc->rig);
            if (!s.db) return -1;
            s.binds      = std::move(desc->binds);
            for (const ps::EventChannel& e : s.db->events) {
                const auto known = std::find_if(kMoveEvents.begin(), kMoveEvents.end(), [&](const MoveEvent& m) { return e.name == m.name; });
                const auto bind  = std::find_if(s.binds.events.begin(), s.binds.events.end(), [&](const ch::motion::EventBind& b) { return desc->spec.channels[static_cast<std::size_t>(b.channel)].name == e.name; });
                if (const bool unknown = known == kMoveEvents.end(); unknown || (known->place && bind == s.binds.events.end())) {
                    LOG_WARN("motion matching: event channel '{}' hears nothing - {}", e.name, unknown ? "no event of that name is ever asked" : "its query is bound to no variable");
                    continue;
                }
                s.hears.push_back({ ps::EventNamed(*s.db, e.name), known->moment, bind == s.binds.events.end() ? std::string() : bind->variable });
            }
            s.poses      = ps::PoseChannelsOf(desc->spec, desc->rig);
            s.poseBones  = ps::BonesOf(s.poses);
            s.contacts   = ps::ContactChannelsOf(desc->spec, desc->rig);
            for (const ps::ContactChannel& c : s.contacts)
                for (const int bone : c.bones)
                    for (std::size_t side = 0; side < 2; ++side)
                        if (desc->rig.bones[static_cast<std::size_t>(bone)].name == (side ? "NPC R Foot [Rft ]" : "NPC L Foot [Lft ]")) s.feet[side] = bone;
            s.rootBone   = desc->spec.rootBone.empty() ? 0 : desc->rig.IndexOf(desc->spec.rootBone);
            s.speedBound = desc->speedBound;
            s.traversal  = desc->traversal;
            s.part       = desc->part;
            s.chooser    = desc->chooser;
            s.compiled   = desc->spec.haveChooser ? ps::CompileChooser(*s.db, desc->spec.rows, desc->spec.fallback, [](const std::string& m) {
                LOG_WARN("motion matching: {}", m);
            })
                                                  : ps::Chooser{};
            s.anyWeightBound = std::any_of(s.binds.blends.begin(), s.binds.blends.end(), [](const std::string& v) { return !v.empty(); }) ||
                               std::any_of(s.binds.weights.begin(), s.binds.weights.end(), [](const std::vector<std::string>& p) {
                                   return std::any_of(p.begin(), p.end(), [](const std::string& v) { return !v.empty(); });
                               });
            WarnRetiredKeys();
            s.matcher.Restart();
            static std::atomic<int> searchers{ 0 };
            if (searchers.fetch_add(1, std::memory_order_relaxed) < 32)
                LOG_INFO("motion matching: '{}' searches {} child(ren) of a database built for its own data", actor->GetName(), s.db->clips.size());
        }
        const Database& db       = *s.db;
        const bool      isPlayer = actor == RE::PlayerCharacter::GetSingleton();
        if (isPlayer && !s.part) g_db.store(&db, std::memory_order_release);
        /// @note Which of the character's nodes run, for the frame hook's JustTraversed.
        if (!s.part) {
            CharacterMatch& ran = MatchOf(actor->GetFormID());
            (s.traversal ? ran.traversalAt : ran.matchingAt).store(Clock::now().time_since_epoch().count(), std::memory_order_relaxed);
        }
        /// @note An activation carries on the character's playback when one of its nodes (another, or this one) ran within
        ///       kHandoffWindow over the same database: the clip, its time and the search's clock go on, so the node shows what
        ///       was on screen. A restart has no pose to continue, and its first search may pick any frame of any clip the
        ///       chooser allows (a crouch transition from the idles).
        bool carried = false;
        if (restart) {
            s.activatedAt = Clock::now();
            std::shared_ptr<MatchSlot> last;
            Clock::time_point          lastAt{};
            {
                CharacterMatch&  match = MatchOf(actor->GetFormID());
                std::scoped_lock lock(match.handoffLock);
                last = match.lastSlot, lastAt = match.lastAt;
            }
            const double since = std::chrono::duration<double>(Clock::now() - lastAt).count();
            if (!s.part && last && last->db == s.db && last->playingClip >= 0 && since <= kHandoffWindow) {
                if (last.get() != &s) HandOver(*last, s);
                carried = true;
            } else {
                s.matcher.Restart();
                s.wait.Forget();
                s.fromFor = 0.0f;
                s.steps.Clear();
            }
            s.live = -1;
            s.running = -1;
            static std::atomic<int> handoffs{ 0 };
            if (isPlayer && handoffs.fetch_add(1, std::memory_order_relaxed) < 200)
                LOG_INFO("motion matching: node {} activates - {}", static_cast<const void*>(&node),
                         carried ? std::format("carries on clip {} at {:.3f} s from node {} ({:.3f} s ago)", s.playingClip, s.playingTime,
                                               last.get() == &s ? "itself" : "another", since)
                         : last  ? std::format("restarts (the last node ran {:.3f} s ago{})", since, last->db != s.db ? " over another database" : "")
                                 : std::string("restarts (no node ran before)"));
        }
        CB_ZONE(zone, "MM node");
        if (const std::uint32_t generation = core::debug::Generation(); restart || s.graphVariables != generation) {
            s.graphVariables = generation;
            ApplyGraphVariables(actor);
        }

        /// @note Everything the node asks of the character arrives as the graph's variables, which whoever drives it set.
        Inputs in = InitialInputs();
        ReadInputs(actor, in);
        /// @note GASP's rule: while a Pivots database plays, nothing is starting and no spin transition is due.
        if (s.playingClip >= 0 && s.playingClip < static_cast<int>(db.clips.size())) {
            const int playing = db.clips[s.playingClip].database;
            if (playing >= 0 && db.databases[playing].pivots) in[kIsStarting] = 0, in[kShouldSpinTransition] = 0;
        }
        const bool       inputsChanged = ps::InputsInterrupt(s.before, in);
        s.before                       = in;
        ps::MatchRequest request;
        /// @note A graph just activated may hold its declared 0.
        static const RE::BSFixedString rateName("MM_PlayRate");
        if (float rate = 0.0f; ch::GetGraphFloat(actor, rateName, rate) && rate > 0.0f) request.rate = rate;
        /// @note The search as a whole (its gates, when it is forced, what the rate covers) asks with the first path a channel reads.
        std::vector<Source> sources;
        ReadSources(context, actor, s.binds, sources);
        const Question* asking = nullptr;
        for (const Source& from : sources)
            if (const int channel = from.bind->channel; !asking && channel < static_cast<int>(db.channels.size()) && db.channels[channel].trajectory && from.question->have)
                asking = from.question;
        if (asking) request.samples = asking->path, request.desiredX = asking->desiredX, request.desiredY = asking->desiredY, request.haveQuery = node.m_haveQuery;
        /// @note The search and the rate cover the drawn root's offset first (features/Root Offset): a clip that goes further makes it good
        ///       without a foot sliding. In the air the arc is physics', and a traversal's clip carries the body itself.
        const float                 catchUp = std::isfinite(node.m_rootCatchUp) && node.m_rootCatchUp > 0.0f ? std::clamp(node.m_rootCatchUp, 0.05f, 5.0f) : hky::locomotion::kRootCatchUp;
        hky::locomotion::RootTravel offset;
        const bool covers = !s.traversal && !s.part && in[kMovementMode] != 1 && request.haveQuery && rootoffset::OffsetOf(context.m_character, offset);
        if (covers) ps::AimFromDrawn(request.samples, offset, catchUp);
        const bool landing = ReadBinds(actor, s, sources, asking, covers, offset, catchUp, request.given);
        /// @note A node asked by its bound channels alone (curves, contacts: no path of hers) has a question all the same. Without one it never
        ///       searched, and held its first child's first frame (the wall runs, 2026-12-19).
        if (!asking && !s.part)
            request.haveQuery = node.m_haveQuery && request.given.size() > 1 && std::any_of(request.given[1].begin(), request.given[1].end(), [](float v) { return std::isfinite(v); });
        /// @note She comes down on the foot that is free: which one pushed her off is told by what plays, for as long as a clip says.
        if (std::any_of(db.channels.begin(), db.channels.end(), [](const ps::ChannelSpan& c) { return c.contact; })) {
            /// @note But not once she is coming down: what plays then is the landing itself.
            if (const int down = in[kMovementMode] == 1 || !landing ? ps::LastDown(db, s.playingClip, s.playingTime) : -1; down >= 0) s.pushed = down;
            ps::LandFree(db, s.pushed, request.given);
        }
        if (s.anyWeightBound) ps::WeightsFor(db, s.weightValues, s.blends, request.weights);
        /// @note The traversal driver writes the measured ledge distance before it raises the traversal; 0 or less is none.
        ///       The node's field when bound, else the variable by name (a graph that binds none).
        if (node.m_ledgeDistance > 0.0f) request.ledgeDistance = node.m_ledgeDistance;
        else if (float ledge = 0.0f; s.traversal && ch::GetGraphFloat(actor, ps::kLedgeDistanceVariable, ledge) && ledge > 0.0f) request.ledgeDistance = ledge;
        /// @note Her path as it is, not aimed from the drawn root: what that adds comes after (CoveringRate).
        /// @note A move an event started goes at its own pace: neither her path nor her speed is what it is for.
        const bool moving = s.matcher.Move().id != 0;
        if (moving) request.rate = s.matcher.Move().RateAt(s.playingTime);
        if (s.speedBound && !moving)
            request.rate = asking ? ps::PathRate(db, s.playingClip, s.playingTime, asking->path, s.rate, s.rateVelocity, timestep)
                                  : ps::NodeRate(db, s.playingClip, s.playingTime, node.m_speed, s.rate, s.rateVelocity, timestep);
        if (s.part) {
            request.haveQuery = node.m_haveQuery && request.given.size() > 1 && std::any_of(request.given[1].begin(), request.given[1].end(), [](float v) { return std::isfinite(v); });
            /// @note A phase (a weapon drawn) goes at the animator's pace: her steps have no say in it.
            const bool phase  = s.playingClip >= 0 && db.clips[static_cast<std::size_t>(s.playingClip)].database >= 0 &&
                                !db.databases[static_cast<std::size_t>(db.clips[static_cast<std::size_t>(s.playingClip)].database)].phase.empty();
            if (!moving) request.rate = s.playingClip >= 0 && request.haveQuery && !phase ? s.keep.speed : 1.0f;
        }
        if (covers && !moving) {
            const auto& now = request.samples[static_cast<std::size_t>(hky::anim::features::kNow)];
            request.rate    = ps::CoveringRate(db, s.playingClip, s.playingTime, request.rate, hky::locomotion::CoverSpeed(offset, now.vx, now.vy, catchUp));
        }
        /// @note A part's databases go by what she holds and does, which the body's inputs do not have.
        request.inputsChanged = s.part ? request.active != s.lastActive : inputsChanged;
        request.stance        = in[kStance];
        request.gait          = in[kGait];
        request.pivoting      = in[kIsPivoting] == 1;
        request.airborne      = in[kMovementMode] == 1;
        request.reselectTime  = ReselectTimeOf(node);
        request.rules         = RulesOf(node);
        if (isPlayer && !s.part) g_searchInterval.store(static_cast<float>(request.rules.searchInterval), std::memory_order_relaxed);
        const InputVariables                     worked(in);
        const platform::relay::BehaviorVariables vars(context, &worked);
        s.ctx.Reset(actor);
        s.ctx.variables = &vars;
        /// @note The chooser's rows are its conditions, asked as Havok asks a transition's (hkbCondition::isTrue); a null
        ///       one holds. Without a chooser every database is searched.
        if (s.chooser && s.compiled.have) {
            s.holds.assign(static_cast<std::size_t>(s.chooser->m_rows.getSize()), 0);
            for (int r = 0; r < s.chooser->m_rows.getSize(); ++r) {
                ::hkbCondition* condition = s.chooser->m_rows[r].m_condition;
                s.holds[static_cast<std::size_t>(r)] = !condition || condition->isTrue(context);
            }
            request.active = ps::Choose(db, s.compiled, s.holds);
        } else {
            request.active = ps::Choose(db, ps::Chooser{}, {});
        }
        request.biases  = ps::EvaluateBiases(db, s.ctx);

        /// @note A live child goes before any search, and the search after it goes on from her pose as drawn: the matcher has started over, so every channel
        ///       that measures bones asks with them (ReadBinds). It is left a blend's length before its clip runs out.
        int live = ps::LiveChild(db, request.active, s.liveDone);
        if (live >= 0 && live == s.live) {
            constexpr float kSettled = 0.1f;   ///< seconds in which its clips are there and have a time
            s.liveFor += timestep;
            if (s.liveFor > kSettled && node.LiveLeft(context, live) <= (std::max)(node.m_blendTimeGround, 0.0f)) s.liveDone = db.clips[static_cast<std::size_t>(live)].database, live = -1;
        }
        node.PublishLive(context, s.binds, live >= 0);
        if (live >= 0) {
            if (live != s.live) {
                const float trunk = std::isfinite(node.m_blendTimeTrunk) && node.m_blendTimeTrunk > node.m_blendTimeGround ? node.m_blendTimeTrunk : 0.0f;
                node.BlendNext(SituationBlendTime(node, false, false, 0.0f), false, trunk);
                s.matcher.Restart();
                s.running = -1;
                s.live = live, s.liveFor = 0.0f, s.playingClip = -1, s.playingTime = 0.0, s.fromFor = 0.0f;
                static std::atomic<int> said{ 0 };
                if (isPlayer && said.fetch_add(1, std::memory_order_relaxed) < 40)
                    LOG_INFO("motion matching: child {} of '{}' plays by itself", live, db.databases[static_cast<std::size_t>(db.clips[static_cast<std::size_t>(live)].database)].name);
            }
            if (s.part) return live;
            CharacterMatch&           match = MatchOf(actor->GetFormID());
            std::vector<ps::BoneDown> steps;
            {
                std::scoped_lock lock(match.shownLock);
                if (Owns(match, s)) {
                    match.shown = { -1, 0.0 };
                    match.shownDb = &db;
                    match.shownAt = Clock::now(), match.shownRate = 1.0f, match.shownSince = s.activatedAt, match.shownTraversal = s.traversal;
                }
                match.drawn   = { -1, 0.0 };
                match.drawnDb = &db;
                match.ask = { std::nullopt, catchUp, false };
                match.body.reset();
                match.slope.reset();
                match.contacts.clear();
                for (const Source& from : sources)
                    if (from.question->wantsPose) {
                        const auto& now = request.samples[static_cast<std::size_t>(hky::anim::features::kNow)];
                        ps::BonesDown(from.question->pose, s.contacts, now.vx, now.vy, match.contacts);
                        break;
                    }
                steps = match.contacts;
            }
            Footsteps(context, actor, s, steps, in[kMovementMode] == 1, in[kGait] == 2, timestep);
            std::scoped_lock lock(match.handoffLock);
            match.lastSlot = held, match.lastAt = Clock::now();
            return live;
        }
        if (std::exchange(s.live, -1) >= 0 && isPlayer) {
            static std::atomic<int> said{ 0 };
            if (said.fetch_add(1, std::memory_order_relaxed) < 40) LOG_INFO("motion matching: and the search goes on after {:.1f} s ({})", s.liveFor, s.liveDone >= 0 ? "it ran out" : "it was let go of");
        }

        const int    wasClip = s.playingClip;
        [[maybe_unused]] const double wasTime = s.playingTime;   ///< the profiler's alone
        /// @note The clip runs by itself, and it says where it is. One that did not run as it was told (reset, frozen, its animation not there) goes by the
        ///       search's clock and is started again.
        bool ranOn = false;
        if (s.running >= 0 && s.running < static_cast<int>(db.clips.size()))
            if (const std::optional<double> at = node.PlayedTo(context, s.running)) {
                ranOn = ps::RanOn(db.clips[static_cast<std::size_t>(s.running)], s.run, *at, timestep);
                if (ranOn) request.playedTo = *at;
                TellOrder(s, *at, timestep, ranOn);
            }
        request.asks = AsksOf(actor, s);
        /// @note The clips' questions. No history of her own yet: History knows what this node itself played (MatchRequest::pass).
        request.pass = &s.ctx;
        if (!request.asks.empty()) request.gap = ch::motion::GapLimits();
        if (ch::GroundNote note; isPlayer && !s.part && ch::takeoff::Pending())
            if (const auto* cc = actor->GetCharController(); cc && ch::PublishedGroundNote(*reinterpret_cast<const ::bhkCharacterController*>(cc), note)) request.pushOffIn = note.jumpIn;
        ps::MatchStep step = s.matcher.Update(db, request, timestep);
        s.wait.Heard(step);
        if (const ps::EventAnswer& t = step.taken; t.id) {
            const auto h = std::find_if(s.hears.begin(), s.hears.end(), [&](const Hears& x) { return x.event == t.event; });
            if (h != s.hears.end()) input::RecordFor(actor, h->moment, hky::locomotion::HistoryPhase::Taken, t.clip);
            if (!t.placed) {
                if (LogBudget())
                    LOG_INFO("motion matching: '{}' of {} -> clip {} '{}' from {:.2f} s to {:.2f} s", db.events[static_cast<std::size_t>(t.event)].name, actor->GetName(), t.clip,
                             db.clips[static_cast<std::size_t>(t.clip)].name, t.from, t.over);
            } else if (LogBudget())
                LOG_INFO("motion matching: '{}' of {} -> clip {} '{}' from {:.2f} s to {:.2f} s, ends {:.0f} short (right {:.0f}, ahead {:.0f}, up {:.0f}, turn {:.0f} deg)",
                         db.events[static_cast<std::size_t>(t.event)].name, actor->GetName(), t.clip, db.clips[static_cast<std::size_t>(t.clip)].name, t.from, t.over, t.gap, t.miss.right,
                         t.miss.ahead, t.miss.up, t.miss.turn * 57.29578f);
            if (t.placed && t.fit.Shows(request.gap)) {
                static std::atomic<int> missing{ 0 };
                if (missing.fetch_add(1, std::memory_order_relaxed) < 200)
                    LOG_INFO("motion matching: no clip fits '{}' to {:.0f} right, {:.0f} ahead, {:.0f} up. The nearest, '{}', is carried {:.0f} off its way, turned {:.0f} deg, at x{:.2f} of its speed",
                             db.events[static_cast<std::size_t>(t.event)].name, t.place.right, t.place.ahead, t.place.up, db.clips[static_cast<std::size_t>(t.clip)].name, t.fit.gap,
                             t.fit.bend * 57.29578f, t.fit.speed);
            }
        }
        /// @note What it plays from now: a move taken on this update has its pace at once, and one that is over none.
        if (s.matcher.Move().id != 0) request.rate = s.matcher.Move().RateAt(step.nextTime);
        else if (moving && !s.part) request.rate = 1.0f;
        /// @note The wall node's every step, for the player, while its clips do not show in game (2026-12-19): asked or not, searched or not,
        ///       what won, what plays, and the curves it was given. Temporary.
        if (isPlayer && std::any_of(db.databases.begin(), db.databases.end(), [](const ps::PoseDatabase& d) { return d.name == "WR_Run"; })) {
            static std::atomic<int> told{ 0 };
            if (told.fetch_add(1, std::memory_order_relaxed) < 400) {
                std::string curves;
                if (request.given.size() > 1)
                    for (std::size_t c = 0; c < db.channels.size(); ++c)
                        if (db.channels[c].elements == 1 && !db.channels[c].trajectory && !db.channels[c].contact)
                            curves += std::format(" {}={:.2f}", db.channels[c].name, request.given[1][static_cast<std::size_t>(db.channels[c].first)]);
                LOG_INFO("wall search: asked {} airborne {} searched {} wins {} switched {} plays clip {} at {:.2f} s (was {} at {:.2f}), rate {:.2f};{}", request.haveQuery,
                         request.airborne, step.searched, step.searched && step.result.wins, step.switched, step.nextClip, step.nextTime, step.clip, step.time, request.rate,
                         curves);
            }
        }
        s.playingClip            = step.clip;
        s.playingTime            = step.time;
        if (s.part) {
            /// @note A sheathe cut short (FreeHands): what it had still to raise comes now, its end with it, so the game and the graph go on as after a whole one.
            CharacterMatch&  hands = MatchOf(actor->GetFormID());
            const Clock::rep cut   = hands.cutAt.load(std::memory_order_relaxed);
            if (cut != 0 && Clock::now().time_since_epoch().count() >= cut) {
                const bool sheathes = step.nextClip >= 0 && db.clips[static_cast<std::size_t>(step.nextClip)].database >= 0 &&
                                      db.databases[static_cast<std::size_t>(db.clips[static_cast<std::size_t>(step.nextClip)].database)].endEvent == "Unequip_Out";
                if (sheathes) {
                    const ps::PoseDatabase&  d     = db.databases[static_cast<std::size_t>(db.clips[static_cast<std::size_t>(step.nextClip)].database)];
                    std::vector<std::string> rest  = node.EventsBetween(context, step.nextClip, step.nextTime, s.matcher.PhaseTo());
                    std::string              said;
                    for (const std::string& e : rest) said += (Raise(context, e.c_str()) ? " " : " (unheard) ") + e;
                    Raise(context, d.endEvent.c_str());
                    LOG_INFO("hands: '{}' cut short at {:.2f} s of {:.2f} - raised{} {}", d.name, step.nextTime, s.matcher.PhaseTo(), said, d.endEvent);
                    hands.cutAt.store(0, std::memory_order_relaxed);
                } else if (Clock::now().time_since_epoch().count() >= hands.cutUntil.load(std::memory_order_relaxed)) {
                    hands.cutAt.store(0, std::memory_order_relaxed);
                    LOG_INFO("hands: no sheathe to cut short");
                }
            }
            const bool inPhase = step.nextClip >= 0 && db.clips[static_cast<std::size_t>(step.nextClip)].database >= 0 &&
                                 !db.databases[static_cast<std::size_t>(db.clips[static_cast<std::size_t>(step.nextClip)].database)].phase.empty();
            if (inPhase) s.keep = {}, request.rate = 1.0f;
            /// @note A strike goes at its own pace: in time with her legs it would run at anything from a quarter to three times that.
            else if (s.matcher.Move().id != 0) s.keep = {};
            else if (step.switched) s.keep = {};
            else if (step.nextClip >= 0 && request.haveQuery) {
                ps::Query q;
                q.active = request.active, q.given = request.given, q.weights = request.weights, q.biases = request.biases;
                q.currentClip = step.nextClip, q.currentTime = step.nextTime;
                request.rate  = s.keep.Step(db, q, step.nextClip, step.nextTime, timestep);
            }
        }
        /// @note Every node's, not a part's alone: a whole-body clip done once (a pickup) held its last pose, its end never said.
        if (step.phaseEnded && step.clip >= 0) {
            const ps::PoseDatabase& ended = db.databases[static_cast<std::size_t>(db.clips[static_cast<std::size_t>(step.clip)].database)];
            const bool              heard = !ended.endEvent.empty() && Raise(context, ended.endEvent.c_str());
            static std::atomic<int> said{ 0 };
            if ((isPlayer || !heard) && said.fetch_add(1, std::memory_order_relaxed) < 100)
                LOG_INFO("motion matching: '{}' is through with clip {} at {:.2f} s - {} {}", ended.name, step.clip, step.time, ended.endEvent,
                         ended.endEvent.empty() ? "nothing to raise" : heard ? "raised" : "is no event of the root graph");
        }
        if (isPlayer && !s.part && ::CB::platform::profile::On()) {
            CB_PLOT("MM index", step.nextClip);
            CB_PLOT("MM time", step.nextTime);
            if (step.switched || step.nextClip != wasClip)
                CB_MESSAGE("MM pick clip {} at {:.3f} s -> clip {} at {:.3f} s ({}, cost {:.2f}, was {:.2f}; last update played clip {} at {:.3f} s; "
                           "dt {:.4f}{}) node {}",
                           step.clip, step.time, step.nextClip, step.nextTime, step.switched ? step.trigger : "no search",
                           step.searched ? step.result.best : std::numeric_limits<float>::quiet_NaN(),
                           step.searched ? step.result.playing : std::numeric_limits<float>::quiet_NaN(), wasClip, wasTime, timestep,
                           restart ? ", restarted by activate" : "", static_cast<const void*>(&node));
        }
        /// @note The wind-up launches once the clip switched to for it (a search made with the chooser airborne) reaches
        ///       its takeoff; a clip that never takes off (an in-air one) launches at once, since waiting shows nothing.
        /// @note The clip asked is the one the graph shows next (nextClip): on the update that switches, `clip` is still the one
        ///       she leaves, and an idle or a walk never takes off, which launched her two frames into every wind-up.
        if (isPlayer && !s.part) {
            const std::uint32_t gen = ch::takeoff::Generation();
            if (in[kMovementMode] != 1) s.airbornePick = false;
            else if (step.switched) s.airbornePick = true, s.windupFrom = step.nextTime;
            if (gen == 0) s.windupClipGen = 0;
            else if (step.switched && in[kMovementMode] == 1) s.windupClipGen = gen;
            /// @note The chooser may be airborne before the wind-up starts (a hang that is busy), its jump picked already: with nothing left to
            ///       switch to, that pick is the wind-up's. Only while its takeoff is ahead: any other is about to be left.
            else if (s.windupClipGen != gen && s.airbornePick && step.nextClip >= 0 && step.nextClip < static_cast<int>(db.clips.size()) &&
                     step.nextTime < db.clips[step.nextClip].takeoff)
                s.windupClipGen = gen;
            if (gen != 0 && s.windupClipGen == gen && step.nextClip >= 0 && step.nextClip < static_cast<int>(db.clips.size())) {
                const Clip& c = db.clips[step.nextClip];
                if (c.takeoff < 0.0f || step.nextTime >= c.takeoff) {
                    if (!ch::takeoff::IsReady())
                        LOG_INFO("jump start: '{}' entered at {:.2f} s, takes off at {:.2f} s{}", c.name, s.windupFrom, c.takeoff, s.windupFrom >= c.takeoff ? ": no wind-up of its own is left" : "");
                    ch::takeoff::Ready(gen);
                }
                /// @note One frame less: the clip shows this speed in the next.
                else if (request.pushOffIn >= 0.0f) request.rate = ps::PushOffRate(c, step.nextTime, request.pushOffIn - timestep);
            }
        }
        /// @note Every switch hands the blend its time, as GASP's Get_MMBlendTime picks it at the search; a new child blends
        ///       by itself, a new time in the same one has to be told.
        s.fromTime += static_cast<double>(timestep) * request.rate, s.fromFor -= timestep;
        if (step.switched) {
            const float blend = SituationBlendTime(node, in[kMovementMode] == 1, in[kJustLandedLight] || in[kJustLandedHeavy], VerticalSpeed(actor));
            /// @note Her trunk takes longer, but not into a jump or a landing: those are quick because they have to be.
            const bool  grounded = in[kMovementMode] != 1 && !in[kJustLandedLight] && !in[kJustLandedHeavy];
            const float trunk    = grounded && std::isfinite(node.m_blendTimeTrunk) && node.m_blendTimeTrunk > blend ? node.m_blendTimeTrunk : 0.0f;
            node.BlendNext(blend, step.clip >= 0 && step.nextClip == step.clip, trunk);
            s.fromClip = step.clip, s.fromTime = step.time, s.fromFor = 0.5f * blend;
        }

        if (request.active != s.lastActive) {
            static std::atomic<int> changes{ 0 };
            /// @note The log's lines are the player's: every NPC's would spend them all.
            if (isPlayer && changes.fetch_add(1, std::memory_order_relaxed) < 300) {
                const int playing = step.clip >= 0 ? db.clips[step.clip].database : -1;
                LOG_INFO("motion matching: searching {} ({}){}", ActiveNames(db, request.active), InputsText(in),
                         step.searched && std::string_view(step.trigger) == "interrupt" && playing >= 0
                             ? std::format(" - interrupts '{}'", db.databases[playing].name)
                             : std::string());
            }
            s.lastActive = request.active;
        }

        const auto report = [&] {
            const ps::SearchResult& r = step.result;
            CB_PLOT("MM search ms", step.searchMs);
            {
                std::scoped_lock lock(g_costs.lock);
                if (r.bestRow >= 0 && g_costs.winning.size() < kCostLogCap) g_costs.winning.push_back(r.best);
                if (r.playingRow >= 0 && g_costs.playing.size() < kCostLogCap) g_costs.playing.push_back(r.playing);
            }
            static std::atomic<int> switches{ 0 };
            if (step.switched) {
                const Clip& c      = db.clips[step.nextClip];
                const char* dbName = c.database >= 0 ? db.databases[c.database].name.c_str() : "-";
                const int   frame  = r.bestRow - c.first;
                const int   count  = switches.fetch_add(1, std::memory_order_relaxed) + 1;
                if (isPlayer && !s.part) g_lastSwitch.store(Clock::now().time_since_epoch().count(), std::memory_order_relaxed);
                CB_PLOT("MM switches", count);
                CB_MESSAGE("MM -> clip {} '{}' [{}] frame {} ({}, cost {:.2f}, was {:.2f})", step.nextClip, c.name, dbName, frame, step.trigger,
                           r.best, r.playing);
                static constexpr const char* kGaits[3] = { "walk", "run", "sprint" };
                static constexpr const char* kFrameGaits[4] = { "none", "walk", "run", "sprint" };
                if (LogBudget())
                    /// @note Which node switched, from what it played and over what timestep. An actor has one node per
                    ///       template: the PoseSearchBFR references share one graph and one clone (kHandoffWindow), so a second
                    ///       pointer here is the traversal node or a rebuilt graph.
                    LOG_INFO("motion matching: -> clip {} '{}' [{}] in '{}' frame {} x{:.2f} (cost {:.2f}, was {:.2f}; {}; gait {} / frame {}; "
                             "{} of {} rows in {:.2f} ms; node {} played clip {} at {:.3f} s, dt {:.4f})",
                             step.nextClip, c.name, c.tags.Text(), dbName, frame, request.rate, r.best, r.playing, step.trigger, kGaits[std::clamp(in[kGait], 0, 2)],
                             kFrameGaits[db.rowGait[r.bestRow] & 3], r.searched, db.clipOf.size(), step.searchMs, static_cast<const void*>(&node),
                             step.clip, step.time, timestep);
            }
            if (!isPlayer || s.part || !ch::hud::On()) return;
            ch::hud::Matching h;
            const int   bestRow = step.switched ? r.bestRow : r.playingRow;
            const float best    = step.switched ? r.best : r.playing;
            const int   shown   = bestRow >= 0 ? db.clipOf[bestRow] : -1;
            if (shown >= 0) {
                const Clip&        c     = db.clips[shown];
                const auto         slash = c.name.find_last_of('\\');
                const std::string  stem  = slash == std::string::npos ? c.name : c.name.substr(slash + 1);
                std::snprintf(h.clip, sizeof(h.clip), "%s", stem.c_str());
                std::snprintf(h.database, sizeof(h.database), "%s", c.database >= 0 ? db.databases[c.database].name.c_str() : "-");
                h.frame = bestRow - c.first;
            }
            std::snprintf(h.active, sizeof(h.active), "%s", ActiveNames(db, step.searchedActive).c_str());
            std::snprintf(h.chooser, sizeof(h.chooser), "%s", InputsText(in).c_str());
            h.cost     = best;
            h.searchMs = step.searchMs;
            h.switches = switches.load(std::memory_order_relaxed);
            h.rate     = request.rate;
            h.blend    = BlendRemaining();
            ch::hud::Publish(h);
        };
        if (s.part && step.switched) talking::Picked(*actor, node.m_name.cString(), db, step);
        if (step.searched && isPlayer) report();
        /// @note A move that begins in the clip she is in already shows at once: nothing is switched.
        if (step.taken.id && !step.switched) s.play = ++g_plays;
        const std::uint32_t showing = s.play;
        if (step.switched) s.play = ++g_plays;
        /// @brief Whether `clip` carries her body, as a step's does: its travel is hers, and nothing is made good or held against it.
        const auto carries = [&](int clip) { return s.traversal || (s.matcher.Move().id != 0 && s.matcher.Move().clip == clip); };
        if (isPlayer && !s.traversal && !s.part) ch::feet::Played(catchUp, step.switched);

        std::vector<ps::BoneDown> steps;
        if (!s.part) {
            CharacterMatch&  match = MatchOf(actor->GetFormID());
            std::scoped_lock lock(match.shownLock);
            const bool owns = Owns(match, s);
            if (owns) match.shown = { step.clip, step.time }, match.shownDb = &db, match.shownSince = s.activatedAt, match.shownTraversal = carries(step.clip), match.shownPlay = showing;
            /// @note The traversal's step states (traversal-hfw.md P1.4): which state's search picks what, for whom, each time it changes.
            if (const char* name = node.m_name.cString(); owns && name && (std::strncmp(name, "TR_Step", 7) == 0 || std::strcmp(name, "TR_OnCatch") == 0) && step.clip >= 0 &&
                                                          (match.stepNode != name || match.stepClip != step.clip)) {
                static std::atomic<int> told{ 0 };
                match.stepNode = name, match.stepClip = step.clip;
                if (told.fetch_add(1, std::memory_order_relaxed) < 400)
                    LOG_INFO("motion matching: '{}' plays '{}' for {}", name, db.clips[static_cast<std::size_t>(step.clip)].name, actor->GetName());
            }
            if (owns) match.shownAt = Clock::now(), match.shownRate = request.rate;
            match.ask = { std::nullopt, catchUp, false };
            if (step.nextClip >= 0 && !carries(step.nextClip)) {
                const Clip&  c    = db.clips[static_cast<std::size_t>(step.nextClip)];
                const double to   = step.nextTime;
                /// @note From where it was drawn last when the same clip plays on; else by the clock: a cut to another frame is no travel.
                double       from = to - static_cast<double>(timestep) * request.rate;
                if (match.drawnDb == &db && match.drawn.clip == step.nextClip && !step.switched) {
                    double on = to - match.drawn.time;
                    if (c.loopPeriod > 0.0 && on < 0.0) on += c.loopPeriod;
                    if (on >= 0.0 && on < 0.25) from = match.drawn.time;
                }
                if (from < 0.0) from = c.loopPeriod > 0.0 ? from + c.loopPeriod : 0.0;
                match.ask.travel = ps::ClipTravel(c, from, to);
                match.ask.feetUp = ps::FeetUp(c, to);
            }
            match.drawn   = { step.nextClip, step.nextTime };
            match.drawnDb = &db;
            match.body.reset();
            match.slope.reset();
            if (asking && !carries(step.nextClip)) {
                if (in[kMovementMode] == 0 && in[kStance] == 0) {
                    const auto& now = asking->path[static_cast<std::size_t>(hky::anim::features::kNow)];
                    match.slope     = ps::SlopeAsk{ ps::GradeOf(asking->path), std::hypot(now.vx, now.vy), ps::StrideAt(db.clips[static_cast<std::size_t>(step.nextClip)], step.nextTime) };
                }
                match.body = ps::AskBody(db, step.nextClip, step.nextTime, asking->path);
                ch::move::Snapshot moves;
                match.body->aims = ch::move::Current(actor->GetFormID(), moves) && moves.input.mode == ch::move::Mode::Strafe;
            }
            if (carries(step.nextClip)) match.contacts.clear();
            else if (s.fromFor > 0.0f && s.fromClip >= 0) ps::BonesDown(db, s.contacts, s.fromClip, s.fromTime, match.contacts);
            else ps::BonesDown(db, s.contacts, step.nextClip, step.nextTime, match.contacts);
            steps = match.contacts;
        }
        if (!s.part) {
            Footsteps(context, actor, s, steps, in[kMovementMode] == 1, in[kGait] == 2, timestep);
            CharacterMatch&  match = MatchOf(actor->GetFormID());
            std::scoped_lock lock(match.handoffLock);
            match.lastSlot = held;
            match.lastAt   = Clock::now();
        }
        if (step.nextClip < 0) return -1;
        /// @note The node plays its pick on its child's clone itself, this frame (PlayPick), and publishes it through its
        ///       outputs; nothing round-trips through a variable.
        ps::ClipPlay play{ step.nextTime, request.rate, step.switched || !ranOn || step.nextClip != s.running };
        /// @note Distance matching: a clip of a Stops or Pivots database plays by the movement model's predicted distance
        ///       to its stop or turn, then (past a pivot's turn) by the distance moved; never backwards, and by the clock
        ///       whenever the prediction runs out or falls outside the clip's curve.
        if (!step.switched && step.nextClip == wasClip) {
            ch::motion::Distances d;
            if (ch::motion::DistancesOf(actor->GetFormID(), d))
                if (const std::optional<float> speed = ps::DistanceSpeed(db, step.nextClip, step.nextTime, d, timestep)) play.speed = *speed;
        }
        node.PlayPick(context, step.nextClip, db.clips[static_cast<std::size_t>(step.nextClip)], play);
        s.running = step.nextClip, s.run = play;
        node.Publish(context, s.binds, step.nextClip, static_cast<float>(step.nextTime), step.searched ? (step.switched ? step.result.best : step.result.playing)
                                                                                                    : node.m_selectedCost);
        return step.nextClip;
    }

    std::shared_ptr<const ps::DistanceCurve> controller::motion::DistanceCurveOf(const std::string& name, ps::DistanceMarker marker)
    {
        static std::mutex                                                                       lock;
        static std::map<std::pair<std::string, int>, std::shared_ptr<const ps::DistanceCurve>> curves;
        const auto key = std::make_pair(name, static_cast<int>(marker));
        {
            std::scoped_lock held(lock);
            if (const auto it = curves.find(key); it != curves.end()) return it->second;
        }
        std::optional<core::resolve::LoadOrderReader> reader;
        {
            std::scoped_lock held(g_store.lock);
            reader = g_store.reader;
        }
        if (!reader || !reader->nativeAnimation) return nullptr;
        std::shared_ptr<const ps::DistanceCurve> curve;
        try {
            std::string path = std::string(kProjectDir) + name;
            std::replace(path.begin(), path.end(), '\\', '/');
            if (const auto text = reader->nativeAnimation(path)) {
                const ea::MmCachedClip c = ea::MeasureMmClip(name, path, *text, 0, nullptr, {});
                TellStill(c);
                auto built = std::make_shared<ps::DistanceCurve>(ps::BuildDistanceCurve(c.rootPositions, c.frames, c.frameDuration, marker));
                if (built->Valid()) curve = std::move(built);
            }
        } catch (const std::exception& e) {
            LOG_WARN("distance matching: '{}' could not be measured: {}", name, e.what());
        }
        if (!curve) LOG_WARN("distance matching: no distance curve for '{}' (CB ships no animation unit for it)", name);
        std::scoped_lock held(lock);
        return curves.emplace(key, curve).first->second;
    }

    std::shared_ptr<const hky::locomotion::WarpClip> controller::motion::ClipMotionOf(const std::string& name)
    {
        static std::mutex                                                              lock;
        static std::map<std::string, std::shared_ptr<const hky::locomotion::WarpClip>> clips;
        {
            std::scoped_lock held(lock);
            if (const auto it = clips.find(name); it != clips.end()) return it->second;
        }
        std::optional<core::resolve::LoadOrderReader> reader;
        {
            std::scoped_lock held(g_store.lock);
            reader = g_store.reader;
        }
        if (!reader || !reader->nativeAnimation) return nullptr;
        std::shared_ptr<const hky::locomotion::WarpClip> clip;
        try {
            std::string path = std::string(kProjectDir) + name;
            std::replace(path.begin(), path.end(), '\\', '/');
            if (const auto text = reader->nativeAnimation(path)) {
                const ea::MmCachedClip c = ea::MeasureMmClip(name, path, *text, 0, nullptr, {});
                TellStill(c);
                auto made = std::make_shared<hky::locomotion::WarpClip>(hky::locomotion::WarpClipOf(c));
                if (made->rootPositions.size() >= 6) clip = std::move(made);
            }
        } catch (const std::exception& e) {
            LOG_WARN("clip motion: '{}' could not be measured: {}", name, e.what());
        }
        if (!clip) LOG_WARN("clip motion: none for '{}' (CB ships no animation unit for it)", name);
        std::scoped_lock held(lock);
        return clips.emplace(name, clip).first->second;
    }

    bool controller::motion::PlayingOf(RE::FormID actor, Playing& out, double within)
    {
        if (!g_db.load(std::memory_order_acquire)) return false;
        CharacterMatch&  match = MatchOf(actor);
        std::scoped_lock lock(match.shownLock);
        if (!match.shownDb || match.shown.clip < 0) return false;
        const double ago = std::chrono::duration<double>(Clock::now() - match.shownAt).count();
        if (ago > within) return false;
        const Clip& clip = match.shownDb->clips[static_cast<std::size_t>(match.shown.clip)];
        out.clip = clip.name, out.hands = clip.hands, out.pointing = clip.pointing;
        out.time = match.shown.time + ago * match.shownRate, out.rate = match.shownRate, out.ago = ago, out.traversal = match.shownTraversal, out.play = match.shownPlay;
        return true;
    }

    hky::locomotion::ClipNow controller::motion::Plays(RE::FormID actor, bool withMotion)
    {
        hky::locomotion::ClipNow out;
        Playing                  p;
        if (!PlayingOf(actor, p)) return out;
        if (withMotion) out.motion = ClipMotionOf(p.clip);
        out.clip = std::move(p.clip), out.time = p.time, out.rate = p.rate, out.traversal = p.traversal, out.play = p.play;
        return out;
    }

    bool controller::motion::RootPathOf(const std::string& name, std::vector<float>& root, double& dt, float& ledgeForward, float& ledgeHeight)
    {
        std::optional<core::resolve::LoadOrderReader> reader;
        {
            std::scoped_lock held(g_store.lock);
            reader = g_store.reader;
        }
        if (!reader || !reader->nativeAnimation) return false;
        try {
            std::string path = std::string(kProjectDir) + name;
            std::replace(path.begin(), path.end(), '\\', '/');
            const auto text = reader->nativeAnimation(path);
            if (!text) {
                LOG_WARN("root path: CB ships no animation unit for '{}'", name);
                return false;
            }
            ea::MmCachedClip c     = ea::MeasureMmClip(name, path, *text, 0, nullptr, {});
            TellStill(c);
            const auto       mark  = [&](std::string_view curve, float& out) {
                const auto it = std::find_if(c.curves.begin(), c.curves.end(), [&](const auto& a) { return a.name == curve; });
                if (it == c.curves.end() || it->keys.empty()) return false;
                out = it->keys.front().value;
                return true;
            };
            if (!mark("LedgeForward", ledgeForward) || !mark("LedgeHeight", ledgeHeight)) {
                LOG_WARN("root path: '{}' marks no ledge", name);
                return false;
            }
            root = std::move(c.rootPositions), dt = c.frameDuration;
            return dt > 0.0 && root.size() >= 6;
        } catch (const std::exception& e) {
            LOG_WARN("root path: '{}' could not be measured: {}", name, e.what());
        }
        return false;
    }

    std::optional<hky::anim::AnimationDef> controller::motion::AnimationOf(const std::string& name)
    {
        std::optional<core::resolve::LoadOrderReader> reader;
        {
            std::scoped_lock held(g_store.lock);
            reader = g_store.reader;
        }
        if (!reader || !reader->nativeAnimation) return {};
        try {
            std::string path = std::string(kProjectDir) + name;
            std::replace(path.begin(), path.end(), '\\', '/');
            const auto text = reader->nativeAnimation(path);
            if (!text) {
                LOG_WARN("clips: CB ships no animation unit for '{}'", name);
                return std::nullopt;
            }
            return ea::AnimationYamlLoader::LoadFromString(*text, path);
        } catch (const std::exception& e) {
            LOG_WARN("clips: '{}' could not be read: {}", name, e.what());
        }
        return {};
    }

    bool controller::motion::DistancesOf(RE::FormID actor, Distances& out)
    {
        CharacterMatch&  match = MatchOf(actor);
        std::scoped_lock lock(match.distancesLock);
        if (!match.haveDistances) return false;
        out = match.distances;
        return true;
    }

    const ps::Database* controller::motion::DatabaseFor(const ps::DatabaseSpec& spec, const ea::Rig& rig)
    {
        /// @note The rig is part of what was measured: the same selector on another skeleton is another database.
        std::string key = StoreKey(spec, rig);
        std::scoped_lock lock(g_store.lock);
        if (const auto it = g_store.entries.find(key); it != g_store.entries.end()) return it->second.get();
        if (!g_store.reader) return nullptr;
        LOG_WARN("motion matching: a node's database ({} child(ren), rig of {} bone(s)) was not built in the warm-up - building it now; "
                 "the node waits until it is",
                 spec.children.size(), rig.bones.size());
        /// @note Where the node's key leaves the closest warm-up key: the part of the spec the two read differently.
        {
            std::size_t       at      = 0;
            const std::string* closest = nullptr;
            for (const auto& [built, db] : g_store.entries) {
                const std::size_t n = static_cast<std::size_t>(std::mismatch(key.begin(), key.end(), built.begin(), built.end()).first - key.begin());
                if (!closest || n > at) at = n, closest = &built;
            }
            if (closest) {
                static constexpr const char* kParts[] = { "children", "databases", "root bone and channels", "profiles", "chooser", "fallback" };
                const auto part = std::count(key.begin(), key.begin() + static_cast<std::ptrdiff_t>(at), '\x1d');
                const bool rigPart = key.find('\x1c') <= at;
                const auto around = [&](const std::string& s) {
                    std::string out = s.substr(at > 60 ? at - 60 : 0, 160);
                    for (char& c : out)
                        if (static_cast<unsigned char>(c) < 0x20) c = '|';
                    return out;
                };
                LOG_WARN("motion matching: it differs from the warm-up's in the {} at byte {}: node '{}', warm-up '{}'",
                         rigPart ? "rig" : part < 6 ? kParts[part] : "key", at, around(key), around(*closest));
            }
        }
        g_store.entries.emplace(key, nullptr);
        g_store.queue.push_back({ std::move(key), spec, rig });
        if (!g_store.building) {
            g_store.building = true;
            std::thread(BuildQueued).detach();
        }
        return nullptr;
    }

}  // namespace CB::feature
