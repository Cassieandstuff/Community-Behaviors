# ============================================================================
# Community Behaviors.
#
# TOP-LEVEL build: the runtime SKSE plugin (CommonLibSSE-NG) that compiles Havok
# behavior graphs over a mod load order + serves them, the Behavior Converter, and
# the build-time gates.
#
# CONSUMED as a subproject (FetchContent / add_subdirectory): exposes ONLY the
# public API surface — the `cb::CB-API` target (<CB-API.h>) over HKY-SDK —
# so a tool (e.g. a behavior editor) merges a load order IDENTICALLY to the CB
# compiler, WITHOUT pulling in CommonLibSSE, the SKSE plugin, or the converter.
# New consumers should link HKY-SDK (hky::core) directly.
#
# Env contract (top-level build only):
#   VCPKG_ROOT            — vcpkg clone (toolchain, via the preset)
#   SKYRIM_MODS_FOLDER / SKYRIM_TOOLS_FOLDER — deploy roots, read only by BUILDER (see its README)
#   CB_REGEN_SOURCE       — root of <Name>.hky regen source folders (arms the derived-bundle regen)
#   SCT_BASE_MASTER_DIR   — where each regenerated bundle's current/previous diff links go
#   BUILDER_ASSET_CACHE   — where the regenerated bundles are cached, shared across build trees (BUILDER's README)
#
# Consumer contract (subproject): the consumer's toolchain must provide ryml, lz4 and nlohmann_json
# (find_package CONFIG, for HKY-SDK and VFS). Link `cb::CB-API`.
# ============================================================================
cmake_minimum_required(VERSION 3.25)

# CB_COMMONLIB_SOURCE_DIR compiles a CommonLibSSE-NG checkout in place of the commonlibsse-ng port (Home sets it to a
# topic's CommonLib worktree). Read before project(): vcpkg installs the manifest there, and the port is its default
# feature, so a source build doesn't also compile the port.
set(CB_COMMONLIB_SOURCE_DIR "" CACHE PATH "A CommonLibSSE-NG source tree to compile instead of the commonlibsse-ng port")
if(CB_COMMONLIB_SOURCE_DIR)
    set(VCPKG_MANIFEST_NO_DEFAULT_FEATURES ON)
endif()

project(CommunityBehaviors VERSION 0.5.2 LANGUAGES CXX C
        DESCRIPTION "Community Behaviors — runtime Havok behavior-graph compiler")

# The language level, the directory-wide definitions and CommonLibSSE-NG's options: everything CommonLib compiles
# under, in the one file the commonlibsse-ng port compiles it with too (see the CommonLibSSE-NG section below).
include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/ports/commonlibsse-ng/CommonLibConfig.cmake")

# CMAKE_CURRENT_SOURCE_DIR (not CMAKE_SOURCE_DIR) so the CB cmake/ modules resolve even when CB is
# add_subdirectory'd into another project (consumed mode — CMAKE_SOURCE_DIR would be the consumer's root).
list(APPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/cmake")

# Consumption mode. Full standalone build ONLY when CB is the top-level project AND not asked for the
# API-only surface. Two ways to get API-only: add_subdirectory'd into another build (FetchContent
# — not top-level), or CB_API_ONLY=ON (vcpkg builds CB as top-level, so the portfile passes this).
option(CB_API_ONLY "Build only the cb-api surface (for vcpkg / library consumers)" OFF)
option(CB_BUILD_CONVERTER "Build the Behavior Converter GUI tool (+ the derived-bundle regen)" ON)
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR AND NOT CB_API_ONLY)
    set(CB_STANDALONE ON)
else()
    set(CB_STANDALONE OFF)
endif()

