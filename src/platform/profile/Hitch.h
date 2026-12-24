#pragma once

#include <chrono>
#include <cstdint>
#include <string>

/// @file
/// @brief The hitch watch: what the plugin spent, by whom, when a frame runs long (the debug list entry logs.hitches).
/// @note  Every hook subscriber is timed by the chain (its own time, the subscribers it calls taken off), and the background workers
///        that mark themselves with a Busy. Once a second, when a frame of it took over kSlow, the log names the most costly; once a
///        minute it says what the plugin spent in all.
/// @note  Why: the user saw the frame rate fall to single digits for half a minute at a time, at random, and nothing in the log said
///        why. Off, a Scope costs one relaxed load and a branch.

namespace CB::platform::profile::hitch {

    /// @brief Whether the watch runs.
    [[nodiscard]] bool On() noexcept;

    /// @brief A slot for `who` on `where` (both kept: string literals); the same pair has one. Called at install.
    std::uint32_t Register(const char* who, const char* where);

    /// @brief Times the scope against `slot`, less what nested Scopes on this thread took.
    class Scope {
    public:
        explicit Scope(std::uint32_t slot) noexcept;
        ~Scope();
        Scope(const Scope&)            = delete;
        Scope& operator=(const Scope&) = delete;

    private:
        std::uint32_t                         m_slot;
        std::chrono::steady_clock::time_point m_from;
        std::int64_t                          m_inner = 0;
        bool                                  m_on    = false;
    };

    /// @brief A background job's time, by `who` (a string literal).
    class Busy {
    public:
        explicit Busy(const char* who) noexcept;
        ~Busy();
        Busy(const Busy&)            = delete;
        Busy& operator=(const Busy&) = delete;

    private:
        std::uint32_t                         m_slot = 0;
        std::chrono::steady_clock::time_point m_from;
        bool                                  m_on = false;
    };

    /// @brief The last `seconds` seconds kept (at most 120), as JSON: { "seconds": [ { "at", "frames", "slow", "longestMs", "pluginMs",
    ///        "top": [ { "who", "where", "ms", "calls" } ] } ] }, the newest last.
    std::string RecentJson(int seconds);
    /// @brief Forgets the seconds kept.
    void Forget();

    /// @brief One frame of the game's has gone by (its length is taken from the wall clock; the argument is not read): once a second it reports.
    /// @pre   Called once a frame, from one thread (the player's movement frame).
    void Frame(float seconds);

}  // namespace CB::platform::profile::hitch

/// @brief Times the rest of the scope as `who` (a string literal) in the graph's nodes, for the hitch watch.
#define CB_HITCH(who)                                                                                         \
    static const std::uint32_t cb_hitch_slot_ = ::CB::platform::profile::hitch::Register(who, "the graph");   \
    const ::CB::platform::profile::hitch::Scope cb_hitch_(cb_hitch_slot_)
