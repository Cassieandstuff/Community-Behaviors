#pragma once

#include <cmath>
#include <algorithm>
#include <cstdlib>
#include <optional>
#include <string>
#include <string_view>

/// @file
/// @brief The rule for a choice in debug.ini, shared by the plugin (Settings.cpp) and the converter's Debug tab.
/// @note  Beside each choice, [Set Over] keeps the default it was made over. An update drops a choice only when that one
///        default changed: a round can ship an experiment on, and every other choice stays.
/// @note  Dependency-free, as DebugFlags.h: the converter shares none of the plugin's bindings.

namespace CB::core::debug::choice {

    inline constexpr const char* kOverSection = "Set Over";

    /// @brief The key in [Set Over] that holds the default `[section] key` was set over.
    inline std::string OverKey(std::string_view section, std::string_view key) { return std::string(section) + "|" + std::string(key); }

    inline std::string Trimmed(std::string_view v)
    {
        const auto b = v.find_first_not_of(" \t");
        if (b == std::string_view::npos) return {};
        return std::string(v.substr(b, v.find_last_not_of(" \t") - b + 1));
    }

    /// @brief Whether two ini values mean the same: booleans by name (any case), numbers by value (0x0 == 0, 0.500 == 0.5).
    inline bool Same(std::string_view a, std::string_view b)
    {
        const std::string x = Trimmed(a), y = Trimmed(b);
        if (x == y) return true;
        const auto is = [](const std::string& s, std::string_view word) {
            return s.size() == word.size() && std::equal(s.begin(), s.end(), word.begin(), [](char c, char w) { return (c | 0x20) == w; });
        };
        const auto boolOf = [&](const std::string& s) -> std::optional<bool> {
            if (is(s, "true")) return true;
            if (is(s, "false")) return false;
            return std::nullopt;
        };
        if (const auto bx = boolOf(x), by = boolOf(y); bx && by) return *bx == *by;
        if (x.empty() || y.empty()) return false;
        char*        ex = nullptr;
        char*        ey = nullptr;
        const double nx = std::strtod(x.c_str(), &ex), ny = std::strtod(y.c_str(), &ey);
        if (*ex || *ey) return false;
        return std::abs(nx - ny) <= 1e-6 * (std::max)({ 1.0, std::abs(nx), std::abs(ny) });
    }

    /// @brief Whether a choice still counts. `over` is what it was set over, `now` today's default; either may be unknown.
    /// @note  Without a record (a debug.ini from before [Set Over]) it counts.
    inline bool Stands(const std::optional<std::string>& over, const std::optional<std::string>& now)
    {
        return !over || !now || Same(*over, *now);
    }

}  // namespace CB::core::debug::choice
