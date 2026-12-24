#pragma once

#include "CharFacing.h"

#include <hky/locomotion/Movement.h>

/// @file
/// @brief The player's movement model: the engine's pure step (locomotion/Movement.h), shared by the frame (CharFacing:
///        real dt, live input) and the predictor (its substeps, input frozen), so the movement predicted is the
///        movement played; this half holds what is the game's (the per-actor snapshot table, the flag).

namespace CB::feature::controller::move {

    using hky::locomotion::Mode;
    using hky::locomotion::Profile;
    using hky::locomotion::kPlayer;
    using hky::locomotion::Caps;
    using hky::locomotion::Input;
    using hky::locomotion::State;
    using hky::locomotion::MaxSpeed;
    using hky::locomotion::Step;
    using hky::locomotion::SprintDirectionAllowed;

    /// @brief The latest frame's model: the state after its step, and what it stepped with.
    struct Snapshot {
        State   state;
        Input   input;
        Caps    caps;
        Profile profile;
        float   px = 0.0f, py = 0.0f;   ///< the actor's position that frame
    };
    /// @brief The player's reference FormID (fixed in every game).
    constexpr RE::FormID kPlayerId = 0x14;

    /// @brief `actor`'s latest snapshot; false while no frame driver holds it (the model off, bMovementModel, or CB's
    ///        camera not driving third person) or no frame of it ran within the last half second.
    /// @note  Thread-safe: each actor's frame writes its own; the predictor (physics), the sprint rules and the HUD read it.
    bool Current(RE::FormID actor, Snapshot& out);
    /// @brief The player's Current.
    bool Current(Snapshot& out);
    /// @brief An AI wants `actor` to face `yaw`, further off than its own turning shows: State::desiredYaw while it stands, until it
    ///        faces there, sets off or asks for something else. Any thread.
    /// @note  Why: a frame of the AI's holds this frame's turn alone, so nothing that asks how far a turn has to go (turn in place) saw one.
    void WantFacing(RE::FormID actor, float yaw);
    /// @brief The frame's half of Current, for `actor`.
    void Publish(RE::FormID actor, const Snapshot& snap);

    /// @brief Whether the movement model runs: always, unless the compatibility list switched it off (a mod that turns the
    ///        body, TDM). Its toggle is gone (round 2); CharFacing and CharSprint drop their flag reads in controller's change.
    bool On();

}  // namespace CB::feature::controller::move
