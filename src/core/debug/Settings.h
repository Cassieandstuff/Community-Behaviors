#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace CB::core::debug {

/// @file
/// @brief CB's settings, in three files under Data/SKSE/Plugins/Community Behaviors/:
///        - settings.ini, written by the build and replaced by every deploy (cmake/DebugList.cmake). Read only.
///        - player.ini, the player's own keys (kPlayerKeys) while they differ from their default. A deploy never touches
///          it. The first launch without it fills it from the installed settings.ini.
///        - debug.ini, every other choice made in game (the debug page), kept until a deploy changes settings.ini.
///        A player key reads player.ini, then the build's settings.ini; any other key reads debug.ini, then settings.ini.
/// @note  The files are parsed once per process, on first use; markers are re-checked on every call.

    /// @brief Whether the kFlags row `id` (DebugFlags.h) is on: its IniBool key, or the presence of its MarkerFile under
    ///        Data/community_behaviors/.
    /// @note An absent, empty or unrecognized IniBool value yields the row's default for THIS build (defOnDebug
    ///       unless NDEBUG). An unknown `id` logs an error and yields false (and fails the build: cmake/DebugList.cmake).
    bool FlagOn(std::string_view id);

    /// @brief Whether the debug list entry `id` (kEntries, a debug.json's) is on: its key in [Debug List], else its
    ///        default. A kFlags id is read as FlagOn reads it.
    /// @note  Cheap enough to ask before any work: an entry that's off costs one lookup.
    bool On(std::string_view id);

    /// @brief Makes the flag or debug list entry `id` read as off from now on, whatever settings.ini or its marker file says.
    /// @param reason what forced it (a mod found by the compatibility registry); shown by ForcedOffReason.
    /// @pre   Called before the first FlagOn(id): callers cache, so a flag already read keeps its value.
    /// @note  An unknown `id` logs an error and changes nothing.
    void ForceOff(std::string_view id, std::string_view reason);

    /// @return Why `id` was forced off by ForceOff, or empty when it was not.
    std::string ForcedOffReason(std::string_view id);

    /// @brief `[section] key` (a non-flag value) from the file it belongs to, or `def` when none holds it.
    std::string Value(std::string_view section, std::string_view key, std::string_view def = {});

    /// @brief Logs what settings said before the log opened (player.ini started, debug.ini dropped, an unknown flag):
    ///        call once, right after the log opens.
    void LogPending();

    /// @brief Saves `[section] key`: a player key to player.ini (removed there when `value` is its default), anything else
    ///        to debug.ini. settings.ini is never written.
    /// @note A flag already read keeps its value until the next launch: FlagOn callers cache.
    /// @return false when the file could not be written (logged).
    bool SetValue(std::string_view section, std::string_view key, std::string_view value);

    /// @brief Removes `[section] key` from player.ini or debug.ini; true when nothing is left to remove.
    bool RemoveValue(std::string_view section, std::string_view key);

    /// @brief Every `key = value` of `[section]`: settings.ini's, then debug.ini's and player.ini's over them.
    std::vector<std::pair<std::string, std::string>> Values(std::string_view section);

    /// @brief How many times SetValue or RemoveValue changed a value this session: a reader caching what it read
    ///        reads again when this moves.
    std::uint32_t Generation();

}  // namespace CB::core::debug
