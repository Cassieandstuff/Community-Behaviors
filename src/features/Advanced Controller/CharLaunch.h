#pragma once

#include "CharGround.h"

#include <hky/locomotion/Launch.h>

#include <cstdint>
#include <optional>

/// @file
/// @brief Solved launches (traversal plan stage 2a): the traversal check along the run, read as an obstacle the jump
///        can clear (locomotion::LaunchObstacle), for the ground states' launch trigger (locomotion::DecideLaunch in
///        CharStateWrapper). Nothing here moves the character: a launch is the ordinary jump at a solved speed and time.
/// @note  Game units at locomotion's interface, Havok units in the hull.

namespace CB::feature::controller::launch {

    /// @brief Whether solved launches run: [Character] bSolvedLaunch (char_solved_launch) at launch, then SetOn; for the
    ///        player.
    bool On();

    /// @brief Switch solved launches from the next step, and write [Character] bSolvedLaunch.
    /// @note  A press held for its takeoff when they go off is dropped, its wind-up ended (CharStateWrapper).
    void SetOn(bool on);

    /// @brief The trigger's numbers for `ctrl`: its jump's budget and gravity, the press window (fJumpWindup), and
    ///        settings.ini [Character] fLaunchClearance and fLaunchAutoSpeed (0 = no launch without a
    ///        press; else a vault the stick has been held at goes by itself, at any gait: CharStateWrapper's SolvedLaunch).
    hky::locomotion::LaunchTunables Tunables(const ::bhkCharacterController& ctrl, const Hull& hull, float jumpSpeed, float pressWindow);

    /// @brief What the probe saw ahead.
    struct Ahead {
        std::optional<hky::locomotion::LaunchObstacle> obstacle;   ///< what a launch may clear
        bool          seen    = false;   ///< the traversal check found a ledge
        const char*   refused = "";      ///< why a seen ledge is no obstacle, a literal
        float         height = 0, depth = 0, distance = 0;   ///< the ledge as seen (game units, above the feet)
        float         aboveSlope = 0;    ///< its height over the ground's own rise to it
        std::uint64_t body = 0;          ///< the ledge's body (TraversalResult::obstacleBody)
        float         front[3]{}, back[3]{}, normal[3]{};   ///< the ledges and the face's normal (game units, world)
        bool          hasBack = false;
    };

    /// @brief The traversal check from `hull` along its horizontal velocity (vx, vy; Havok units/s), out to a second at
    ///        that speed, standing on `ground`.
    /// @note  A second's reach, where GASP's sweep sees 259 units (0.5 s at a sprint): the press window and the
    ///        prediction must see the obstacle before the takeoff, which is up to 230 units out at a sprint.
    /// @note  A ledge is an obstacle only by what it stands over the ground's plane extended to it: running up a slope,
    ///        a rock 51 above the feet 181 ahead sat under the slope's own rise (2026-12-11, Riverwood) and launched a
    ///        sprint over plain ground.
    /// @note  Ground steeper than kMaxSlope refuses: the solved arc assumes a level run, and an uphill launch keeps the
    ///        slope's climb in its vertical speed (locomotion::JumpLaunch), so it flies higher than solved.
    Ahead Probe(const Hull& hull, const FloorVerdict& ground, float vx, float vy);

}  // namespace CB::feature::controller::launch
