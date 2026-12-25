#pragma once

#include <config/compat/Registry.h>

#include <span>
#include <string>
#include <vector>

/// @file
/// @brief The plugin side of the compatibility registry (<config/compat/Registry.h>): finds the mods CB does not coexist with
///        and acts on them before anything of CB's reads a flag.

namespace CB::core::bootstrap::compat {

    /// @brief What Preflight decided.
    enum class Verdict { Go, StandDown };

    /// @brief Scans Data/SKSE/Plugins for the registry's DLLs, switches off the features each found mod clashes with and
    ///        logs what it found. A banned mod (Severity::Banned) shows a message and stands CB down.
    /// @pre   First thing in SKSEPluginLoad after the logger: it must run before the first FlagOn.
    /// @return StandDown when a banned mod is installed: SKSEPluginLoad then installs nothing and returns.
    /// @note  A file scan, not a loaded-module check: it needs no other plugin to have loaded yet, so the answer does not
    ///        depend on load order. Postflight checks it against what really loaded.
    Verdict Preflight();

    /// @brief Checks the two calls a mod can only hook to add to a graph as it is created (the symbol-map build and
    ///        LoadClips, engine.yaml), and stands CB down if either leads out of the exe: a snapshot of the module goes to
    ///        the log, and a message names it.
    /// @pre   At kPostPostLoad: every plugin's load-time hooks are in, and Havok's start-up and the first game file are
    ///        still to come, so CB can hand back all it installed (the log of 2026-12-24: the animation data is served
    ///        before kDataLoaded, so later would be too late).
    /// @param late true at kDataLoaded, for a mod that hooked after kPostPostLoad: CB has served its animation data by then,
    ///        so it can't stand down whole. It logs the snapshot and shows the message, and keeps running.
    void CheckInjectionSites(bool late = false);

    /// @brief Compares the preflight scan with the modules that loaded, and logs every disagreement (a DLL the scan
    ///        found that did not load; a DLL that loaded but the scan missed).
    /// @pre   After every SKSE plugin has loaded (kPostLoad).
    /// @note  Changes nothing: a disagreement means the registry or the scan is wrong, and says so.
    void Postflight();

    /// @return What Preflight found, in table order. Empty before it runs; stable after.
    const std::vector<CB::config::compat::Finding>& Findings();

    /// @return One line per disagreement Postflight found; empty when it agreed (or has not run).
    std::vector<std::string> Drift();

}  // namespace CB::core::bootstrap::compat
