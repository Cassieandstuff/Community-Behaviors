#pragma once

#include <optional>

/// @file
/// @brief Walk and talk for NPCs (nav-ai plan N2): who an NPC talks to while it moves, and the facing that gives its body
///        (hky::locomotion::TalkFacing).
/// @note  Which of the game's dialogue fields hold while one walks is not known yet: every one read is logged on change
///        (the debug list's log `logs.npc-talk`), and the facing is used only under its experiment `npcs.walk-talk` (default off).

namespace CB::feature::controller::talk {

    /// @brief The heading `npc`'s body should turn to this frame while it talks; none when it does not, or faces its way.
    /// @param vx,vy the velocity CB's model gives it this frame (units/s)
    /// @note  Called from the NPC's own frame, one movement job per actor: its own state needs no lock beyond the table's.
    std::optional<float> Facing(RE::Actor& npc, float vx, float vy, float dt);

}  // namespace CB::feature::controller::talk
