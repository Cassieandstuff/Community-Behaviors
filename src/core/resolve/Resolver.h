#pragma once

#include "core/discover/BundleManifest.h"
#include "core/resolve/SymbolInjector.h"

#include <hky/compile/DynamicClips.h>   // FolderClip: what a CBDynamicClipGenerator's folder holds
#include <hky/compile/SharedBehaviors.h>   // SharedBehavior: participation\<name>.json
#include <hky/compile/AnimDataProjection.h>   // hky::animdata::ClusterInput
#include <hky/compile/AnimDataDeriver.h>   // hky::animdata::DeriveClipInput

#include <hky/interface/BoneNames.h>   // BoneNameTable — per-rig skeleton bone list (bone-index -> name)
#include <hky/codec/format/RigIndex.h> // RigIndex — which rig each graph / animation binds
#include <hky/interface/UnitSource.h>  // LayerSource — merge layer + load-order identity (by value in GraphSources)
#include <hky/decompile/BehaviorDecompile.h>   // GraphEdit — the merged graph the compile stages edit

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace hky::common { struct IUnitSource; struct CharacterData; }
namespace hky::codec     { class HkyArchive; }

namespace CB {

    // Resolver — the load-order -> compiled-behavior engine.
    //
    // Discovery model: every mod ships ONE bundle, Data\community_behaviors\plugins\<Mod>.hky\,
    // that mirrors the game data tree inside itself. A graph unit's path WITHIN its bundle
    // is its serve path (the path the game opens):
    //
    //   Data\community_behaviors\plugins\<Mod>.hky\<data-path>\<graph>.hkx\
    //     -> serves at <data-path>\<graph>.hkx
    //   e.g. plugins\Skyrim.hky\meshes\actors\canine\behaviors wolf\wolfbehavior.hkx\
    //     -> meshes\actors\canine\behaviors wolf\wolfbehavior.hkx
    //
    // The <Mod>.hky NAME is the plugin identity (one load-order slot per mod, set by
    // loadorder.txt); a mod's whole behavior-domain contribution — behavior graphs, and
    // later animation-set-data / character deltas — lives in that one bundle. Same-named
    // graphs across different data paths stay distinct because the full path is the key.
    // Keeping bundles OUT of Meshes\ keeps them loose + readable (a mod that BSA-packs its
    // meshes can't accidentally swallow its .hky). No config locator: the tree IS it.
    //
    // Merge: all bundles providing a given serve path contribute layers, merged base-first
    // by load order (each layer's FormID patch applies over the merge so far) in Resolve().
    class Resolver {
    public:
        // Optional parallel executor for the per-unit native-animation compile: given a batch of
        // independent tasks, run them ALL and BLOCK until every one has finished (exactly the
        // CB::core::bootstrap::ThreadPool::parallel_for contract). nullptr => serial (the proven default). Kept as
        // a plain std::function so the Resolver carries NO dependency on the sequencer's ThreadPool
        // type; Plugin.cpp wires a real pool in unless the sequencer.disable marker is present. Each native-anim
        // compile is a pure function of its own def + the immutable served skeleton and writes its own
        // distinct output file, so parallel output is byte-identical to serial by construction.
        using AnimExecutor = std::function<void(std::vector<std::function<void()>>)>;

        // Scan dataDir/community_behaviors/plugins for .hky graph sets (their path under
        // plugins/ IS the serve path), ordered by loadOrderIni (optional). Safe with an
        // empty result (installing BR with no .hky is a no-op). A <Mod>.hky entry may be
        // EITHER an unpacked directory (author dev tree) OR a single packed .hky file (the
        // shipped form — e.g. the full-corpus Skyrim.hky master); both back their units
        // through the same IUnitSource, so the rest of the pipeline is identical.
        // warmReuse == the gate's warm signal (!bForceRegenerate && CachePresent), computed at plugin
        // load and passed in. When true, the served skeletons are already compiled in the on-disk cache
        // from a prior run, so Init registers their serve keys instead of recompiling them — removing
        // the redundant every-launch main-thread skeleton compile (the plugin-load / main-menu stall).
        // When false (cold / forced regen), skeletons compile fresh as before.
        // skelExec (optional): the same task-fanning executor contract as AnimExecutor. When set, the
        // skeleton SERVE compile (parse + serialize per served unit) and the per-rig bone-name table
        // build are fanned across the pool instead of run serially. Each task handles one skeleton unit /
        // one rig — a pure function of the read-only bundles, writing its own distinct m_skeletonServe /
        // m_skeletons key under a mutex — so the parallel result is byte-identical to serial.
        // nullptr => serial (proven default).
        void Init(const std::filesystem::path& dataDir, const std::filesystem::path& loadOrderIni,
                  bool warmReuse = false, const AnimExecutor* skelExec = nullptr);