# ── HKY-SDK: the engine (built in BOTH modes) ───────────────────────────────────
# HKY-SDK (github.com/Cassieandstuff/HKY-SDK, private) is the shared engine CB used to carry as src/engine: codecs,
# the class schema, units, compile/decompile/merge, rules, relay (hky::core) and the locomotion model
# (hky::locomotion). It also owns schema/ (compiled into hky::core) and its version (HKY_SCHEMA_VERSION), and ships its
# debug probes (hky_builder_probes).
# Local builds point FETCHCONTENT_SOURCE_DIR_HKY-SDK at a checkout. The engine's tests (engine-tests) build and run in
# HKY-SDK's own build; here only with -DCB_BUILD_HKY_TESTS=ON, so a test file's mistake can't fail the plugin's build.
include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/SctSources.cmake")   # sct_collect_sources() — the underscore-exclusion source glob
include(FetchContent)
option(CB_BUILD_HKY_TESTS "Also build HKY-SDK's tests (engine-tests) in this tree" OFF)
# FORCE: a tree configured before this option kept HKY_BUILD_TESTS ON in its cache.
set(HKY_BUILD_TESTS ${CB_BUILD_HKY_TESTS} CACHE BOOL "Build HKY-SDK's tests" FORCE)
# hky::nav: the game's navmeshes as Detour tiles, built per loaded cell for parkour's ways (needs recastnavigation).
set(HKY_BUILD_NAV ON CACHE BOOL "Build hky::nav, navmeshes over Recast & Detour" FORCE)
FetchContent_Declare(HKY-SDK
    GIT_REPOSITORY https://github.com/Cassieandstuff/HKY-SDK.git
    GIT_TAG        16da01e0f988b84e317b0b32579c11b14280804d)
FetchContent_MakeAvailable(HKY-SDK)
get_property(HKY_SCHEMA_DIR GLOBAL PROPERTY HKY_SCHEMA_SOURCE_DIR)

add_subdirectory(API)              # the single public API facade (<CB-API.h>): resolve + anim + schema

# When consumed as a subproject, the resolution surface is all we expose — stop here so a consumer
# never configures the plugin / converter / tools / CommonLibSSE.
if(NOT CB_STANDALONE)
    message(STATUS "Community Behaviors: consumed as a subproject — exposing cb-api over HKY-SDK "
                   "only (plugin, converter, tools, CommonLibSSE skipped). Consumer must provide ryml, lz4 and nlohmann_json.")
    return()
endif()

# ════════════════════════════════════════════════════════════════════════════════
# TOP-LEVEL ONLY below here — the full CB build (plugin + converter + gates).
# ════════════════════════════════════════════════════════════════════════════════
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")

# ── CommonLibSSE-NG: the private MIT tree, from the overlay port cmake/ports/commonlibsse-ng ──
# vcpkg builds it once per port version, triplet and toolchain and keeps it in its binary cache; the port pins the commit
# and compiles it under cmake/ports/commonlibsse-ng/CommonLibConfig.cmake. Reading the private repository needs git
# credentials for github.com/Cassieandstuff.
# CB_COMMONLIB_SOURCE_DIR (set at the top) compiles a checkout here instead, under the same settings.
if(CB_COMMONLIB_SOURCE_DIR)
    message(STATUS "CommonLibSSE-NG: source at ${CB_COMMONLIB_SOURCE_DIR}")
    add_subdirectory("${CB_COMMONLIB_SOURCE_DIR}" "${CMAKE_BINARY_DIR}/CommonLibSSE")
else()
    find_package(CommonLibSSE CONFIG REQUIRED)
    message(STATUS "CommonLibSSE-NG: port at ${CommonLibSSE_DIR}")
endif()

include(CommonLibSSE)   # add_commonlibsse_plugin() — SHARED lib + generated version-data TU

# ── BUILDER: stage, deploy and package (github.com/Cassieandstuff/libs-BUILDER, README there) ──
# Every shipped product builds into build/<preset>/stage/<config>/<Name>; a build then deploys that stage to
# $SKYRIM_MODS_FOLDER / $SKYRIM_TOOLS_FOLDER (-DBUILDER_DEPLOY=OFF: stage only), and `--target package` zips it.
include(FetchContent)
FetchContent_Declare(BUILDER
    GIT_REPOSITORY https://github.com/Cassieandstuff/libs-BUILDER.git
    GIT_TAG        5910fa7f280daf2c0f6148b7adbdc068d9b9ab89)
FetchContent_MakeAvailable(BUILDER)

# ── MASHER: the input layer (github.com/Cassieandstuff/libs-MASHER, README there) ──
# The query buffer (Advanced Input), the UI host's taking of input and the input context, over the game's one input
# dispatch. Shared with other plugins at runtime: the first copy loaded owns the hook. Compiles against CommonLibSSE,
# so it is made available after it.
FetchContent_Declare(MASHER
    GIT_REPOSITORY https://github.com/Cassieandstuff/libs-MASHER.git
    GIT_TAG        936c414e5c91f8010c33f3c50a186f6cf8ab4111)
FetchContent_MakeAvailable(MASHER)

# common/: what features build against — the feature SDK and the config scanner. Top-level only.
add_subdirectory(common/feature-sdk)
add_subdirectory(common/config)

