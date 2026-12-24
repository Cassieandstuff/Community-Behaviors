#pragma once

#include <PCH.h>

/// @file
/// @brief The game's start-up registration of its resource files.

namespace CB::platform::game {

    /// @brief Registers every archive (the INI's lists, Update.bsa, each plugin's BSAs), then the loose files: the
    ///        "data\\" prefix, or each prefix of sResourcePrefixList. Runs once, in WinMain's init on the main thread,
    ///        before the renderer and the window exist.
    /// @note This is the only time a loose file enters the resource ID index (DAT_143271d00 on 1.6.1170). Its insert
    ///       moves the index's nodes in place with no lock, so a file created later is never found by ID: an animation
    ///       loads by its CRC triple alone (CB-17). Only the RegisterPrefix console command runs the scan again.
    void BSResource_InitArchives();

}  // namespace CB::platform::game