        // True once Init() has FULLY built the resolver (m_sources/m_skeletons/m_skeletonServe/... all
        // populated + the ready-store released). Init now runs on a BACKGROUND thread at plugin load so
        // its heavy unpack + scan + skeleton compile doesn't block the main thread during window bring-up
        // (the load-minimize). So a serve hook can fire BEFORE Init finishes: until Ready(), the resolver
        // state is still being written and MUST NOT be read — the hook passes the open through to vanilla
        // instead (safe: nothing BR owns loads that early in startup). Lock-free acquire.
        bool Ready() const { return m_ready.load(std::memory_order_acquire); }

        /// @brief True when Init could not read the load order back (a bundle failed to read intact). The resolver is
        ///        then Ready but EMPTY: it owns nothing, so every open falls through to vanilla.
        /// @pre   Ready().
        bool Failed() const { return m_failed; }

        // Block the caller until Ready(). The compile gate calls this before it uses the resolver, so it
        // never compiles against a half-built Init. Returns immediately once Init has completed.
        void WaitReady() const;
        /// @brief WaitReady, giving up after `limit`; it closes the components too. @return Ready().
        bool WaitReadyFor(std::chrono::milliseconds limit) const;

        /// @brief Create an empty file at the path of every animation this launch compiles that has no file there yet,
        ///        so the game's one loose-file scan registers it (CB-17). WriteNativeAnimations then writes over it.
        /// @pre   Ready(), and the game's archive init (game::BSResource_InitArchives) not yet run.
        /// @note  A patched vanilla clip (patchedOnly) gets none: it may never be written, and an empty loose file would
        ///        hide the archive's clip.
        /// @return how many files were created.
        std::size_t PlaceNewAnimations(const std::filesystem::path& dataRoot);

        // Compile (lazy + cached) and return bytes for a served path — the game's
        // open path (e.g. "meshes\\actors\\character\\behaviors\\0_master.hkx"); any
        // case/separator, a leading "data/" tolerated. nullptr = not ours or failed,
        // so the caller falls through to whatever the game would have loaded.
        std::shared_ptr<const std::vector<std::uint8_t>> Resolve(std::string_view servePath);

        // Compile every mapped graph up front (warms the lazy cache) so runtime behavior
        // loads don't stutter. progress(done, total) fires after each graph. Thread-safe —
        // Resolve() locks internally — so this is meant to run on a background thread at
        // startup while (rare, early) live loads fall through to the same cache.
        void CompileAll(const std::function<void(std::size_t done, std::size_t total)>& progress);

        /// @brief Decide which cached graphs a recompile keeps. Each graph's own key (its inputs: every layer's unit
        ///        files, its rig's bones, its roster drops, the owned-graph set and the inputs every graph shares) is
        ///        compared with the key the sentinel stored for it; a match whose file is on disk is REUSED — CompileAll
        ///        and MaterializeCacheToDisk skip it.
        /// @pre   Ready(). Call once, before CompileAll.
        /// @return how many graphs are reused.
        std::size_t PlanIncremental(const std::filesystem::path& dataRoot);

        /// @brief Whether a recompile may keep the cached adsf / asdsf. Their key covers every bundle file EXCEPT behavior
        ///        graphs, which the projection sees only through the clip inputs it read; each of those is kept with its
        ///        graph's key and recomputed only when that graph changed — so a graph edit that leaves its clips alone
        ///        doesn't redo the adsf (early cutoff).
        /// @pre   PlanIncremental. @return true when both files may be served as they are (the caller arms them).
        bool AnimDataReusable(const std::filesystem::path& dataRoot);
        /// @brief Record one behavior's clip inputs as the adsf projection read them (its trace for the next launch).
        void TraceClips(const std::string& key, const std::vector<hky::animdata::DeriveClipInput>& clips);
        /// @brief Whether this launch's adsf / asdsf are complete — kept, or rebuilt without error. Only then does the
        ///        sentinel record their key; otherwise the next recompile rebuilds them.
        void SetAnimDataComplete(bool ok) { m_animDataComplete = ok; }