# ── The plugin ─────────────────────────────────────────────────────────────────
# src/ is the private include root; each Foo.cpp sits beside its Foo.h.
find_package(minhook CONFIG REQUIRED)   # function-ENTRY hooking (CommonLib's trampoline is call-site only)
find_package(ryml CONFIG REQUIRED)      # YAML front-end (imported target visible at this scope for the link)

# The plugin is src/platform/ (the runtime SDK: hooks, takeover, link shim, registry), src/core/ (Plugin.cpp +
# the pipeline stages discover -> resolve -> serve, plus bootstrap and debug) and the graph features under
# src/features/, compiled straight into the plugin target.
sct_collect_sources(CB_PLATFORM_SOURCES "${CMAKE_SOURCE_DIR}/src" "${CMAKE_SOURCE_DIR}/src/platform/*.cpp")
sct_collect_sources(CB_CORE_SOURCES    "${CMAKE_SOURCE_DIR}/src" "${CMAKE_SOURCE_DIR}/src/core/*.cpp")
sct_collect_sources(CB_FEATURE_SOURCES "${CMAKE_SOURCE_DIR}/src" "${CMAKE_SOURCE_DIR}/src/features/*.cpp")

# add_commonlibsse_plugin bakes in the CommonLibSSE version-data TU (SKSEPluginVersion) + links CommonLibSSE
# — Plugin.cpp defines only SKSEPluginLoad.
# The plugin's SKSE name, CommunityBehaviors, is a public promise: other plugins Dispatch their components to it
# (include/CB-Components.h, CB_COMPONENTS_RECEIVER). Renaming the target breaks them.
add_commonlibsse_plugin(CommunityBehaviors SOURCES ${CB_PLATFORM_SOURCES} ${CB_CORE_SOURCES} ${CB_FEATURE_SOURCES})
target_compile_features(CommunityBehaviors PRIVATE cxx_std_23)

# src/ is the private include root: headers resolve folder-prefixed (e.g. "core/resolve/Resolver.h",
# <platform/hooks/hookslib.h>, "features/ERGate.h"). src/core/pch/ holds the force-include-tier shared headers
# (PCH.h, PluginLogger.h), on the path so their bare quoted includes resolve everywhere.
target_include_directories(CommunityBehaviors PRIVATE "${CMAKE_SOURCE_DIR}/src" "${CMAKE_SOURCE_DIR}/src/core/pch")
# SKSE Menu Framework's consumer header (lib/SKSEMenuFramework, vendored as published): the in-game config pages.
target_include_directories(CommunityBehaviors PRIVATE "${CMAKE_SOURCE_DIR}/lib/SKSEMenuFramework")
# The CB SDK (lib/cb-sdk, github.com/Cassieandstuff/CB-SDK): the reconstructed Havok + Bethesda source, compiled into
# the plugin. HK_EXE_GLOBALS_BY_REFERENCE makes every global the exe owns an extern reference the schema link shim
# binds at load, so the compiled code runs on the game's heaps, singletons and hkClass records. Its roots (<Common/…>
# <Behavior/…> <BSHavok/…> …) share no file path with the roots above.
set(CB_SDK_DIR "${CMAKE_SOURCE_DIR}/lib/cb-sdk" CACHE PATH "The CB SDK this plugin compiles")
set(HK_LAYOUT_CHECK OFF CACHE BOOL "" FORCE)
add_subdirectory("${CB_SDK_DIR}" "${CMAKE_BINARY_DIR}/cb-sdk" EXCLUDE_FROM_ALL)
target_compile_definitions(hkCompileOptions INTERFACE HK_EXE_GLOBALS_BY_REFERENCE)
target_compile_definitions(CommunityBehaviors PRIVATE HK_EXE_GLOBALS_BY_REFERENCE)
target_link_libraries(CommunityBehaviors PRIVATE HavokExtensions)

