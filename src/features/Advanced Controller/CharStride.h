#pragma once

#include "CharGround.h"
#include "CharRail.h"

/// @file
/// @brief Running over things (the user's, 2026-12-15; traversal plan 2zt): the player goes on to a low top in her way, and from top to top and
///        off again with the speed she has, at any gait once the stick has been held at it (CharIntent.h; the user's, 2026-12-21, in place of
///        the sprint state). A top is a footstep there, and does not take hold of her as a rail.
/// @note  A top no higher than her step (the controller's step height) is walked up by her body, never strided on to.
/// @note  Which ones, and how she leaves the ground for them, is locomotion::FindStride, read off the nodes' field. All of it on the ground states' step.
/// @note  It is the one list of what goes with no press: tops, and from a top a railing or a post; openings (CharThrough.h) and fences (the
///        solved launch) are weighed with them, and left to who does those.

namespace CB::feature::controller::stride {

    /// @brief [Character] bRunOver (char_run_over) at launch, then SetOn. Needs parkour.
    bool On();
    void SetOn(bool on);

    /// @brief Each step, before anything else is asked: how she goes (units/s), where the stick points, and what her body steps up (units).
    void Going(const Hull& hull, float vx, float vy, bool pushing, float stick, float stepUp);

    /// @brief Whether what is under her is a footstep on her way and no place to stay: she has the speed, means to go on, and can.
    /// @warning Not under any lock of the controller's: it asks the rail, the nodes and the travellers.
    bool Passes();

    enum class Does : std::uint8_t { Nothing, Nears, Leaves, Other };
    /// @brief What she goes on to. Nears: she runs on toward where she leaves for it, `seconds` from here; Leaves: now, by `leap`; Other: an opening or a
    ///        fence comes first.
    Does Next(rail::Leap& leap, float& seconds);

}  // namespace CB::feature::controller::stride