        // Compile (if needed) and WRITE every mapped graph to cacheRoot/<serve-path>, so a
        // compile-free file hook can just redirect opens to the on-disk bytes. Clears every
        // cache file first except the graphs PlanIncremental reuses — stale bytes from a prior
        // session (different load order) must never be served. MUST run on the warm-up thread (big stack): compiling a master
        // graph on an engine resource/Havok-worker thread overflows its stack. Returns the
        // number of files written.
        std::size_t MaterializeCacheToDisk(const std::filesystem::path& cacheRoot,
                                           const std::function<void(std::size_t done, std::size_t total)>& progress,
                                           const AnimExecutor* animExec = nullptr,
                                           const std::function<void()>* animOnUnit = nullptr);

        // Write the opt-in compiled skeletons (m_skeletonServe) into the consolidated cache. Called
        // from BOTH MaterializeCacheToDisk (regen — after the clear) and ArmCacheFromDisk (reuse), so
        // the served skeleton.hkx is always present on disk when serving is enabled. Returns the count.
        std::size_t WriteSkeletonServe(const std::filesystem::path& cacheRoot) const;

        // Compile the bundle-authored native animations (m_nativeAnims — every bare "<name>.hkx" FILE
        // found under an actor's animations\ dir in a .hky, a single-file YAML compile target) into
        // LOOSE .hkx binaries under Data\meshes\, found through the engine's startup loose scan
        // (actor animations resolve by crc32(path) against that scan, NOT via the on-demand Func3
        // community_behaviors_cache serve — hence loose). A path new this launch is in the scan only because
        // PlaceNewAnimations created it first; one left empty here is removed. Its
        // project's roster lists it, since rosters come from the bundles' folders (m_projectRosters), so a clip binds it. Called
        // from the warm-up; returns the count written. dataRoot is the Data folder (parent of meshes\).
        // onUnit (optional): called once per animation as it FINISHES (ok/skip/fail alike), for the
        // progress bar. Invoked from pool workers when exec is set, so it must be thread-safe — the
        // WarmUpThread wiring does an atomic increment + a store into the (atomic) ProgressOverlay.
        std::size_t WriteNativeAnimations(const std::filesystem::path& dataRoot,
                                          const AnimExecutor* exec = nullptr,
                                          const std::function<void()>* onUnit = nullptr) const;

        // ── Cache reuse (skip the recompile when a prior run's cache is still wanted) ──────
        // The warm-up recompile is a pure optimization; its OUTPUT (compiled graphs and the projects
        // synthesized for them, all under Data\community_behaviors_cache\ by their vanilla paths) persists on
        // disk across runs. When bForceRegenerate is off and a completed cache is present, BR
        // can serve straight from it — no recompile.
        //   CachePresent()   — true iff MaterializeCacheToDisk's completion sentinel exists
        //                      (written only after a fully successful materialize) AND the cache
        //                      key it holds still matches every input (CacheKey.h); logs why not.
        //   ArmCacheFromDisk() — rebuild ONLY the above-OAR redirect map (from m_sources; no
        //                      compile, no disk write) and mark the redirect ready, so
        //                      ProjectRedirect() serves the existing on-disk cache.
        // Any changed input sends the launch down the recompile path, which still keeps every graph
        // whose own inputs are unchanged (PlanIncremental).
        bool CachePresent(const std::filesystem::path& cacheRoot) const;
        void ArmCacheFromDisk(const std::filesystem::path& cacheRoot, const AnimExecutor* animExec = nullptr);

        // Cheap, lock-free ownership test: true iff a compiled unit is mapped for this
        // serve path (same key normalization as Resolve). m_sources is built entirely in
        // Init() and never mutated afterward, so this needs no lock — it is the hot-path
        // gate the asset hooks call FIRST, so the overwhelming majority of (non-owned)
        // loads never touch Resolve()'s mutex/compile machinery. Func3 fires for every
        // typed-hkx asset on background load threads; sending all of them through the
        // locked path is what destabilized async setup, so this gate is load-bearing.
        bool Owns(std::string_view servePath) const;

        // True iff the compiled cache FILE for an owned serve path is actually on disk under the
        // consolidated cache. Owns() only reports MEMBERSHIP (a unit is mapped) — a graph that failed
        // to compile is still owned but has no materialized file. The serve hook must check THIS before
        // redirecting an open: redirecting an owned-but-unwritten path to a nonexistent cache file
        // abandons the vanilla open with no fallback (→ A-pose/CTD). Lock-free: m_dataRoot is set in
        // BuildRedirectMap (both the materialize and reuse paths) before RedirectReady() flips, and the
        // on-disk cache is immutable while serving.
        bool HasCacheFile(std::string_view servePath) const;

