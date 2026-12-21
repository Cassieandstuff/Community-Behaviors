#pragma once

#include "CharGround.h"
#include "CharMovementModel.h"

#include <hky/runtime/Physics.h>

/// @file
/// @brief Through a market stall, a window, whatever she is too tall for (the user's, 2026-12-15; traversal plan 2zs): running straight at such an
///        opening, the stick held at it a moment (CharIntent.h; the user's, 2026-12-21, at any gait in place of the sprint state), the player goes
///        over its edge, rolls through and drops off the far side.
/// @note  The openings are the field's (locomotion::FindOpening), her way is the clip's root stretched over this one (locomotion::Through). For as long
///        as it lasts her collision is as small as the roll, asked for by the graph's own modifier (CS_*, CharShape.h).
/// @note  Physics' step (Offer, Step) and her frame (the graph, Steer, Face) meet under one lock. Game units.

namespace CB::feature::controller::through {

    /// @brief [Character] bThrough (char_through) at launch, then SetOn. Needs parkour.
    bool On();
    void SetOn(bool on);

    /// @brief She runs at an opening along `heading`, the stick held straight in at it (intent::Meant), and has come to where the roll sets out
    ///        from: it begins. @return whether it did
    bool Offer(const Hull& hull, float heading, float speed);
    enum class Does : std::uint8_t { Goes, Out, Blocked };
    /// @brief One step of it. `velocity` (units/s) carries her, with nothing pulling; Out: it is what she leaves the far edge with.
    Does Step(const Hull& hull, float dt, hky::physics::Vec3& velocity);
    /// @brief Offer began one, and Step has not ended it.
    bool Busy();
    void Leave(const char* why);

    /// @brief The player's frame, before the model's step, and after it. Nothing when not Busy.
    void Steer(move::State& state, move::Input& in);
    void Face(move::State& state, float heading, float dt);

}  // namespace CB::feature::controller::through
