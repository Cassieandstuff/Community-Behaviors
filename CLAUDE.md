# CLAUDE.md

Guidance for Claude Code working in the **Community Behaviors** standalone repo.

---

## Case: CB never changes the case of anything (directive)

**Names are copied byte-exact and compared EXACTLY** — event / variable / character-property / attribute
names, clip and annotation text, setdata project and set names, every string inside a unit. The engine binds
them case-sensitively: a miscased name binds to *nothing* (A-pose, dead root motion) or the *wrong* thing —
never an error. Reflection carries them verbatim; nothing may fold them.

**Folding exists only INSIDE a codec whose external definition folds** — the setdata path CRC (`codec/crc`),
the adsf's lowercase animation file names, and PATH IDENTITY (does an engine request name this unit/file?),
which the engine's own resource lookup resolves case-insensitively (BSA lookup hashes the lowercased path —
vanilla BSAs store every name lowercase, while references spell paths in mixed case). The fold never escapes
its codec: no ad-hoc ToLower helpers.

**A file CB writes is opened by the exact string CB wrote it under** (cache / swap paths), so it is precise on
any filesystem, Linux included. Unit names keep their source's spelling (vanilla's is lowercase). Treat any
new ToLower / case-insensitive compare outside those codecs as a bug.

---

## What this repo is

**Community Behaviors (CB)** — a runtime SKSE plugin (CommonLibSSE-NG, GPL3) that compiles Havok
behavior graphs over a mod load order and serves them to the live game, plus the offline **Behavior
Converter** that ingests Nemesis/Pandora load orders into CB `.hky` bundles. It was extracted from a
monorepo into this single-purpose repo; the data-driven Havok stack IS CB's own source, not vendored
libs.

## Layout