# Engine symbol registry: src/platform/hooks/registry/engine.yaml (the single hand-edited source of every engine
# address CB uses beyond CommonLib) baked into a constexpr header at build time — see
# cmake/EmbedEngineRegistry.cmake and <platform/hooks/registry/Registry.h>.
set(_cb_gen_dir "${CMAKE_BINARY_DIR}/generated")
set(_cb_engine_reg "${_cb_gen_dir}/platform/hooks/registry/EngineRegistry.gen.h")
# The same rows' `mangled` entries also generate the schema link shim and Override's identities
# (<platform/hooks/takeover/SchemaShim.h>, <platform/hooks/Override.h>).
set(_cb_shim_asm "${_cb_gen_dir}/platform/hooks/registry/SchemaShim.gen.asm")
set(_cb_shim_cpp "${_cb_gen_dir}/platform/hooks/registry/SchemaShim.gen.cpp")
set(_cb_identity "${_cb_gen_dir}/platform/hooks/registry/SchemaIdentity.gen.h")
add_custom_command(
    OUTPUT  "${_cb_engine_reg}" "${_cb_shim_asm}" "${_cb_shim_cpp}" "${_cb_identity}"
    COMMAND "${CMAKE_COMMAND}"
            "-DREGISTRY_YAML=${CMAKE_SOURCE_DIR}/src/platform/hooks/registry/engine.yaml"
            "-DSDK_ROOT=${CB_SDK_DIR}"
            "-DOUT_H=${_cb_engine_reg}"
            "-DOUT_SHIM_ASM=${_cb_shim_asm}"
            "-DOUT_SHIM_CPP=${_cb_shim_cpp}"
            "-DOUT_IDENTITY_H=${_cb_identity}"
            -P "${CMAKE_SOURCE_DIR}/cmake/EmbedEngineRegistry.cmake"
    DEPENDS "${CMAKE_SOURCE_DIR}/src/platform/hooks/registry/engine.yaml" "${CMAKE_SOURCE_DIR}/cmake/EmbedEngineRegistry.cmake"
            "${CB_SDK_DIR}/Tools/cbmatch/registry.yaml"
            "${CB_SDK_DIR}/Tools/Reconstruction/generated/ExeClasses.yaml"
            "${CB_SDK_DIR}/Tools/Reconstruction/generated/Defined.yaml"
        "${CB_SDK_DIR}/Tools/Reconstruction/generated/Referenced.yaml"
    COMMENT "Generating the engine symbol registry and the schema link shim from src/platform/hooks/registry/engine.yaml"
    VERBATIM)
add_custom_target(cb_engine_registry DEPENDS "${_cb_engine_reg}" "${_cb_shim_asm}" "${_cb_shim_cpp}" "${_cb_identity}")
# The shim's asm half builds in its own object library: CommonLib's INTERFACE options (/Zc:preprocessor) reach every
# source of a target that links it, and ml64 given that option exits cleanly without writing an object.
enable_language(ASM_MASM)
add_library(cb_schema_shim_asm OBJECT "${_cb_shim_asm}")
add_dependencies(cb_schema_shim_asm cb_engine_registry)
add_dependencies(CommunityBehaviors cb_engine_registry)
target_sources(CommunityBehaviors PRIVATE "${_cb_engine_reg}" "${_cb_identity}" "${_cb_shim_cpp}" $<TARGET_OBJECTS:cb_schema_shim_asm>)
target_include_directories(CommunityBehaviors PRIVATE "${_cb_gen_dir}")

# The compile's identity (cmake/CompileSources.cmake): a hash over every source that decides what the behavior cache, the
# animation ledger and the adsf summaries hold, so an install that leaves them alone starts warm. Run on every build; the
# header changes only when the hash does.
FetchContent_GetProperties(VFS)
FetchContent_GetProperties(NIFFER)
set(_cb_compile_roots
    "cb/core=${CMAKE_SOURCE_DIR}/src/core"
    "cb/platform=${CMAKE_SOURCE_DIR}/src/platform"
    "cb/common=${CMAKE_SOURCE_DIR}/common"
    "cb/include=${CMAKE_SOURCE_DIR}/include"
    "cb/cb-sdk=${CB_SDK_DIR}"
    "cb/cmake=${CMAKE_SOURCE_DIR}/cmake"
    "cb/CMakeLists.txt=${CMAKE_SOURCE_DIR}/CMakeLists.txt"
    "cb/vcpkg.json=${CMAKE_SOURCE_DIR}/vcpkg.json"
    "hky=${hky-sdk_SOURCE_DIR}"
    "masher=${masher_SOURCE_DIR}"
    "vfs=${vfs_SOURCE_DIR}"
    "niffer=${niffer_SOURCE_DIR}")
foreach(_f vcpkg-configuration.json Directory.Build.props)
    if(EXISTS "${CMAKE_SOURCE_DIR}/${_f}")
        list(APPEND _cb_compile_roots "cb/${_f}=${CMAKE_SOURCE_DIR}/${_f}")
    endif()
