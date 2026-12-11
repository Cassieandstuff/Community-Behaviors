#include "PCH.h"

#include "CharGraph.h"

#include "CharDebugHud.h"
#include "CharGround.h"
#include "CharJumpTakeoff.h"
#include "CharMotionMatching.h"
#include <hky/locomotion/ChooserInputs.h>
#include "CharMovementModel.h"
#include "CharPoseSearch.h"
#include "CharSkeletonWatch.h"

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
#include <Behavior/Behavior/Context/hkbContext.h>
#include <Behavior/Behavior/Generator/Clip/hkbClipGenerator.h>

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

        [[maybe_unused]] const bool s_build = [] {
            if (!ch::motion::On()) return false;
            core::resolve::OnLoadOrderReady([](const core::resolve::LoadOrderReader& reader) {
                {
                    std::scoped_lock lock(g_store.lock);
                    g_store.reader = reader;
                }
            });
            core::resolve::OnWarmUp([](const core::resolve::LoadOrderReader& reader, const core::resolve::WarmUpExecutor* exec) {
                BuildAll(reader, exec);
            });
            return true;
        }();

        /// @brief One node's matcher for one character, kept apart from the node as the dead blend is.
        struct MatchSlot {
            ps::Matcher        matcher;
            const Database*    db    = nullptr;
            float              retry = 0;   ///< seconds until asking for the database again
            Inputs             before = InitialInputs();
            relay::EvalContext ctx;
            std::vector<char>  lastActive;
            Clock::time_point  used{};
            ch::motion::NodeBinds binds;                         ///< what the node's channels, profiles and databases bind, by name
            bool               speedBound = false;
            bool               traversal = false;            ///< a database is tagged "Traversal": the search reads the ledge distance
            /// @brief The character's chooser (its property's, else the node's own) and the chooser rows' databases, compiled
            ///        against `db`; its rows' conditions are asked each update.
            const ch::motion::PoseSearchChooser* chooser = nullptr;
            ps::Chooser        compiled;
            std::vector<char>  holds;
            /// @brief Runtime weights: per profile per weight, and per database the blend; NaN = the authored value.
            std::vector<std::vector<float>> weightValues;
            std::vector<float>              blends;
            bool               anyWeightBound = false;
            std::uint32_t      graphVariables = ~0u;   ///< the settings generation [GraphVariables] was last written at
            float              rate = 1.0f, rateVelocity = 0.0f;   ///< the node's own playback rate, while its speed is bound
            int                playingClip = -1;
            double             playingTime = 0;
            std::uint32_t      windupClipGen = 0;   ///< the jump wind-up (ch::takeoff::Generation) the playing clip was switched to for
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
        constexpr double kHandoffWindow = 0.25;

        /// @brief Gives `to` what `from` plays: the matcher (clip, time, pending pick, search clock), the node's rate and
        ///        the inputs it last saw (so the handoff raises no interrupt).
        /// @pre   Both are one character's over the same database; a character updates on one thread at a time.
        void HandOver(const MatchSlot& from, MatchSlot& to)
        {
            to.matcher       = from.matcher;
            to.playingClip   = from.playingClip;
            to.playingTime   = from.playingTime;
            to.rate          = from.rate;
            to.rateVelocity  = from.rateVelocity;
            to.before        = from.before;
            to.windupClipGen = from.windupClipGen;
        }

        /// @brief `node`'s slot: a clone is one character's, and a character may hold several nodes, each with its own database.
        /// @note  A character updates on one thread at a time and different ones update in parallel, so the table's lock
        ///        covers finding a slot and nothing done with it.
        std::shared_ptr<MatchSlot> SlotOf(const void* node, const RE::Actor*)
        {
            static std::mutex                                                lock;
            static std::unordered_map<const void*, std::shared_ptr<MatchSlot>> slots;
            static std::uint32_t                                             calls = 0;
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
            bool  walkedOff = false;  ///< this air time began without a jump, and none has come since (MM_WalkedOff)
            float airFor = 0;         ///< seconds the controller has been airborne without a break
            float landedFor = -1;     ///< seconds since touching down, -1 = not landed since the last air time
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
            Clock::time_point shownAt{};
            /// @brief The predictor's latest query, which the frame hook turns into graph variables.
            std::mutex        queryLock;
            ch::motion::Query query;
            bool              queryValid = false;
            Clock::time_point queryAt{};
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
            /// @brief The frame hook's alone: the inputs as of the previous frame, what they remember, and whether it switched the graph on.
            Inputs            inputs = InitialInputs();
            InputMemory       memory;
            bool              enabled = false;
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
            ps::SteadyInputs(m.steady, s, in, std::hypot(bodyVx, bodyVy), dt, io, snap.profile.reverseAngle <= 0.0f);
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
                                        (player->IsPlayerRef() && ch::takeoff::Pending()));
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
            } else if (m.wasAirborne) {
                const bool fell = m.airSpan >= kLandMinAir || std::fabs(m.airVz) >= kFallingSpeed;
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

        /// @brief The query's graph variables.
        /// @note Each sample is two VECTOR3 variables: where (x, y, facing in radians) and how (vx, vy, height). Samples
        ///       0-4 are MM_Future0-4 and MM_FutureMotion0-4, at kAhead's times; 5-9 MM_Past0-4 and MM_PastMotion0-4;
        ///       10 (kNow) MM_Now and MM_NowMotion.
        struct QueryNames {
            RE::BSFixedString have{ "MM_HaveQuery" }, rate{ "MM_PlayRate" }, desired{ "MM_Desired" };
            std::array<RE::BSFixedString, hky::anim::features::kQuerySamples> where, how, vz;
            QueryNames()
            {
                constexpr int ahead = static_cast<int>(hky::anim::features::kAhead.size());
                for (int s = 0; s < hky::anim::features::kSamples; ++s) {
                    const bool        future = s < ahead;
                    const std::string k      = std::to_string(future ? s : s - ahead);
                    where[s] = RE::BSFixedString((future ? "MM_Future" : "MM_Past") + k);
                    how[s]   = RE::BSFixedString((future ? "MM_FutureMotion" : "MM_PastMotion") + k);
                    vz[s]    = RE::BSFixedString((future ? "MM_FutureVz" : "MM_PastVz") + k);
                }
                where[hky::anim::features::kNow] = RE::BSFixedString("MM_Now");
                how[hky::anim::features::kNow]   = RE::BSFixedString("MM_NowMotion");
                vz[hky::anim::features::kNow]    = RE::BSFixedString("MM_NowVz");
            }
        };
        const QueryNames& QueryVariables()
        {
            static const QueryNames names;
            return names;
        }

        /// @brief The predictor's latest query as the character's graph variables, and the playback rate.
        /// @return whether there is a query: the predictor's stopping (it stepped no query for kQueryStale) is none.
        bool WriteQuery(RE::Actor* player, CharacterMatch& match)
        {
            const QueryNames& names = QueryVariables();
            ch::motion::Query q;
            bool              have = false;
            {
                std::scoped_lock lock(match.queryLock);
                have = match.queryValid && std::chrono::duration<double>(Clock::now() - match.queryAt).count() < kQueryStale;
                q    = match.query;
            }
            ch::SetGraphBool(player, names.have, have);
            if (!have) return false;
            /// @note A graph whose bundle predates MM_Now does not declare it: those writes are no-ops.
            RE::NiPoint3 p;
            for (std::size_t s = 0; s < q.samples.size(); ++s) {
                const auto& t = q.samples[s];
                p = { t.x, t.y, std::atan2(-t.dirX, t.dirY) };
                ch::SetGraphPoint(player, names.where[s], p);
                p = { t.vx, t.vy, t.z };
                ch::SetGraphPoint(player, names.how[s], p);
                ch::SetGraphFloat(player, names.vz[s], t.vz);
            }
            p = { q.desiredX, q.desiredY, 0.0f };
            ch::SetGraphPoint(player, names.desired, p);
            return true;
        }

        /// @brief The query and playback rate as `actor`'s graph holds them.
        void ReadQuery(RE::Actor* actor, ps::MatchRequest& out)
        {
            const QueryNames& names = QueryVariables();
            float             rate  = 0.0f;
            /// @note A graph just activated may hold its declared 0.
            if (ch::GetGraphFloat(actor, names.rate, rate) && rate > 0.0f) out.rate = rate;
            bool have = false;
            if (!ch::GetGraphBool(actor, names.have, have) || !have) return;
            RE::NiPoint3 p;
            for (std::size_t s = 0; s < out.samples.size(); ++s) {
                auto& t = out.samples[s];
                /// @note Without MM_Now (a bundle built before it), t=0 reads between its neighbours, as it did before.
                ///       kNow is the last sample, so they are read by then.
                const bool now = s == static_cast<std::size_t>(hky::anim::features::kNow);
                if (!ch::GetGraphPoint(actor, names.where[s], p)) {
                    if (!now) return;
                    t = ps::NowBetween(out.samples);
                    continue;
                }
                t.x = p.x, t.y = p.y, t.dirX = -std::sin(p.z), t.dirY = std::cos(p.z);
                if (!ch::GetGraphPoint(actor, names.how[s], p)) {
                    if (!now) return;
                    t = ps::NowBetween(out.samples);
                    continue;
                }
                t.vx = p.x, t.vy = p.y, t.z = p.z;
                /// @note A graph whose bundle predates MM_*Vz reads 0 (level).
                float vz = 0.0f;
                t.vz     = ch::GetGraphFloat(actor, names.vz[s], vz) ? vz : 0.0f;
            }
            if (!ch::GetGraphPoint(actor, names.desired, p)) return;
            out.desiredX = p.x, out.desiredY = p.y;
            out.haveQuery = true;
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
                if (match.enabled) ch::SetGraphInt(actor, enableName, 0), match.enabled = false;
                return;
            }

            /// @note The node masks what a Pivots database's playing frame rules out (NodeInputs): the controller never reads it.
            ComputeInputs(actor, match, deltaTime, false, match.inputs);
            WriteInputs(actor, match.inputs);
            {
                static const RE::BSFixedString toStop("MM_DistanceToStop"), toPivot("MM_DistanceToPivot");
                ch::motion::Distances d;
                if (ch::motion::DistancesOf(actor->GetFormID(), d)) {
                    ch::SetGraphFloat(actor, toStop, d.toStop);
                    ch::SetGraphFloat(actor, toPivot, d.toPivot);
                }
            }

            /// @note Until there is a query to search with, MM_Enable stays at its declared 0: vanilla locomotion plays.
            if (!WriteQuery(actor, match)) return;
            ch::SetGraphInt(actor, enableName, 1);
            match.enabled = true;
        }

        [[maybe_unused]] const bool s_subscribed =
            Frame::Subscribe(&OnFrame, hooks::Priority::Normal, "CharMotionMatching", "char_motion_matching");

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

        /// @brief The values `binds` names, from `actor`'s graph variables: each bound trajectory sample's query into
        ///        `given` (the channels' space), each bound weight and blend into `weightValues` and `blends`.
        /// @note  By name, for this character: one channel or profile object serves every clone of the node.
        void ReadBinds(RE::Actor* actor, const Database& db, const ch::motion::NodeBinds& binds, std::vector<std::vector<float>>& given,
                       std::vector<std::vector<float>>& weightValues, std::vector<float>& blends)
        {
            namespace F = hky::anim::features;
            constexpr float kNone = std::numeric_limits<float>::quiet_NaN();
            if (!binds.samples.empty() && db.spaces.size() > 1) {
                if (given.size() < db.spaces.size()) given.resize(db.spaces.size());
                auto& out = given[1];
                out.assign(static_cast<std::size_t>(db.spaces[1].dims), kNone);
                for (const ch::motion::SampleBind& b : binds.samples) {
                    if (b.channel < 0 || b.channel >= static_cast<int>(db.channels.size())) continue;
                    const ps::ChannelSpan& span = db.channels[b.channel];
                    if (!span.trajectory || b.sample >= span.elements) continue;
                    const int    dim = span.first + b.sample * span.width;
                    RE::NiPoint3 p;
                    if (!ch::GetGraphPoint(actor, b.variable, p)) continue;
                    if (b.pose) {
                        out[dim + F::kSamplePos] = p.x, out[dim + F::kSamplePos + 1] = p.y;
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
            weightValues.resize(binds.weights.size());
            for (std::size_t p = 0; p < binds.weights.size(); ++p) {
                weightValues[p].assign(binds.weights[p].size(), kNone);
                for (std::size_t w = 0; w < binds.weights[p].size(); ++w)
                    if (float v = 0.0f; !binds.weights[p][w].empty() && ch::GetGraphFloat(actor, binds.weights[p][w], v)) weightValues[p][w] = v;
            }
            blends.assign(binds.blends.size(), kNone);
            for (std::size_t d = 0; d < binds.blends.size(); ++d)
                if (float v = 0.0f; !binds.blends[d].empty() && ch::GetGraphFloat(actor, binds.blends[d], v)) blends[d] = v;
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
            s.speedBound = desc->speedBound;
            s.traversal  = desc->traversal;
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
        if (isPlayer) g_db.store(&db, std::memory_order_release);
        /// @note Which of the character's nodes run, for the frame hook's JustTraversed.
        {
            CharacterMatch& ran = MatchOf(actor->GetFormID());
            (s.traversal ? ran.traversalAt : ran.matchingAt).store(Clock::now().time_since_epoch().count(), std::memory_order_relaxed);
        }
        /// @note An activation carries on the character's playback when one of its nodes (another, or this one) ran within
        ///       kHandoffWindow over the same database: the clip, its time and the search's clock go on, so the node shows what
        ///       was on screen. A restart has no pose to continue, and its first search may pick any frame of any clip the
        ///       chooser allows (a crouch transition from the idles).
        bool carried = false;
        if (restart) {
            std::shared_ptr<MatchSlot> last;
            Clock::time_point          lastAt{};
            {
                CharacterMatch&  match = MatchOf(actor->GetFormID());
                std::scoped_lock lock(match.handoffLock);
                last = match.lastSlot, lastAt = match.lastAt;
            }
            const double since = std::chrono::duration<double>(Clock::now() - lastAt).count();
            if (last && last->db == s.db && last->playingClip >= 0 && since <= kHandoffWindow) {
                if (last.get() != &s) HandOver(*last, s);
                carried = true;
            } else {
                s.matcher.Restart();
            }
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
        ReadQuery(actor, request);
        if (!node.m_haveQuery) request.haveQuery = false;
        ReadBinds(actor, db, s.binds, request.given, s.weightValues, s.blends);
        if (s.anyWeightBound) ps::WeightsFor(db, s.weightValues, s.blends, request.weights);
        /// @note The traversal driver writes the measured ledge distance before it raises the traversal; 0 or less is none.
        ///       The node's field when bound, else the variable by name (a graph that binds none).
        if (node.m_ledgeDistance > 0.0f) request.ledgeDistance = node.m_ledgeDistance;
        else if (float ledge = 0.0f; s.traversal && ch::GetGraphFloat(actor, ps::kLedgeDistanceVariable, ledge) && ledge > 0.0f) request.ledgeDistance = ledge;
        if (s.speedBound) request.rate = ps::NodeRate(db, s.playingClip, s.playingTime, node.m_speed, s.rate, s.rateVelocity, timestep);
        request.inputsChanged = inputsChanged;
        request.stance        = in[kStance];
        request.gait          = in[kGait];
        request.pivoting      = in[kIsPivoting] == 1;
        request.airborne      = in[kMovementMode] == 1;
        request.reselectTime  = ReselectTimeOf(node);
        request.rules         = RulesOf(node);
        if (isPlayer) g_searchInterval.store(static_cast<float>(request.rules.searchInterval), std::memory_order_relaxed);
        const InputVariables vars(in);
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

        const double  wasTime = s.playingTime;
        const int     wasClip = s.playingClip;
        ps::MatchStep step    = s.matcher.Update(db, request, timestep);
        /// @note Distance matching: a clip of a Stops or Pivots database plays by the movement model's predicted distance
        ///       to its stop or turn, then (past a pivot's turn) by the distance moved; never backwards, and by the clock
        ///       whenever the prediction runs out or falls outside the clip's curve.
        if (step.clip >= 0 && step.clip == wasClip && step.nextClip == step.clip) {
            ch::motion::Distances d;
            if (ch::motion::DistancesOf(actor->GetFormID(), d))
                if (const std::optional<double> t = ps::DistanceMatchedTime(db, step.clip, wasTime, d, timestep)) {
                    s.matcher.SetTime(*t);
                    step.time = step.nextTime = *t;
                }
        }
        s.playingClip            = step.clip;
        s.playingTime            = step.time;
        if (isPlayer && ::CB::platform::profile::On()) {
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
        if (isPlayer) {
            const std::uint32_t gen = ch::takeoff::Generation();
            if (gen == 0) s.windupClipGen = 0;
            else if (step.switched && in[kMovementMode] == 1) s.windupClipGen = gen;
            if (gen != 0 && s.windupClipGen == gen && s.playingClip >= 0 && s.playingClip < static_cast<int>(db.clips.size())) {
                const Clip& c = db.clips[s.playingClip];
                if (c.takeoff < 0.0f || s.playingTime >= c.takeoff) ch::takeoff::Ready(gen);
            }
        }
        /// @note Every switch hands the blend its time, as GASP's Get_MMBlendTime picks it at the search; a new child blends
        ///       by itself, a new time in the same one has to be told.
        if (step.switched)
            node.BlendNext(SituationBlendTime(node, in[kMovementMode] == 1, in[kJustLandedLight] || in[kJustLandedHeavy], VerticalSpeed(actor)),
                           step.clip >= 0 && step.nextClip == step.clip);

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
                if (isPlayer) g_lastSwitch.store(Clock::now().time_since_epoch().count(), std::memory_order_relaxed);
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
            if (!isPlayer || !ch::hud::On()) return;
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
        if (step.searched && isPlayer) report();

        {
            CharacterMatch&  match = MatchOf(actor->GetFormID());
            std::scoped_lock lock(match.shownLock);
            match.shown   = { step.clip, step.time };
            match.shownDb = &db;
            match.shownAt = Clock::now();
        }
        {
            CharacterMatch&  match = MatchOf(actor->GetFormID());
            std::scoped_lock lock(match.handoffLock);
            match.lastSlot = held;
            match.lastAt   = Clock::now();
        }
        if (step.nextClip < 0) return -1;
        /// @note The node plays its pick on its child's clone itself, this frame (PlayPick), and publishes it through its
        ///       outputs; nothing round-trips through a variable.
        const Clip& next = db.clips[step.nextClip];
        node.PlayPick(context, step.nextClip, static_cast<float>(next.FractionOf(step.nextTime)));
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
