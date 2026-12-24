#pragma once

namespace CB::core::debug {

    /// @brief Registers SKSE Menu Framework > Community Behaviors > Settings (the player's on/off settings) and Debug (the
    ///        one debug list: search, All off, this round's experiments, then every drawing, text, log and tool by group).
    /// @pre   SMF is loaded (kDataLoaded); a no-op without it.
    void InstallPages();

}  // namespace CB::core::debug