        // ── Above-OAR project serve (byte-substitution) ───────────────────────────
        // Given the vanilla behavior-PROJECT path the engine wrote into a load descriptor
        // (PopulateGraphProjectsToLoad, desc+0x108 — meshes-relative, backslashed, original
        // case, e.g. "Actors\Character\DefaultMale.hkx"), return the SWAP path the ByteServe hook
        // hands the engine in place of that open: BR's synthesized project under
        // community_behaviors_cache\<vanilla project path> (original case). It is interned under
        // the VANILLA identity — the caller's descriptor is untouched and the project keeps its
        // stock stem — so the speed-sampler DB key and the animdata association both resolve to
        // the vanilla stem, with NO rename and no ".br" alias. Returns "" when BR doesn't own that
        // actor's tree (→ pass through untouched).
        //
        // The synthesized project's characterFilenames[0] keeps the vanilla character ref (recovered
        // original-case), whose open the ByteServe hook redirects into the cache — and every behavior
        // open below it — so the WHOLE coherent tree loads through the engine's own machinery, ABOVE
        // Open Animation Replacer's Unk3 wrap. Replaces the deep LoadBehaviorGraph / character-loader
        // hooks (which sat below OAR → collision).
        //
        // The project packfile is synthesized on first request (its path is only known here, at
        // runtime, from the descriptor) into the cache; guarded + memoized, so each is built once.
        // Yields "" until the warm-up cache + redirect map are ready (m_redirectReady), so the serve
        // is inert — safe vanilla fallback — until the compiled character/behaviors are on disk.
        std::string ProjectRedirect(std::string_view vanillaProjectPath);

        // True once MaterializeCacheToDisk has written the cache + synthesized projects and
        // published the redirect map. The redirect hook gates on this.
        bool RedirectReady() const { return m_redirectReady.load(std::memory_order_acquire); }

        /// @brief True when ProjectRedirect serves CB's project for this vanilla project path once the cache is armed.
        /// @note  The same ownership ProjectRedirect and BuildRedirectMap use: CB owns a behavior under the project's folder.
        bool RedirectsProject(std::string_view vanillaProjectPath) const;

        /// @brief True when a native animation CB compiles lies under `folderRoot` (a path key, e.g.
        ///        "meshes/actors/character"), so a graph or project served there may bind it.
        /// @note  RedirectReady() arms BEFORE the native animations are written; a serve under such a root waits for
        ///        the whole warm-up instead, or the first loaded game binds clips that are missing or a past build's.
        bool CompilesAnimationsUnder(const std::string& folderRoot) const;

        std::size_t SourceCount() const { return m_sources.size(); }

        // Count of bundle-authored native animations queued for compile (WriteNativeAnimations). The
        // progress bar adds this to SourceCount() so the total reflects graphs + animations, not just
        // graphs. Immutable after Init().
        std::size_t NativeAnimCount() const { return m_nativeAnims.size(); }

        // ER wildcard gate toggle (default OFF). When on, BR injects BR_ERWildcardLock into every
        // compiled graph and gates every GLOBAL wildcard on it (for Engine Relay to flip per-actor).
        // It is a NEW transform applied to EVERY graph and not yet verified in-engine, so it is
        // OPT-IN (Data\SKSE\Plugins\Community Behaviors\settings.ini, [ERGate] bEnable=true): a broken
        // gate would block every wildcard and T-pose every actor, so it must never be mandatory-on
        // while unproven. Set from Plugin.cpp before the warm-up compile runs.
        void SetERGateEnabled(bool enabled) { m_erGateEnabled = enabled; }

        /// @brief The clip generators of `layers` (base first) merged the way Resolve merges them, bone names bound
        ///        through the rig of the characters that run `key`. Empty when the merge fails (logged).
        /// @pre   Init() done (the rig tables are built there).
        std::vector<hky::animdata::DeriveClipInput> ClipInputsOf(
            const std::string& key, const std::vector<hky::common::LayerSource>& layers) const;