endforeach()
if(CB_COMMONLIB_SOURCE_DIR)
    list(APPEND _cb_compile_roots "commonlib=${CB_COMMONLIB_SOURCE_DIR}")
endif()
list(JOIN _cb_compile_roots "|" _cb_compile_roots_arg)
set(_cb_compile_sources "${_cb_gen_dir}/core/resolve/CompileSources.gen.h")
add_custom_target(cb_compile_sources
    COMMAND "${CMAKE_COMMAND}"
            "-DOUT_H=${_cb_compile_sources}"
            "-DROOTS=${_cb_compile_roots_arg}"
            "-DFEATURES=${CMAKE_SOURCE_DIR}/src/features"
            "-DTOOLCHAIN=${CMAKE_CXX_COMPILER_ID} ${CMAKE_CXX_COMPILER_VERSION} $<CONFIG> ${CMAKE_CXX_FLAGS} ${CMAKE_CXX_FLAGS_RELWITHDEBINFO} ${CMAKE_CXX_FLAGS_RELEASE} ${CMAKE_CXX_FLAGS_DEBUG} ${CMAKE_MSVC_RUNTIME_LIBRARY}"
            -P "${CMAKE_SOURCE_DIR}/cmake/CompileSources.cmake"
    BYPRODUCTS "${_cb_compile_sources}"
    COMMENT "Hashing the sources the compile's caches depend on"
    VERBATIM)
add_dependencies(CommunityBehaviors cb_compile_sources)

# The one debug list and the settings.ini a build ships (cmake/DebugList.cmake): kFlags plus every src/**/debug.json,
# data/settings/values.json and this round's data/settings/round.json. Every source is a dependency, so the check that
# each FlagOn / On names a listed id runs on every change.
# settings.ini always goes into the bundle stage, so every deploy replaces the installed one: the player's own keys live
# in player.ini and the Debug page's choices in debug.ini, which the stage never holds (core/debug/Settings.cpp).
file(GLOB_RECURSE _cb_debug_inputs CONFIGURE_DEPENDS "${CMAKE_SOURCE_DIR}/src/*debug.json"
     "${CMAKE_SOURCE_DIR}/src/*.cpp" "${CMAKE_SOURCE_DIR}/src/*.h")
set(_cb_debug_list "${_cb_gen_dir}/core/debug/DebugList.gen.h")
set(_cb_settings_ini "${_cb_gen_dir}/settings.ini")
set(_cb_debug_stamp "${_cb_gen_dir}/core/debug/DebugList.stamp")
# The bundle stage (CB_HKY_STAGE, set below) mirrors Data, so the deploy puts it at Data/SKSE/Plugins/Community Behaviors.
set(_cb_staged_ini "${CMAKE_BINARY_DIR}/packed-hky/SKSE/Plugins/Community Behaviors/settings.ini")
add_custom_command(
    OUTPUT  "${_cb_debug_stamp}"
    BYPRODUCTS "${_cb_debug_list}" "${_cb_settings_ini}"
    COMMAND "${CMAKE_COMMAND}"
            "-DFLAGS_H=${CMAKE_SOURCE_DIR}/src/core/debug/DebugFlags.h"
            "-DVALUES_JSON=${CMAKE_SOURCE_DIR}/data/settings/values.json"
            "-DPLAYER_JSON=${CMAKE_SOURCE_DIR}/data/settings/player.json"
            "-DROUND_JSON=${CMAKE_SOURCE_DIR}/data/settings/round.json"
            "-DSRC_ROOT=${CMAKE_SOURCE_DIR}/src"
            "-DOUT_H=${_cb_debug_list}"
            "-DOUT_INI=${_cb_settings_ini}"
            -P "${CMAKE_SOURCE_DIR}/cmake/DebugList.cmake"
    COMMAND "${CMAKE_COMMAND}" -E touch "${_cb_debug_stamp}"
    DEPENDS ${_cb_debug_inputs} "${CMAKE_SOURCE_DIR}/cmake/DebugList.cmake"
            "${CMAKE_SOURCE_DIR}/data/settings/values.json" "${CMAKE_SOURCE_DIR}/data/settings/round.json"
            "${CMAKE_SOURCE_DIR}/data/settings/player.json"
    COMMENT "Generating the debug list and settings.ini (cmake/DebugList.cmake)"
    VERBATIM)
