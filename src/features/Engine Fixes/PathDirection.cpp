#include "PCH.h"

#include <platform/game/Movement.h>
#include <platform/hooks/Override.h>

#include <atomic>
#include <cmath>

/// @file
/// @brief Vanilla's freeze by an NPC that is to walk to where it stands.
/// @note  With no way on, the game's path follower writes no direction and takes the one it finds: whatever the stack held, often one of the game's own
///        code addresses. Where the game was loaded decides what number that is. As a NaN it ends in a loop that adds full turns to it for ever, every
///        other thread waits for that one, and the game stands still without a crash (seen 2026-12-17 outside Whiterun, SkyrimSE.exe at 0x7ff6ff3d0000,
///        two launches of two). As any other number the NPC turns to no purpose.

namespace CB::feature::enginefixes {

    namespace {

        namespace game  = platform::game;
        namespace hooks = platform::hooks;
        using Ahead     = hooks::Override<&game::PathFollower_DirectionAhead>;
        using Heading   = hooks::Override<&game::HeadingOfDirection>;

        constexpr int kTell = 5;   ///< times in the log

        /// @brief No way on is the way the actor faces.
        bool OnAhead(Ahead::Next next, const game::PathFollowContext* context, float* out)
        {
            if (next(context, out)) return true;
            const float yaw = context->angles[2];
            out[0] = std::sin(yaw), out[1] = std::cos(yaw), out[2] = 0.0f;
            static std::atomic<int> said{ 0 };
            if (said.load(std::memory_order_relaxed) < kTell && said.fetch_add(1, std::memory_order_relaxed) < kTell)
                LOG_INFO("engine fixes: someone at ({:.0f}, {:.0f}, {:.0f}) is to walk to where they stand - they stay as they face", context->at[0], context->at[1], context->at[2]);
            return false;
        }

        /// @brief Whoever asks with a NaN gets an answer. @note 0 is not right either, but the game goes on and the log says so.
        float OnHeading(Heading::Next next, const float* direction)
        {
            if (std::isfinite(direction[0]) && std::isfinite(direction[1])) return next(direction);
            static std::atomic<int> said{ 0 };
            if (said.fetch_add(1, std::memory_order_relaxed) < kTell) LOG_WARN("engine fixes: the heading of ({}, {}) was asked for - 0 it is, vanilla would hang", direction[0], direction[1]);
            return 0.0f;
        }

        [[maybe_unused]] const bool s_ahead   = Ahead::Subscribe(&OnAhead, hooks::Priority::Normal, "PathDirection");
        [[maybe_unused]] const bool s_heading = Heading::Subscribe(&OnHeading, hooks::Priority::Normal, "PathDirection");

    }  // namespace

}  // namespace CB::feature::enginefixes
