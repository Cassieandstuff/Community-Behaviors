#pragma once

#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

/// @file
/// @brief The modules CB caught hooking a graph-creation call too late to stand down (at kDataLoaded): remembered, so the
///        next launch stands down before installing anything while the same file is still there.
/// @note  Only that finding writes an entry, so the file can never stand CB down for something that isn't at the sites.
///        Game-free, so cb-tests checks it; the plugin reads and writes the file (core/bootstrap/Compat).

namespace CB::config::compat {

    /// @brief One remembered module.
    struct LateHook {
        std::string file;   ///< the DLL's file name, as the module reported it
        std::string hash;   ///< FNV-1a 64 of the file's bytes, 16 hex digits, when it was caught
    };

    /// @brief The file's lines: "<file>\t<hash>". Blank lines and lines starting with '#' are skipped, and so is a line
    ///        without both fields.
    std::vector<LateHook> ParseLateHooks(std::string_view text);

    /// @return `hooks` as the file holds them, with a comment line saying what it is.
    std::string FormatLateHooks(const std::vector<LateHook>& hooks);

    /// @brief What a remembered module is at this launch.
    struct LateHookCheck {
        std::vector<LateHook> still;     ///< the same file, unchanged: CB stands down for it
        std::vector<LateHook> dropped;   ///< gone, or changed (an update may have removed the hook): checked again as normal
    };

    /// @param hashNow the file's hash at this launch, or nullopt when it isn't there.
    LateHookCheck CheckLateHooks(const std::vector<LateHook>& hooks, const std::function<std::optional<std::string>(std::string_view file)>& hashNow);

    /// @return `hooks` with `hook` in it: an entry for the same file is replaced, so one file has one entry.
    std::vector<LateHook> RememberLateHook(std::vector<LateHook> hooks, LateHook hook);

}  // namespace CB::config::compat