# Its own output, not a step of the command above: a build tree whose stamp is already current (one configured before the
# stage held the file) still copies it, and a staged file deleted by hand comes back. The touch keeps it newer than the
# stamp, so an up-to-date tree doesn't copy again.
add_custom_command(
    OUTPUT  "${_cb_staged_ini}"
    COMMAND "${CMAKE_COMMAND}" -E make_directory "${CMAKE_BINARY_DIR}/packed-hky/SKSE/Plugins/Community Behaviors"
    COMMAND "${CMAKE_COMMAND}" -E copy "${_cb_settings_ini}" "${_cb_staged_ini}"
    COMMAND "${CMAKE_COMMAND}" -E touch "${_cb_staged_ini}"
    DEPENDS "${_cb_debug_stamp}"
    COMMENT "Staging settings.ini (SKSE/Plugins/Community Behaviors)"
    VERBATIM)
add_custom_target(cb_debug_list DEPENDS "${_cb_debug_stamp}" "${_cb_staged_ini}")
add_dependencies(CommunityBehaviors cb_debug_list)

# hky::core + hky::locomotion = HKY-SDK, the engine; feature-sdk = the graph-feature SDK
# (<feature-sdk/FeatureRegistry.h>); config = the config scanner; ryml = YAML front-end;
# minhook = function-ENTRY hooks (the BSResource stream ctor); masher = the input layer.
target_link_libraries(CommunityBehaviors PRIVATE feature-sdk hky::core hky::locomotion hky::nav config ryml::ryml minhook::minhook masher::masher)

# Force-included PCH (RE/Skyrim.h before Windows.h; the whole SKSE API for every TU).
target_precompile_headers(CommunityBehaviors PRIVATE "${CMAKE_SOURCE_DIR}/src/core/pch/PCH.h")

# ── Dear ImGui + D3D11 backend, compiled INTO the plugin (no SKSE Menu Framework dependency) ──
# Drives CB's in-game overlays (the cold-compile progress bar, the debug HUD): the UI host draws ImGui frames after
# the game's hooked present call (see src/core/ui/UiHost.cpp). Fetched unconditionally (small; the converter's
# separate glfw/opengl3 `imgui` lib, below, reuses the same populated source). d3d11/dxgi for the
# swapchain + device the game hands us.
include(FetchContent)
FetchContent_Declare(imgui
    GIT_REPOSITORY https://github.com/ocornut/imgui.git
    GIT_TAG        docking
    GIT_SHALLOW    TRUE)
FetchContent_MakeAvailable(imgui)
add_library(imgui_dx11 STATIC
    "${imgui_SOURCE_DIR}/imgui.cpp"
    "${imgui_SOURCE_DIR}/imgui_draw.cpp"
    "${imgui_SOURCE_DIR}/imgui_tables.cpp"
    "${imgui_SOURCE_DIR}/imgui_widgets.cpp"
    "${imgui_SOURCE_DIR}/backends/imgui_impl_dx11.cpp"
    "${imgui_SOURCE_DIR}/backends/imgui_impl_win32.cpp")
target_include_directories(imgui_dx11 PUBLIC "${imgui_SOURCE_DIR}")
target_compile_definitions(imgui_dx11 PUBLIC IMGUI_DEFINE_MATH_OPERATORS)
set_target_properties(imgui_dx11 PROPERTIES CXX_STANDARD 17)
target_link_libraries(CommunityBehaviors PRIVATE imgui_dx11 d3d11 dxgi)

# ── Tracy profiler client, compiled INTO the plugin and inert until [Debug] bTracy=true ──
# Its own static lib: TracyClient.cpp must not get the plugin's force-included PCH. The defines are PUBLIC so every
# plugin TU sees the client exactly as it was built. MANUAL_LIFETIME + DELAYED_INIT: nothing starts (no thread, no
# socket) until platform/profile calls tracy::StartupProfiler; ON_DEMAND: nothing is recorded until a viewer connects.
# SOURCE_SUBDIR names a folder with no CMakeLists.txt, so Tracy's own CMake project is fetched but never added.
# The viewer must be the same version (0.13.1).
FetchContent_Declare(tracy
    GIT_REPOSITORY https://github.com/wolfpld/tracy.git
    GIT_TAG        v0.13.1
    GIT_SHALLOW    TRUE
    SOURCE_SUBDIR  cb-not-a-cmake-project)
