#pragma once

#include <atomic>
#include <string>

/// @file
/// @brief The plugin on DevBench (github.com/alandtse/devbench): its tools and events on the shared bench an agent or a script drives
///        over MCP and REST on 127.0.0.1. DevBench is a mod of its own; without it nothing here does anything.
/// @note  Tools: `cb.perf` (the hitch watch's recent seconds, platform/profile/Hitch) and `cb.feature` (switches a feature offers for a
///        test, on and off while the game runs). Events: `cb.hitch`, a second in which a frame took long.

namespace CB::platform::bench {

    /// @brief Finds DevBench and registers the tools. @pre SKSE has sent kPostLoad. Called once.
    void Connect();

    /// @brief Whether DevBench was found.
    [[nodiscard]] bool Connected() noexcept;

    /// @brief Publishes `payloadJson` under `topic` (namespaced: "cb.<what>"); nothing without DevBench. Any thread.
    void Emit(const char* topic, const std::string& payloadJson);

    /// @brief A switch `cb.feature` lists, reads and sets: `on`, which the feature reads itself (relaxed). `name` and `about` are kept
    ///        (string literals). @note Safe from a static initializer; the first of a name wins.
    bool AddSwitch(const char* name, const char* about, std::atomic<bool>& on);

}  // namespace CB::platform::bench