        /// @brief The clip generators of the served graph `key`, merged across EVERY layer of the load order.
        std::vector<hky::animdata::DeriveClipInput> MergedClipInputs(const std::string& key) const;
        /// @brief The clip cluster rows of the served graph `key`, merged across every layer (the adsf's cluster records).
        std::vector<hky::animdata::ClusterInput> MergedClusterInputs(const std::string& key) const;
        /// @brief The behavior units the served graph `key` references, as serve keys: its merged references, each
        ///        resolved against its project's folder (the engine's join), plus the shared behavior the compile injects
        ///        into it as a participant.
        std::vector<std::string> MergedReferences(const std::string& key) const;
        /// @brief Every bundle's shared behavior whose graphs pass the shared-graph checks; one that fails is logged and
        ///        left out whole (no participant enters it), since a failed reference fails every participant's graph.
        /// @pre   Init() done.
        const std::vector<hky::compile::SharedBehavior>& SharedBehaviors() const;
        /// @brief The character's SERVED roster: its project's roster (RosterOf), empty for a character CB doesn't serve —
        ///        exactly the positions the served character file starts with (ResolveCharacter writes the same).
        std::vector<std::string> ServedRoster(const std::string& characterKey) const;
        /// @brief Every served behavior graph (its parent folder is a `behaviors…` folder).
        std::vector<std::string> BehaviorUnitKeys() const;
        /// @brief The served behavior graphs a mod adds outright: their base layer is not the base game's. Where a graph of
        ///        CB's own classes can come from, found without merging any graph.
        std::vector<std::string> AddedBehaviorUnitKeys() const;
        /// @brief Every rig unit (normalized serve path) the characters that run `key` bind through, each backed by a skeleton
        ///        unit; empty when none does. A graph male and female characters share has both.
        std::vector<std::string> RigUnitsOf(const std::string& key) const;
        /// @brief RigUnitsOf's characters: each character unit (normalized serve path) running `key`, with its rig unit.
        std::vector<std::pair<std::string, std::string>> CharactersOf(const std::string& key) const;

        /// @brief The served graph `key` merged across every layer of the load order: the merge Resolve runs, before
        ///        any compile-time feature edits it, bones bound through the rig of the characters that run `key`. A skeleton
        ///        unit reads through its own layers.
        /// @return false when `key` is not served or the merge fails (logged).
        /// @pre   Init() done.
        /// @note  Independent of the compile: a warm launch that reuses the cache still reads the load order's graph.
        bool MergedGraph(const std::string& key, hky::decompile::ParsedHky& out) const;
        /// @brief A bundle-authored animation's YAML by its meshes-relative path (path identity), read from the last
        ///        bundle in scan order that ships it, the patches over it laid on; nullopt when none does or the read fails.
        /// @pre   Init() done.
        std::optional<std::string> NativeAnimationText(std::string_view path) const;

    private:
        /// @brief Init's work: scan the bundles and build every Init-owned table.
        /// @throws std::runtime_error when a packed bundle's file can't be read back intact (HkyArchive::file).
        void Scan(const std::filesystem::path& dataDir, const std::filesystem::path& loadOrderIni, bool warmReuse,
                  const AnimExecutor* skelExec);

        /// @brief The bone table a graph / animation binds, found through the characters that run it.
        struct RigBones {
            const hky::common::BoneNameTable* table = nullptr;   ///< null = no character binds this key
            std::string                            rig;               ///< the rig unit `table` came from
            bool ambiguous = false;   ///< the binding characters' rigs disagree on bone order
        };
        /// @brief Bone table for a serve key via m_rigIndex.RigsFor. Several rigs in one match = a shared
        ///        graph; the first (sorted) supplies the names.
        /// @note  Vanilla ships shared graphs over rigs of DIFFERENT bone order (dlc01 crossbow: plain vs
        ///        dwarven), so disagreement is reported via `ambiguous`, never fatal.
        RigBones BonesFor(const std::string& key) const;
        /// @brief The tables of every rig that binds `key`, in BonesFor's order.
        std::vector<const hky::common::BoneNameTable*> RigTablesFor(const std::string& key) const;

        // If BR serves the child a graph references (childRef is folderRoot-relative, e.g.
        // "Behaviors\1HM_Behavior.hkx"; graphKey is the referencing graph's serve key),
        // return childRef with the "community_behaviors_cache\" prefix; otherwise return childRef
        // unchanged. Lock-free read of m_sources (immutable after Init). Used by Resolve() to
        // steer above-OAR cascade loads into BR's cache for owned children only.
        std::string QualifyChildRef(const std::string& graphKey, const std::string& childRef) const;

