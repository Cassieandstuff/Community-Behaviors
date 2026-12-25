#pragma once

#include <bit>
#include <cmath>
#include <cstdint>
#include <optional>
#include <string_view>

/// @file
/// @brief What one float slot of a generated frame says (game-free).

namespace CB::platform::anim {

    /// @brief Havok's value for a slot no clip wrote (about 3.4e38): the engine's blends keep it apart from real values.
    inline constexpr std::uint32_t kUnwrittenBits = 0x7F7FFFEE;

    /// @brief Anything this large is the unwritten value or a product of it, never authored data.
    inline constexpr float kUnwrittenFrom = 1e30f;

    /// @return `value`, or nothing when the slot is unwritten.
    inline std::optional<float> Written(float value)
    {
        if (!std::isfinite(value) || std::fabs(value) >= kUnwrittenFrom) return std::nullopt;
        return value;
    }

    /// @param data       the float slot track's values
    /// @param count      how many it holds
    /// @param onFraction the track's share of the output; 0 = nothing generated it
    /// @return slot `index`'s value, or nothing when it is unwritten or the track does not hold it.
    inline std::optional<float> SlotValue(const float* data, int count, float onFraction, int index)
    {
        if (!data || !(onFraction > 0.0f) || index < 0 || index >= count) return std::nullopt;
        return Written(data[index]);
    }

    /// @return what follows `<scope>:` in `slot`, or nothing when the slot is not of that scope. Compared exactly.
    constexpr std::string_view NameInScope(std::string_view slot, std::string_view scope)
    {
        if (slot.size() <= scope.size() + 1 || !slot.starts_with(scope) || slot[scope.size()] != ':') return {};
        return slot.substr(scope.size() + 1);
    }

}  // namespace CB::platform::anim