```
src/                         CB's code. src/ is the plugin's private include root.
  core/                      THE SKSE PLUGIN (CB::core::), foldered by pipeline stage (include
                             stage-prefixed, e.g. "core/resolve/Resolver.h"):
    Plugin.cpp               the SKSE entry point (defines SKSEPluginLoad)
    pch/                     PCH.h (force-included) + PluginLogger.h (LOG_* macros); on the include path,
                             so bare "PCH.h"/"PluginLogger.h" resolve
    discover/                find + read the .hky bundles (BundleReader, BundleManifest, ServeKey)
    resolve/                 load order → merged/compiled graphs + membranes (Resolver, SymbolInjector,
                             Watermark). Compile itself is delegated to the engine.
    serve/                   deliver binaries to the live engine (ByteServe, Animation{,Set}DataServer);
                             conditions/ = the opt-in condition sensors on the setdata matcher
    bootstrap/               startup + warm-up + progress (CompileGate, ProgressOverlay, ProgressHud);
                             sequencer/ = the warm-up ThreadPool
    debug/                   opt-in diagnostics (DebugFlags — the flag rows not yet in a debug.json; Settings —
                             settings.ini, player.ini and debug.ini layered, read via FlagOn(id) / On(id);
                             DebugPage; DebugOverlay; RuntimeTrace — the per-frame graph-variable watch)
  platform/                  THE RUNTIME SDK (CB::platform::), plugin-only: what makes the SDK and the game usable
                             from a feature. hooks/ = the hook library (<platform/hooks/hookslib.h>): Override<&fn>
                             on any declared function (the takeover's cell when the export defines it, else an entry
                             detour), CallSite<engine::X, Sig> on one call instruction, Live<&global>(); one
                             subscriber chain, attached once by InstallAll. hooks/registry = engine.yaml (per-runtime
                             Address Library pins + identity fields); hooks/takeover = entry jumps for the functions
                             the export defines, each behind a cell, plugin vtables adopted from the exe at load, and
                             the schema link shim. game/ = the game
                             functions CB calls or hooks, declared as free functions over CommonLib types, each with
                             an engine.yaml row (its decorated name comes from the first link error). Flags,
                             settings, the overlay host and startup phases move here next; until then it still
                             reads core/debug. relay/ = Animation Relay's game-state primitives
                             (<platform/relay/Relay.h>) over the engine's condition language (<hky/relay/Relay.h>).
                             physics/ = the game's backends of HKY-SDK's runtime interfaces: GameWorld
                             (hky::physics::IPhysicsWorld over bhkWorld: rays, sweeps of a live collidable) and
                             GameGraph (hky::runtime::IBehaviorRuntime over an actor's graph variables and events).
                             anim/ = the animation float slots by name (<platform/anim/FloatSlots.h>): the player's, or a scope of any actor's.
  features/<Owner>/          self-registered graph features (CB_REGISTER_FEATURE, CB::feature::), compiled
                             straight into the plugin; ERGate.h (the ER wildcard-gate hook) lives here too
  converter/                 the GLFW+ImGui Behavior Converter (BehaviorConverter.exe, CB::converter::);
                             platform/ = native dialogs, known folders, zip; templates/ = the Nemesis-ingest XML oracles
common/                      what features build against; common/ is their include root:
  feature-sdk/               <feature-sdk/FeatureRegistry.h> — IGraphFeature + CB_REGISTER_FEATURE (CB::feature::).
                             Features include lib/cb-sdk's headers and call them as declared;
                             Override<&fn> and Live<&global>() (platform/hooks) reach the takeover's cells and the
                             exe's mutable globals. The SDK stays pristine; changes are overrides.
  config/                    <config/Config.h> — the config scanner (discover + read + JSON, CB::config::);
                             compat/ = the registry of mods CB does not coexist with (CB::config::compat)
HKY-SDK (fetched)            THE SHARED ENGINE, its own private repo (github.com/Cassieandstuff/HKY-SDK, FetchContent;
                             FETCHCONTENT_SOURCE_DIR_HKY-SDK for a local checkout): hky::core (codecs, schema registry,
                             units, compile/decompile/merge, rules, relay) + hky::locomotion. CommonLib-FREE; code is
                             hky::<purpose>, included as <hky/<purpose>/…>; <hky/HKY.h> is the curated facade
                             (hky::api::, which include/CB-API.h re-exports as cb::). It owns schema/ (one YAML per class;
                             metadata/ = enums, merge semantics, probes, adsf/asdsf descriptors) and HKY_SCHEMA_VERSION.
                             The schema is COMPILED IN (SharedRegistry): nothing ships it or reads a schema folder. Its
                             generated <hky/layout/<Class>.h> give each class's size and member offsets (CB's feature
                             classes HKY_LAYOUT_CHECK against them). Only the probes ship: Data/community_behaviors/probes.
                             Engine changes, and their engine-tests, land in HKY-SDK; bump the pin here.
lib/cb-sdk/                  the private CB-SDK-Export submodule: the SDK generated from the private CB-SDK repo by
                             Tools/Reconstruction/export.py. Never edit it here. RE and matching happen in CB-SDK;
                             re-export, publish to CB-SDK-Export, and bump the pin. Decompiled output never enters this
                             repo.
tools/                       dev-only, never shipped: cbdiff, cb-tests, x64dbg-autoattach, blender-control-rig
                             (hky-tool comes with HKY-SDK, tools/hky-tool there)
features/                    authored FEATURE BUNDLES as data — not code (that is src/features/): one <Name>.hky/
                             folder per feature, assembled at build time into the shipped <Name>.hky
                             (HKY-SDK's hky_bundles, cmake/HkyBundle.cmake there: an LFS-pointer guard, then
                             `hky-tool assemble`; the plugin
                             target depends on it). Inside: PARTITIONS (*.hky at the top: packed YAML trees laid out
                             like a Data folder, e.g. Animations.hky holding meshes/actors/character/animations/...;
                             Git LFS, `git lfs pull` before building; repacked only deliberately with `hky-tool pack`,
                             never by the build), loose files shipped at their path (manifest.json, hand-authored
                             patch units), generate/ — JSON configs naming a generator hky-tool knows (today:
                             clipSelectorBehavior, rosterPatch, motionCurves, clipMarks — the last two write motion
                             float tracks into the clips themselves) that writes files derived from a partition, so they can
                             never drift from it — and inject/ —
                             JSON configs {"targets": [{"path" or "under" (every animation below a prefix), "field",
                             "values"}]} keyed by a file's path inside the
                             bundle, writing the fields HKY-SDK's schema/metadata/injectables.json allows per file kind (today:
                             animation -> floatTracks, motionTarget, preload; anything else fails the build). A hand-authored
                             float track replaces the measured one of its name. A float track the skeleton has no slot for
                             is search-only: the pose search reads it, the compiled clip leaves it out.
include/ + API/              the public CB-API facade (<CB-API.h>) + its INTERFACE target and drift-gate
                             (cb-api-check). Consumed by Skyrim Content Tools (FetchContent, API-only, pinned by
                             commit) — a change there bumps its pin. Nothing private goes in include/.
  CB-Components.h            the public C header other plugins send variables and events to the compiler with (an SKSE message)
```