FetchContent_MakeAvailable(tracy)
add_library(tracy_client STATIC "${tracy_SOURCE_DIR}/public/TracyClient.cpp")
target_include_directories(tracy_client PUBLIC "${tracy_SOURCE_DIR}/public")
target_compile_definitions(tracy_client PUBLIC
    TRACY_ENABLE TRACY_ON_DEMAND TRACY_MANUAL_LIFETIME TRACY_DELAYED_INIT TRACY_ONLY_LOCALHOST
    TRACY_NO_CRASH_HANDLER TRACY_NO_SAMPLING)
target_link_libraries(tracy_client PUBLIC ws2_32 dbghelp)
target_link_libraries(CommunityBehaviors PRIVATE tracy_client)

# ── DevBench: the plugin's tools and events on the shared bench (a separate mod; absent, nothing happens) ──
# Our own overlay port (cmake/ports/devbench-api) fetches DevBench's MIT interface files only.
find_package(devbench-api CONFIG REQUIRED)
target_link_libraries(CommunityBehaviors PRIVATE DevBench::API)

# ── Dev tools ────────────────────────────────────────────────────────────────────
# hky-tool (.hky pack/unpack/assemble, also unpacks the deployed master for diffing) comes with HKY-SDK.
add_subdirectory(tools/cbdiff)   # cbdiff: semantic diff of CB output vs a proven reference (Pandora)
enable_testing()
add_subdirectory(tools/cb-tests)       # cb-tests: unit tests over CB's own libraries (ctest; engine-tests comes with HKY-SDK)

# ── Bundle stage ────────────────────────────────────────────────────────────────
# Every shipped .hky is a DERIVED bundle the converter regenerates from $CB_REGEN_SOURCE (see
# cmake/GenerateBaseMaster.cmake), packed into this tree already shaped as the runtime serve path
# (community_behaviors/plugins/<Bundle>.hky), so the deploy is a straight mirror.
set(CB_HKY_STAGE "${CMAKE_BINARY_DIR}/packed-hky")

# The example movement and camera rules (data/Movement, data/Camera): staged at their Data path, so the deploy mirrors them with the bundles.
configure_file("${CMAKE_CURRENT_SOURCE_DIR}/data/Movement/CB_Examples.json"
               "${CB_HKY_STAGE}/SKSE/Plugins/Community Behaviors/Movement/CB_Examples.json" COPYONLY)
configure_file("${CMAKE_CURRENT_SOURCE_DIR}/data/Camera/CB_Examples.json"
               "${CB_HKY_STAGE}/SKSE/Plugins/Community Behaviors/Camera/CB_Examples.json" COPYONLY)

# Authored feature bundles (features/<Name>.hky: partitions in Git LFS + inject configs) assemble into the same
# stage; the plugin depends on them so a plugin build deploys them (HKY-SDK's hky_bundles, cmake/HkyBundle.cmake there).
hky_bundles(
    ROOT       "${CMAKE_SOURCE_DIR}/features"
    OUT_DIR    "${CB_HKY_STAGE}/community_behaviors/plugins"
    OUT_TARGET CB_FEATURE_BUNDLES_TARGET)
if(CB_FEATURE_BUNDLES_TARGET)
    add_dependencies(CommunityBehaviors ${CB_FEATURE_BUNDLES_TARGET})
endif()

# The "Community Behaviors" mod: DLL + pdb (the class schema is compiled into the DLL), the schema's debug probes
# (owned: community_behaviors/probes, read by the runtime trace) and the packed bundles (merged: a Skyrim.hky
# regenerated earlier stays). The regen (generate-base-master) is deliberately not a dependency: a plugin build ships
# whatever the stage already holds.
builder_stage_plugin(CommunityBehaviors MOD "Community Behaviors")
hky_builder_probes(MOD "Community Behaviors" TO community_behaviors/probes)
builder_stage_generated(MOD "Community Behaviors" DIR "${CB_HKY_STAGE}"
    DEPENDS CommunityBehaviors ${CB_FEATURE_BUNDLES_TARGET})
# Bundles earlier builds shipped and this one doesn't: the merging deploy would keep them in the mod.
# Relay Condition Test.hky (CBGameRelayCondition's test, which changed how a shield equip starts) is parked as
# features/_Relay Condition Test.hky.
builder_retire(MOD "Community Behaviors" PATHS "community_behaviors/plugins/Relay Condition Test.hky")
# CB's one TrueHUD widget library (src/platform/hud/TrueHud.h; today the target markers), compiled from
# swf/ by FFDec. TrueHUD keeps one library per plugin, so every CB widget lives in this one.
builder_stage_swf(MOD "Community Behaviors" SRC swf/CB_Widgets
    TO "Interface/CommunityBehaviors/CB_Widgets.swf")