        /// @brief A merged CHARACTER's compile stage: its project's roster in place of animationNames, its dynamic and
        ///        cluster clips checked against that roster (a clip it lacks is logged, never added), and its behavior
        ///        reference cache-qualified.
        void ResolveCharacter(const std::string& key, hky::decompile::GraphEdit& edit);
        /// @brief Read one participation file into m_sharedDeclared; a file that does not parse is logged and skipped.
        void IngestParticipation(const std::string& text, const std::string& where);
        /// @return the roster of the project that lists `characterKey` (m_projectRosters); null when no project does.
        const std::vector<std::string>* RosterOf(const std::string& characterKey) const;
        /// @brief The clips directly in `folder` of project `projectRoot`'s animation folder, over the merged load order:
        ///        the bundle-authored animation units (m_nativeAnims), the last bundle's copy of a path winning.
        /// @note  Under a folder is path identity, matched through PathKey as the engine's own lookup folds; each clip's
        ///        name keeps its source's spelling.
        std::vector<hky::compile::FolderClip> ClipsUnder(std::string_view projectRoot, std::string_view folder) const;
        /// @brief The clip cluster animations character `characterKey` plays: for every shared behavior one of its
        ///        projects takes part in, the rows those projects play in every graph the shared behavior reaches.
        ///        Each must be in the character's roster: a participant lists the folder they sit in (the Sequencer's,
        ///        `Common\Sequencer\Animations`) in its `Characters\` file.
        std::vector<std::string> ClusterRoster(const std::string& characterKey) const;
        /// @brief The serve keys `shared` reaches: its behavior, then every reference from there, at any depth.
        std::vector<std::string> SharedGraphsOf(const hky::compile::SharedBehavior& shared) const;
        /// @brief The clips every CBDynamicClipGenerator of project `projectRoot` may play, checked against the project's
        ///        roster (a clip binds only through it). Built once, from every behavior a mod touches.
        const std::vector<std::string>& DynamicClipRoster(const std::string& projectRoot) const;

        // Build the above-OAR redirect map (folderRoot -> owned characters) from m_sources and
        // publish it (m_redirectReady). Shared by MaterializeCacheToDisk (after it writes the
        // cache) and ArmCacheFromDisk (reuse path — map only, no compile). Depends only on
        // m_sources + the passed data root, never on the compiled bytes.
        void BuildRedirectMap(const std::filesystem::path& cacheRoot);

        // Path of the cache-completion sentinel under the data root (Community Behaviors/cache.ready).
        static std::filesystem::path CacheSentinelPath(const std::filesystem::path& cacheRoot);

        /// @brief Every mapped graph's own cache key into m_graphKeys (see PlanIncremental).
        void ComputeGraphKeys(const std::filesystem::path& dataRoot);
        /// @brief Graph key -> its cache key, and the graphs whose cached file is kept (PlanIncremental). Written on the
        ///        warm-up thread before CompileAll; read only there after.
        std::unordered_map<std::string, std::uint64_t> m_graphKeys;
        std::unordered_set<std::string>                m_reuse;
        /// @brief The adsf / asdsf key (AnimDataReusable), computed once per launch.
        std::uint64_t AnimDataKey(const std::filesystem::path& dataRoot);
        std::optional<std::uint64_t>                   m_animDataKey;
        /// @brief Behavior key -> hash of the clip inputs the adsf projection read for it (TraceClips / a kept trace).
        std::unordered_map<std::string, std::uint64_t> m_clipTrace;
        std::mutex                                     m_clipTraceMutex;
        bool                                           m_animDataComplete = false;