## Namespacing (follows the folder) — directive

The top-level folder picks the ROOT; the purpose word names what the code is for. A file that moves to
another root renames its namespace; a stray top-level namespace is a bug.

- **Roots.** `CB::core::` = the plugin (src/core) · `CB::platform::` = the runtime SDK (src/platform) ·
  `CB::feature::` = features + the feature SDK · `CB::converter::` = the converter · `CB::config::` = the
  config scanner. The shared engine is HKY-SDK's `hky::` (its own repo, its own roots). Nothing else at the top — no
  `havok::`, no `sct::` / `bconv::`.
  The SDK's Havok classes sit at global scope (`::hkbGenerator`), as the exe's names require.
- **Depth: `CB::<root>::<purpose>` (3) is the backbone.** A 4th level ONLY when a purpose holds 2+ sibling
  sub-namespaces that genuinely need distinguishing — a real family, not a category invented to feel
  tidy. 5 levels is a smell. When tempted, the 4th-level thing is usually its own purpose, or a type.
- **`<purpose>` is a role word**, the concern the code serves: `discover resolve serve bootstrap debug
  conditions` (core) · `hooks relay physics` (platform: the game-state primitives, the runtime backends) · `compile decompile codec merge schema` + `skeleton anim animdata animsetdata
  linker` + `text disk exec` + `locomotion relay` (engine). `locomotion` = the pure character movement step (CMC model,
  facing spring, horse ladder, slope math) the plugin's Advanced Controller runs and `cb::locomotion` re-exports, plus
  the motion-matching database and scoring (PoseSearch) it and `cb::mm` share; `relay` = Animation Relay's core, the
  condition language every conditional gate or weight evaluates through (values, registry, compile; `cb::relay`);
  `text` = the shared string operations (trim, line split, BOM, float text form, YAML
  quoting); `disk` = whole-file read/write, checked and optionally atomic; `exec` = ParallelFor
  (offline tools — in-game work runs on the plugin's injected BELOW_NORMAL pool). Use them instead of
  re-rolling a per-file helper. The one sanctioned 4th-level family: `hky::codec::{spline,crc,formid,io,resource}` + the
  packfile serialization spine (all genuinely codecs).
- **`hky::common` is the shared VOCABULARY — the base tier everything may depend on.** It holds the
  cross-cutting *types* every layer passes around: the unit/layer vocabulary (`IUnitSource`,
  `LayerSource`) and the primitives (`Vector4`, `xml`, `vec4`). Not a junk drawer for *operations* — those
  stay in their purpose namespaces. Because the engine references these types UNqualified throughout, a
  force-included prelude (`<hky/Prelude.h>`, the engine's PCH, also pulled by the plugin PCH and the
  converter) forward-declares and makes `hky::common` + `hky::codec` ambient in every TU. So a file never needs a per-file `using namespace` for the shared vocabulary.
- **Depth is free — use the language.** Define with nested syntax `namespace CB::core::resolve { … }`
  (C++17, no brace pyramid); alias at heavy call sites `namespace ccr = CB::core::resolve;`. Verbosity at
  use sites is a `using`-alias problem, never a reason to flatten a real purpose.
- **Forward-declare a shared type in its OWN namespace.** A fwd-decl inside `hky::compile` of a
  type that lives in `common` creates a phantom `compile::X` that SHADOWS the real one (a fwd-declared name
  in the current namespace beats a `using`-directive). Always `namespace hky::common { struct X; }`.
- **`detail` / `en` / anonymous namespaces** stay as the innermost leaf under a purpose
  (`hky::codec::detail`), never top-level.

## Build

CLI cmake works (generator **Visual Studio 18 2026**; VS's bundled cmake at
`C:\Program Files\Microsoft Visual Studio\18\Community\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin`).
Single root, presets `release` / `debug` (triplet `x64-windows-static`, config **RelWithDebInfo**):

```
cmake --preset release
cmake --build build\release --config RelWithDebInfo --target CommunityBehaviors
```

- `-DCB_BUILD_CONVERTER=OFF` → lean plugin-only configure (skips the glfw/imgui FetchContent + converter).
- Build one target (`CommunityBehaviors`, `behavior-converter`, `hky-tool`) rather than `ALL` to
  avoid triggering the multi-minute `generate-base-master` regen.
- Building needs access to `CB-SDK-Export`; contributors are invited. `CB_SDK_DIR` overrides the SDK location.
- **No builds without a green light** — the deploy writes over the live MO2 mod + tools folder that the
  user (and parallel sessions) may be testing. Propose + wait for an explicit yes before building.
  The session-grants toggles can give that yes for a whole session:

perm(build, /cmake\s+--build/): You may build without asking only while `build` is granted; configure with `-DBUILDER_DEPLOY=OFF` unless `deploy` is granted too.
perm(deploy, /BUILDER_DEPLOY=ON/i): You may deploy over the live MO2 mod and tools folder without asking only while `deploy` is granted.

- **Core cap** — `Directory.Build.props` caps the compiler at half the machine's cores (`BUILD_CORES` overrides); don't pass
  `-j`. At run time everything sizes from `exec::MaxWorkers`: half the machine's threads, or settings.ini `[Performance]
  iMaxThreads` in game, or `CB_MAX_THREADS` for the offline tools.
- **Tracy profiler** — the Tracy 0.13.1 client is built into the plugin (FetchContent → `tracy_client`) and stays
  inert unless the debug list entry `tools.tracy` is on (the Debug page, or `[Debug List] tools.tracy = true`); then it
  records while a Tracy **0.13.1** viewer on the same machine is connected (localhost only, on demand). Instrument only through `<platform/profile/Profile.h>`'s `CB_ZONE` /
  `CB_ZONE_TEXT` / `CB_PLOT` / `CB_MESSAGE`, never Tracy's own macros (manual lifetime: before startup there is no
  profiler for them to reach). Every hook subscriber is already a zone.

- **Settings and the debug list** — every experiment, drawing, log and tool is ONE entry in the debug list: a row in its
  feature folder's `debug.json` (kind, label, help, default; an experiment also names its owner and what A and B
  compare), or in `core/debug/DebugFlags.h` until it moves. Read it only through `FlagOn` / `On("<id>")`; the build
  fails on an id no entry lists. `cmake/DebugList.cmake` writes `settings.ini` from the entries,
  `data/settings/values.json` and this round's `data/settings/round.json`, and every deploy replaces the installed
  one, so set a round's values in `round.json`, never in the installed file. The player's keys
  (`data/settings/player.json`) live in `player.ini` and the Debug page's choices in `debug.ini`, which a new
  settings.ini drops. A finished feature has no toggle.

### Environment variables

- `VCPKG_ROOT` — vcpkg clone (toolchain, via the preset). Required.
- CommonLibSSE-NG comes from the vcpkg overlay port `cmake/ports/commonlibsse-ng`: the private MIT tree (Cassieandstuff/CommonLibSSE-NG) at the port's pinned `REF`, compiled under `CommonLibConfig.cmake` beside it. A newer CommonLib is a new `REF`; `-DCB_COMMONLIB_SOURCE_DIR=<checkout>` compiles a local one instead.
- `SKYRIM_MODS_FOLDER` / `SKYRIM_TOOLS_FOLDER` — deploy roots, read only by **BUILDER** (libs-BUILDER, pinned in the
  root CMakeLists; its README is the contract). A build stages each product in `build/<preset>/stage/<config>/<Name>`,
  then deploys it: the plugin as the `Community Behaviors` mod (`SKSE/Plugins`, `community_behaviors/probes`,
  `community_behaviors/plugins/*.hky`), the converter as the `Behavior Converter` tool (exe + templates/).
  `-DBUILDER_DEPLOY=OFF` stages without deploying.
- `CB_REGEN_SOURCE` — root of the derived-bundle regen sources (e.g. `D:\CB Regen Source`): one folder per
  bundle, NAMED for it (`Skyrim.hky\`, `XPMSSE.hky\`), laid out like a Data folder (`meshes\...`). Each one
  runs the SAME `generate-base-master` regen (decompile everything it holds to reflective units, gate
  every unit's served bytes vs its own binaries, pack) → `<Name>.hky`. A new derived bundle = a new source folder.
  Unset → regen skipped, the already-deployed bundles stay.
- `BUILDER_ASSET_CACHE` — where each regenerated bundle is cached (BUILDER's `builder_asset`): one entry per
  converter and source, shared by every build tree that points here, holding `packed\<Name>.hky` and the unpacked
  `<Name>.hky\` tree. Unset → the build folder's `_builder-assets`. A plugin-only edit doesn't regenerate: the key
  is the files the converter's compiler actually read, plus the source folder and the command.
- `SCT_BASE_MASTER_DIR` — where each bundle's diff links go: `<dir>\<Name stem>\current` and `previous` are
  junctions to this build's cache entry and the one before it. See the diff strategy below.

## Base-master diff strategy (packed .hky is NOT bit-reproducible)

A packed `.hky` (Skyrim.hky, the bundles) is a miniz/deflate zip — its compressed bytes differ across
toolchain versions **even when the content is identical**, so a byte-diff of packed files is meaningless.
**Always diff the UNPACKED trees.** Two supports for this:

- `hky-tool unpack <in.hky> -o <shortDir>` — decompress any `.hky` to its YAML tree,
  original path case preserved. Unpack to a SHORT path (MAX_PATH).
- When `SCT_BASE_MASTER_DIR` is set, each regen leaves `<dir>/<stem>/current` and `<dir>/<stem>/previous` as links
  to the last two cache entries, each with its unpacked tree — so a two-point cross-build diff
  (`diff -rq previous/Skyrim.hky current/Skyrim.hky`) is always ready, with no copy. The entries are read-only:
  unpack elsewhere to experiment.

## Scratch outputs go under `D:\CB-tmp` (directive)

Any offline scratch output that must live on a **SHORT** path to dodge Windows MAX_PATH — hky unpacks,
diff trees, merge/canary outputs, temp conversion targets, analysis dumps — goes in a **new named
subfolder** under `D:\CB-tmp\` (e.g. `D:\CB-tmp\1hm-scan\`), never straight onto the `D:\` root. Keep
each run's output in its own subfolder so it's self-identifying and easy to sweep. Do NOT scatter
`D:\rc`, `D:\co`, `D:\u`-style roots at the drive top level. (Session-private junk with no MAX_PATH need
still belongs in the session scratchpad dir.)

## Correctness gates

- **Served bytes** — `generate-base-master` parses every behavior / character / project unit back through
  the runtime's reader (rig-bound bones) and byte-compares its serialization to the source binary's
  canonical re-serialization (1238/1238 on Skyrim.hky).
- **Schema coverage** — the served-bytes gate cannot see a member the schema drops (it is dropped on both sides).
  `py -3 -I tools/schema-coverage/schema_coverage.py schema <file-or-dir>...` walks each packfile's own fixup
  tables and flags pointers landing on slots the schema does not read (empty/skip/pad/scalar), non-empty
  `empty: array` slots, unknown classes and size mismatches (0 on vanilla). Run it after any schema change.
- **Reflective round-trips** (BehaviorConverter verbs) — `--hky-roundtrip [--all-kinds]` (emit→parse→serialize),
  `--patch-roundtrip` (merge(base, derive(base, mod)) == mod), `--multilayer-roundtrip` (every mod's derived
  patch merged in order vs today's merge of all).
- **Metadata text codec** — `--metatext-roundtrip <file>...`: the adsf/asdsf read through their `kind: metadata`
  descriptors (`schema/metadata/`, MetaText) and written back must be byte-identical (vanilla, Pandora output,
  CB's cache), with record counts matching the hand-written parsers.
- **Animation float offsets** — `--anim-float-offsets <meshesDir> <work>`: the spline decoder's walk must land
  on vanilla's stored `floatBlockOffsets` for every vanilla clip (5937/5937), and every clip recompiled by CB must
  store exactly where the decoder finds its float section. Run it after any spline compressor change. (Nothing to
  bump: compiled animations are keyed on the plugin DLL's hash, so every rebuild recompiles them once.)
- **Runtime byte matching lives in CB-SDK.** The export ships a body only if it is byte-exact on v140, everything it
  reaches is defined or pinned, and the data it points at equals the exe's. Everything else is pinned to the exe.
  engine.yaml's hand rows (game/ functions) still grow here.
- Skeletons ARE reflective units (animation + ragdoll skeletons, physics and mappers as in the source), served by
  merge + serialize and covered by the served-bytes gate; bone tables come from `decompile::ReadSkeletonBones`. The
  last complete unit of a path replaces what's below it; patch units above it merge PER BONE (a bone file states only
  what it changes, a new bone appends and states its whole pose, none is ever removed).
- **Unit layout** — `hky-tool shuffle-check <in.hky> <schemaDir> -o <workDir>`: every unit, its files scattered through
  random folders and names, must serialize to identical bytes from disk and zip (engine-tests runs the same on a fixture).

## The unit format (directive)

A unit (`<x>.hkx/`) is `graph.yaml` (its header: the root, at the top, by that name) plus a FLAT list of YAML files, one
per node, each holding its own arrays inline. CB reads a file by the `id` and `class` inside: **folders, depth and file
names mean nothing to CB**, at any layer, so merge ignores them too. Folders exist for editors: BK groups nodes by them,
and which layer's folder wins is BK's call. CB only carries them (`Identity::folder`) so a re-emit puts a file back.
A paired animation (`Paired_X.hkx/`) is no unit: `pair.yaml` (a `paired:` header with its `roles:`) plus one half per role, each an animation (`hky::anim` PairedAnimation). It is one animation at the folder's path, merged from its halves before it compiles, and a roster counts it once.
- A bone file holds `class: hkaBone`, `skeleton`, `name` (its identity) and no `id`.
- A YAML that is neither node nor bone, a root outside graph.yaml, and a node or bone stated twice are errors. Any other
  extension is ignored.
- Regen and derive write flat (`<id>.yaml`; bones default to `animation/bones/`, `ragdoll/bones/`). Organizing vanilla's
  folders is a regen rule's job, not the format's.
- Every list declares how it merges (schema `roster:`; the loader refuses one that does not): a key (`ref`, `id`, `slot`,
  `field:<f>`, `bone:<f>`; `value` = a string that is its own key) merges by element, `whole` means last writer wins. A
  `value` list stays a plain list in a unit; a patch maps `'x': {}` to append and `'x': {deleted: true}` to remove.
- A class-less map on a pointer field in a patch patches what the field holds now, a node included; stating `class:`
  replaces it unless the field holds an inline object of that class. Derive states `class:` on every whole inline value.
- A patch that deletes a state names where its transitions go: `'<state>': {deleted: true, redirect: <state node or
  stateId>}` on the machine's `states`. After the last layer, every transition to the deleted id goes there; one left
  heading to a state no layer has is dropped (Havok crashes on it) and logged with the graph, the mod it came from and
  the mod that deleted the state. Derive never writes `redirect`; it is written by hand.

---

## Knowledge tiers

- **CLAUDE.md** — always-on architectural SOP (this file). Keep it LEAN; it's injected every turn.
- **Auto-memory** — preferences, project state, and **design rationale** (*why* the code is shaped this
  way — grounded in RE, a failed approach, or a measurement), soft + per-user. This is the home for design
  thinking. Verify against the code, flag discrepancies, prune with authoritative caution (the memory skill).
  NOT bug status.
- **`docs/bugs/`** — the checked-in bug log: one file per OPEN bug + a thin index, and a fixed bug
  **leaves** (deleted with its index line in the same commit as the fix; git history is the archive —
  nothing accumulates). Bugs are shared/authoritative, so they live here, not in memory. Find a bug →
  add its file; fix it → remove it; sync in the same change as the code. See `docs/bugs/README.md`.
- **Code is the source of truth**, above docs and comments. Verify code-shaped claims against the code.

**The repo stays PURE — no design docs.** The only prose the repo carries is: build + architecture (this
file), how-to-use (README + API comments), and `docs/bugs/`. Design *rationale* graduates to memory (above);
*vision*/speculative work lives at most in an ephemeral plan that dies when the work lands — never a
checked-in artifact. **No artifact — doc, memory, or comment — may present unbuilt or unverified work as
settled:** rationale records a decision already grounded; vision stays disposable. (A shared `docs/decisions/`
rationale tier, bugs-sheet style, is a possible future move — not adopted; revisit if collaborators appear.)

When about to record something SOP-shaped into a checked-in file, flag it for the user's approval —
don't add it silently.

## Comment hygiene (the Doxygen paradigm)

Doxygen generates the API reference + class/include/collaboration/call graphs from the code ITSELF
(`Doxyfile` at repo root — tooling config; output to `D:\CB-tmp\doxygen`, a build artifact, never
committed). So **the code is the `what`**; comments carry only what the generated mirror can't derive.

- **No comment for what Doxygen already shows** — signatures, types, structure, "this is class/function X",
  restating what the line does. Redundant narration is DELETED, not written. The mirror shows it.
- **Comments exist ONLY as Doxygen annotations** (`/// @brief`, `@param`, `@return`, `@note`, `@warning`,
  `@invariant`, `@pre`/`@post`) — never plain prose comments. One form, so every kept comment lands in the
  generated reference.
- **Annotate only the non-derivable:** the *why* (rationale, a failed approach, a case-sensitivity / ordering
  trap), the *contract* (ownership, pre/post-conditions, invariants, units), the *gotcha*. If it restates the
  code, cut it.
- **Verified or gone.** An annotation is checked against the code the moment it's written or touched; a stale
  or wrong annotation is a bug — fix or delete it, never leave it lying (same leave-on-obsolete spirit as
  `docs/bugs/`).
- **Deep rationale that outlives one symbol → memory** (the design-rationale tier), not a wall of comment.

Going forward this is the only comment style; a retroactive sweep converts/prunes legacy comments to it
(verify-first, then annotate). A whole-tree sweep is merge-hostile — run it against a quiesced tree.
