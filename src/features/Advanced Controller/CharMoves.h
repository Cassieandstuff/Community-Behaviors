#pragma once

#include "CharGround.h"
#include "CharMovementModel.h"

#include <hky/locomotion/Hands.h>
#include <hky/locomotion/Sequence.h>
#include <hky/runtime/Physics.h>

#include <array>

/// @file
/// @brief The player's parkour in the game: HKY's ParkourRun, asked every step of her controller, over the built cells' holds (CharParkourCells.h)
///        and the game's own collision. Which clip shows each move is her graph's pose search's to pick, from the events and variables told here.
/// @note  Shaped as CharDragon.h is: the climb on a dragon (HoldClimb) and this are one system, a hold that moves and holds that don't.
/// @note  Until the old parkour goes (old-parkour-goes.md), New says which of the two she has. NPCs still travel by the old one.
/// @note  Where her cell isn't built there are no holds, only what stands ahead to go over or onto, and the log says so.
/// @note  Game units throughout.

namespace CB::feature::controller::moves {

    /// @brief The debug choice `parkour.new-moves`: her moves are these, and nothing of the old parkour is asked for her.
    bool New();

    /// @brief What the step asks of the controller.
    enum class Does : std::uint8_t {
        None,   ///< the usual step runs: walking, falling, the plain jump
        Has,    ///< she moves at `velocity`: in the air to the engine, no gravity and no fall counted, and a jump waiting is dropped
        Off,    ///< the move is over: she goes on at `velocity`, on her feet if `stands` and there is a floor, else falling from here
    };

    struct Out {
        Does               does = Does::None;
        hky::physics::Vec3 velocity;
        bool               stands = false;
    };

    /// @brief One step of the player's controller, on the ground and in the air. `velocity` is hers now.
    /// @pre   Asked before anything else reads a press of Jump: one it takes is answered with Has, one it doesn't is her plain jump.
    Out Step(::bhkCharacterController& c, const Hull& hull, const hky::physics::Vec3& velocity, bool grounded, float dt);

    /// @brief Whether she is on a move or a hold; with the old parkour chosen on a beam, until Step has let her graph out of it.
    bool On();
    /// @brief Her controller goes to something else (water, a mount, a ragdoll, a load): whatever she was doing is over. Any thread.
    void Lose(const char* why);

    /// @brief Her heading while she is on a move or a hold.
    bool Heading(float& heading);
    /// @brief Where her hands go, 0 the left; a weight above 0 replaces the hand's other answers. @return false with neither hand on anything
    bool Hands(std::array<hky::locomotion::HandAnswer, 2>& out);

    /// @name On a beam: a narrow top she walks on (moves' beams.md)
    /// @note  Which beam she is on is Step's to say, once a step (ParkourRun::OnBeam); these answer from what it said last.
    /// @note  She goes on in the ground states, and these take the old rail's three places in them. Asked for the player and with New alone; off a
    ///        beam each returns false and touches nothing.
    /// @{
    /// @brief Whether she stands on one now.
    bool OnBeam();
    /// @brief The player's frame: the stick turned into the way along the beam it means, or pushed off its side into a turn on the spot.
    /// @pre   Not asked while an item leads her: the stick isn't hers then.
    bool BeamSteer(const RE::NiPoint3& at, bool sprint, move::State& state, move::Input& in, move::Caps& caps);
    /// @brief The ground step's last word: (vx, vy), her velocity (Havok units/s along the ground), kept along the beam and held to what still
    ///        stops at its end, and (hx, hy, hz) that laid on the ground.
    bool BeamMove(const Hull& hull, const hky::locomotion::Surface& ground, float dt, bool sprint, float& vx, float& vy, float& hx, float& hy, float& hz);
    /// @brief The floor under her where the rays slipped past the beam, into `fv` as a ray's hit.
    /// @note  Ask in the air too: on a top a few units wide the rays miss it as she comes down, from a hop or a jump, and she falls past.
    bool BeamStand(const Hull& hull, FloorVerdict& fv);
    /// @}

    /// @brief A run's words (ParkourRunOut::graph, leapt) to `actor`'s graph, the player's or an NPC's: every variable, then the events. On the
    ///        game thread, in the order they were told. Any thread.
    void TellGraph(RE::Actor& actor, const hky::locomotion::SeqOut& words, bool leapt);

}  // namespace CB::feature::controller::moves
