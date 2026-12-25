#pragma once

#include <atomic>

/// @file
/// @brief Whether CB has stood down: a mod that changes graphs while the game runs is installed, and the game runs as if CB
///        were not (core/bootstrap/Compat.h decides and does the rest).
/// @note  Read on every hooked call, so a plain atomic load and nothing else.

namespace CB::platform::hooks {

    namespace detail {
        inline std::atomic<bool> g_stoodDown{ false };
    }

    /// @return true once CB has stood down. Every hook chain then passes straight to the original, the owned classes'
    ///         objects keep vanilla's vtable, and CB's input and messages are ignored.
    [[nodiscard]] inline bool StoodDown() noexcept { return detail::g_stoodDown.load(std::memory_order_acquire); }

    /// @brief Marks CB stood down. Only core::bootstrap::compat calls it, before it hands back what CB installed.
    inline void MarkStoodDown() noexcept { detail::g_stoodDown.store(true, std::memory_order_release); }

}  // namespace CB::platform::hooks