builder_package(MOD "Community Behaviors" VERSION ${PROJECT_VERSION})

# ── DEV-ONLY: x64dbg auto-attach SKSE plugin (NEVER shipped) ─────────────────────
# A standalone SKSE plugin that spawns x64dbg attached to the game at startup, so early
# breakpoints (e.g. the LoadClips call site) can be caught without racing the launch.
# Opt-in + EXCLUDE_FROM_ALL + never staged by BUILDER, so it cannot reach end users.
# Enable with -DCB_BUILD_AUTOATTACH=ON, then build the CBDebugAutoAttach target explicitly.
option(CB_BUILD_AUTOATTACH "Build the DEV-ONLY x64dbg auto-attach SKSE plugin (never shipped)" OFF)
if(CB_BUILD_AUTOATTACH)
    add_subdirectory(tools/x64dbg-autoattach)
endif()

# ── The Behavior Converter (end-user + author GUI tool) ──────────────────────────
# Shares CB's whole engine; a GLFW + Dear ImGui desktop app — heavier deps (glfw + imgui via
# FetchContent), so gated: -DCB_BUILD_CONVERTER=OFF gives a lean plugin-only configure.
if(CB_BUILD_CONVERTER)
    # ── GLFW (windowing) ──────────────────────────────────────────────────────
    FetchContent_Declare(glfw
        GIT_REPOSITORY https://github.com/glfw/glfw.git
        GIT_TAG        3.4
        GIT_SHALLOW    TRUE)
    set(GLFW_BUILD_DOCS     OFF CACHE BOOL "" FORCE)
    set(GLFW_BUILD_TESTS    OFF CACHE BOOL "" FORCE)
    set(GLFW_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
    FetchContent_MakeAvailable(glfw)

    # ── glad (bundled pre-generated OpenGL 4.5 Core loader) ───────────────────
    # Before imgui, so imgui_impl_opengl3.cpp finds <glad/gl.h>.
    add_library(glad_gl_45_core STATIC "${CMAKE_SOURCE_DIR}/cmake/glad/src/gl.c")
    target_include_directories(glad_gl_45_core PUBLIC "${CMAKE_SOURCE_DIR}/cmake/glad/include")

    # ── Dear ImGui (docking branch) ───────────────────────────────────────────
    add_library(imgui STATIC
        "${imgui_SOURCE_DIR}/imgui.cpp"
        "${imgui_SOURCE_DIR}/imgui_draw.cpp"
        "${imgui_SOURCE_DIR}/imgui_tables.cpp"
        "${imgui_SOURCE_DIR}/imgui_widgets.cpp"
        "${imgui_SOURCE_DIR}/backends/imgui_impl_glfw.cpp"
        "${imgui_SOURCE_DIR}/backends/imgui_impl_opengl3.cpp")
    target_include_directories(imgui PUBLIC
        "${imgui_SOURCE_DIR}"
        "${imgui_SOURCE_DIR}/backends")
    target_link_libraries(imgui PUBLIC glfw glad_gl_45_core)
    target_compile_definitions(imgui PUBLIC IMGUI_DEFINE_MATH_OPERATORS)
    set_target_properties(imgui PROPERTIES CXX_STANDARD 17)

    # ── Raven (the rewrite's UI toolkit) ──────────────────────────────────────
    # Pinned by full commit: Raven's API is unstable and its history is a single line. Static, none of its examples,
    # tests, tools or web view. Off until the rewrite lands; the GLFW + ImGui stack above stays the converter's UI.
    option(CB_CONVERTER_RAVEN "Fetch and build Raven for the converter rewrite" OFF)
    if(CB_CONVERTER_RAVEN)
        FetchContent_Declare(raven
            GIT_REPOSITORY https://github.com/oscar-soirey/Raven.git
            GIT_TAG        4a05d6f11c79e5a6eae77d7fe26f702f5fea4331)
        set(RAVEN_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
        set(RAVEN_BUILD_TESTS    OFF CACHE BOOL "" FORCE)
        set(RAVEN_BUILD_TOOLS    OFF CACHE BOOL "" FORCE)
        set(RAVEN_BUILD_WEB      OFF CACHE BOOL "" FORCE)
        set(RAVEN_BUILD_SHARED   OFF CACHE BOOL "" FORCE)
        FetchContent_MakeAvailable(raven)
    endif()

    add_subdirectory(src/converter)
endif()