        /// @brief The merge layers for ONE served graph: its unit sources, base first then patches by load order,
        ///        and whether the base is a character (ResolveCharacter) vs a behavior graph. Each source is a disk
        ///        dir (DiskUnitSource) or a packed .hky subtree (ZipUnitSource), transparently.
        struct GraphSources {
            // Each layer carries its load-order identity ({stem, masterTable}) so the merge can key
            // node identity by SCOPE (id-space owner) instead of a bare id — see LayerSource.
            std::vector<hky::common::LayerSource> layers;
            bool isCharacter = false;
        };
        // normalized serve path -> its merge layers.
        std::unordered_map<std::string, GraphSources> m_sources;
        // Packed .hky archives held for the process lifetime — each vends ZipUnitSources
        // (into m_sources) that reference back into it, so it must outlive them. Empty
        // when every bundle is an unpacked directory. Immutable after Init().
        std::vector<std::shared_ptr<hky::codec::HkyArchive>> m_archives;
        /// @brief Project unit key -> its roster from folders (HKY BuildProjectRoster), entries relative to the project
        ///        folder as the engine reads them. Immutable after Init().
        std::unordered_map<std::string, std::vector<std::string>> m_projectRosters;
        /// @brief Character unit key -> the project unit whose roster it is served. Immutable after Init().
        std::unordered_map<std::string, std::string> m_rosterProjectOf;
        /// @brief Bone-name tables keyed by RIG unit (normalized serve path, e.g.
        ///        "meshes/actors/character/character assets/skeleton.hkx"), read from the load-order winner of
        ///        that unit. Feeds data.boneNames so name-keyed bone fields resolve. Immutable after Init().
        std::unordered_map<std::string, hky::common::BoneNameTable> m_skeletons;
        /// @brief Every skeleton unit's layers (its winner, then the later bundles patching it), keyed by normalized path:
        ///        MergedGraph reads a rig through them, since skeletons are not graph sources. Immutable after Init().
        std::unordered_map<std::string, std::pair<std::string, std::vector<hky::common::LayerSource>>> m_skeletonSources;
        /// @brief Which rig each graph / animation binds (project -> character rig/behavior). Consulted by
        ///        BonesFor. Immutable after Init().
        hky::skeleton::RigIndex m_rigIndex;
        /// @brief Compiled skeleton.hkx bytes BR serves, keyed by the unit's normalized serve path. A skeleton
        ///        unit is path-local in every bundle; one is served only when a bundle OTHER than Skyrim.hky
        ///        wins its path (vanilla-won units stay with the engine). Owns() serves these like a compiled
        ///        graph; WriteSkeletonServe() writes them to the cache. Immutable after Init().
        std::unordered_map<std::string, std::vector<std::uint8_t>> m_skeletonServe;
        /// @brief A native animation authored as YAML inside a .hky: a bare "<name>.hkx" FILE under an actor's
        ///        animations\ dir (compile-target model: the file is YAML, its ".hkx" name is the binary to emit, so
        ///        source path == output path). WriteNativeAnimations() compiles each to a loose .hkx there.
        /// @note  Only WHERE the YAML is and its stamp are kept — the text is read when it compiles, never held.
        struct NativeAnim {
            std::string                                           outKey;   ///< original-case meshes-relative path
            std::shared_ptr<const hky::codec::HkyArchive> arc;      ///< packed source; null = `file` on disk
            std::filesystem::path                                 file;
            std::uint64_t                                         size  = 0;
            std::uint64_t                                         stamp = 0;   ///< packed: CRC-32; on disk: mtime
            std::string                                           stem;        ///< the bundle it comes from
            std::string                                           source;      ///< packed: its path in `arc` when not outKey (a patch's)
            /// @brief Patch files over it (`<clip>.hkx.patch.yaml`), lowest bundle first.
            std::vector<NativeAnim>                               patches;
            /// @brief Compiled only because it is patched: its own bundle does not opt into animation compile.
            bool                                                  patchedOnly = false;
        };
        /// @brief A source's text, read now: the clip's or one patch's.
        static std::optional<std::string> ReadNativeAnim(const NativeAnim& a);
        /// @brief Every whole clip's patches, from every bundle, put on it by load order; a clip no opted-in bundle carries
        ///        joins m_nativeAnims from the highest bundle below its patches.
        void BindAnimationPatches(std::vector<NativeAnim> patches, const std::unordered_map<std::string, int>& rank,
                                  const std::unordered_set<std::string>& dropped);
        /// @brief Every bundle's files, for a patched clip's base: stem, then the archive (packed) or the folder (unpacked).
        struct BundleFiles {
            std::string                                  stem;
            std::shared_ptr<const hky::codec::HkyArchive> arc;
            std::filesystem::path                        dir;
        };
        std::vector<BundleFiles> m_bundleFiles;
        /// @brief Collected in Init from opted-in bundles (manifest compile_animations=true) and patched clips. Immutable
        ///        after Init().
        std::vector<NativeAnim> m_nativeAnims;
        /// @brief The empty files PlaceNewAnimations created (outKeys), for WriteNativeAnimations to remove any it leaves
        ///        empty.
        std::vector<std::string> m_placed;
        mutable std::mutex       m_placedMutex;
        /// @brief m_nativeAnims' path keys, sorted; built on the first CompilesAnimationsUnder call.
        mutable std::vector<std::string> m_nativeAnimKeys;
        mutable std::once_flag           m_nativeAnimKeysOnce;
        /// @brief PathKey(project root) -> DynamicClipRoster's names; built on its first call.
        mutable std::unordered_map<std::string, std::vector<std::string>> m_dynamicRoster;
        mutable std::once_flag                                           m_dynamicRosterOnce;
        /// @brief The participation files every bundle ships, in scan order (Init), before their checks.
        std::vector<hky::compile::SharedBehavior>                        m_sharedDeclared;
        /// @brief Each participation file's text, for the graph keys (every graph's compile may change with one).
        std::vector<std::string>                                         m_sharedText;
        /// @brief Those passing the shared-graph checks (SharedBehaviors), filled once.
        mutable std::vector<hky::compile::SharedBehavior>                m_shared;
        mutable std::once_flag                                           m_sharedOnce;
        // bundle stem (lowercase, e.g. "bfco") -> its parsed manifest.json (identity,
        // version, declared masters). Every scanned .hky has an entry (defaulted when
        // no manifest ships). Immutable after Init(); metadata only — never gates serve.
        std::unordered_map<std::string, BundleManifest> m_manifests;
        // normalized serve path -> compiled bytes (nullptr = resolved-but-not-ours/failed)
        std::unordered_map<std::string, std::shared_ptr<const std::vector<std::uint8_t>>> m_cache;
        // Above-OAR redirect map, built in MaterializeCacheToDisk. Keyed by the actor's
        // behavior-project FOLDER ROOT (meshes-prefixed, normalized — e.g.
        // "meshes/actors/character"); each entry is a character served under that root, by its
        // file stem ("defaultmale", a path key). ProjectRedirect() resolves a
        // vanilla project path to its BR project via this map (sole-character or stem-match
        // disambiguation), then synthesizes the project on demand. Populated on the warm-up
        // thread before m_redirectReady flips; immutable after.
        struct ProjectRedirectEntry { std::string charStem; };
        std::unordered_map<std::string, std::vector<ProjectRedirectEntry>> m_projectRedirects;
        /// @brief projKey (meshes-prefixed, e.g. "meshes/actors/character/defaultmale.hkx") -> that project's complete
        ///        unit (the vanilla project, from the base). ProjectRedirect serves it as the redirected project.
        /// @note  Its characterFilenames keep the ORIGINAL case ("Characters\DefaultMale.hkx") — the engine binds the
        ///        character to its setdata / animdata by that string case-sensitively (a lowercased ref A-poses
        ///        vanilla-only actors) — and it never needs the BSA-packed, unreadable-as-loose vanilla project.
        std::unordered_map<std::string, std::shared_ptr<const hky::common::IUnitSource>> m_projectUnits;
        std::atomic<bool>                                                  m_redirectReady{ false };
        // Init-complete signal (see Ready/WaitReady). Set with release at the very end of Init(); serve
        // hooks acquire it before touching any Init-built state. Init runs off the main thread.
        std::atomic<bool>                                                  m_ready{ false };
        bool                                                               m_failed = false;   ///< written before m_ready's release
        mutable std::mutex                                                 m_initMutex;
        mutable std::condition_variable                                    m_initCv;
        // Data root ("<game>/Data") captured at materialize time, so the on-demand project
        // synth writes <dataRoot>/Meshes/community_behaviors_cache/<vanilla project path> (original case).
        std::filesystem::path                                              m_dataRoot;
        // On-demand project-synth memo + guard (ProjectRedirect runs on actor-load threads).
        std::unordered_map<std::string, bool>                             m_synthesizedProjects;
        std::mutex                                                        m_synthMutex;
        // ER wildcard gate on/off (default OFF; see SetERGateEnabled). Read from settings.ini
        // ([ERGate] bEnable) in Plugin.cpp and set before the warm-up compile.
        bool m_erGateEnabled = false;

        // Mod-declared events/variables (BDI-format), unioned into each graph's data
        // at compile time. Loaded once in Init().
        SymbolInjector m_symbols;
        /// @brief cb.declared-components' rows for components.tsv, collected while graphs compile side by side.
        struct ComponentReport final : CB::feature::IComponentReport {
            void Row(std::string line) override
            {
                std::scoped_lock guard(lock);
                rows.push_back(std::move(line));
            }
            std::mutex               lock;
            std::vector<std::string> rows;
        };
        mutable ComponentReport m_componentReport;
        std::mutex m_mutex;
        // Per bundle stem, the string values its units held as Havok's null marker (CB-15), summed over the graphs
        // Resolve merged; CompileAll names each bundle once. Guarded by m_mutex.
        std::unordered_map<std::string, std::size_t> m_nullMarkers;
    };

}  // namespace CB
