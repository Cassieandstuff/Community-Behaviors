#pragma once

#include <optional>

/// @file
/// @brief Walk and talk for NPCs: in a quest's scene, an actor who speaks while its package walks it turns its body toward
///        whom the scene has it look at, and walks on sideways (hky::locomotion::TalkFacing).
/// @note  Whom, and from when to when, is the scene's author's: a scene's dialogue action sets the speaker's script
///        head-track target as its line starts (its "headtrack player" flag, or the actor it names), and the target stays
///        between lines until an action names nobody (BGSSceneActionDialogue's start, 1.6.1170 0x1403a4480).
/// @note  Greetings in passing and followers' comments are left alone: they aren't scenes.

namespace CB::feature::controller::talk {

    /// @brief A talker's turn this frame.
    struct Turn {
        float facing = 0.0f;   ///< the heading its body has this frame, already eased
        float goal   = 0.0f;   ///< the heading it is turning to: a prediction holds that, or the search picks clips that turn it back
    };

    /// @brief How `npc`'s body turns this frame, talking on its way; none when it doesn't, and its facing is its own.
    /// @param heading where the body faces now
    /// @param vx,vy the velocity CB's model gives it (units/s)
    /// @note  Called from the NPC's own frame while it moves, one movement job per actor: its own state needs no lock beyond
    ///        the table's. It goes on for a moment after the talk, while the body turns back to its way.
    std::optional<Turn> Turning(RE::Actor& npc, float heading, float vx, float vy, float dt);

    /// @brief Turning's facing alone, for a caller that only turns the body.
    std::optional<float> Facing(RE::Actor& npc, float vx, float vy, float dt);

}  // namespace CB::feature::controller::talk
