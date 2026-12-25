#pragma once

#include <config/components/Components.h>

#include <vector>

/// @file
/// @brief The plugin side of <CB-Components.h>: CB's listener for every sender's component messages, and the close after
///        which the compile uses what came.

namespace CB::core::resolve {

    /// @brief Listens to every sender for CB_COMPONENTS_MESSAGE.
    /// @pre   From SKSEPluginLoad, so the listener is in before any plugin's kPostLoad.
    /// @note  SKSE keeps one entry per listening plugin and sender, so this is CB's one listener for every sender: it also
    ///        hears other plugins' broadcasts, and reads a message only after checking its type and length.
    void ListenForComponents();

    /// @brief Closes the declarations: a message after this is LATE. Idempotent, from any thread.
    /// @note  Called by whatever first waits on Init or needs the declarations or the cache key (in a normal launch the
    ///        archives' hook, after every plugin's kPostLoad and kPostPostLoad, the two moments plugins dispatch in), and at
    ///        kInputLoaded as a backstop, so nothing waits on a close that can't come. No timeout: a slow launch must not
    ///        drop declarations a fast one keeps.
    void CloseComponents();

    /// @brief Waits until the declarations close.
    void WaitComponentsClosed();

    /// @return every declaration taken, in arrival order (SymbolInjector::AddPlugins sorts them). Valid once closed.
    const std::vector<CB::config::components::Declaration>& Components();

}  // namespace CB::core::resolve
