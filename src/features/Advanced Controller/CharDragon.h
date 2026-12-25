#pragma once

#include "CharGround.h"

#include <hky/locomotion/Hands.h>
#include <hky/runtime/Physics.h>

#include <array>

/// @file
/// @brief The player on a dragon (dragon-climb.md, the narrow version for the user's video): falling past one, Jump catches the
///        nearest hold in reach; hung there she goes where its bone goes, flying included; the stick takes her to the next hold;
///        Jump leaps off and Sneak lets go, each with the hold's own speed. Where her body is, how it lies, her hands and what the graph
///        hears are moves' climb (hky/locomotion/HoldClimb.h), from the holds in the same step.
/// @note  The holds are traversal's (hky/locomotion/SkinHolds.h), found once per dragon model from its .nif. Their pose is the
///        dragon's drawn bones, a frame old, led on by each hold's own velocity.
/// @note  Shortcuts (written down as the orchestrator asked; none is in the way of moving-holds.md): only the player, only dragons
///        (ActorTypeDragon), one bone per hold, a fixed grip (she never lets go by herself); her capsule stays upright, only her drawn
///        body lies along the skin.
/// @note  With no dragon within kNear of her, Step returns None at once and nothing behaves differently.
/// @note  Game units throughout.

namespace CB::feature::controller::dragon {

    /// @brief What the step asks of the controller this step.
    enum class Does : std::uint8_t {
        None,    ///< not on a dragon: the usual step runs
        Holds,   ///< on it: move at `velocity`, in the air to the engine, no gravity and no fall counted
        Off,     ///< she left it this step at `velocity`: in the air, falling from here
    };

    struct Out {
        Does               does = Does::None;
        hky::physics::Vec3 velocity;
    };

    /// @brief One step of the player's controller. `velocity` is hers now; `falling` she is in the air of her own (not hanging, not
    ///        on a leap the hang flies), so a Jump may catch a hold.
    /// @note  Sets and clears the controller's kNoCharacterCollisions while she is on, so her capsule and the dragon's don't push.
    Out Step(::bhkCharacterController& c, const Hull& hull, const hky::physics::Vec3& velocity, bool falling, float dt);

    /// @brief Whether she is on a dragon now.
    bool On();
    /// @brief Her controller is no longer stepped as a climber (a ragdoll, a death): she is off the dragon at once, `why` in the log.
    void Lose(::bhkCharacterController& c, const char* why);

    /// @brief A scene's hold on her (dragon-takedown.md, the plummet): `who` claims her for this step, so her Jump, Sneak and stick move nothing.
    ///        It must be renewed every step: a claim not renewed lapses within kClaimLapse, and she is an ordinary climber again. Losing the
    ///        dragon still lets her go.
    void Hold(const char* who);
    /// @brief Throws her clear of the dragon she is on (the crash): the hold's own speed and `push` (units/s, world; zero: away from its
    ///        middle and up). Her steering is off for 0.5 s after, and no fall counts till she lands, catches a hold, or her controller
    ///        is no longer ours (water, a load); the landing costs her a little health, never her last. @return false when she is on none
    bool Throw(const char* who, const hky::physics::Vec3& push = {});
    /// @brief The throw's air: her steering off now.
    bool Thrown();
    /// @brief The throw's fall: while true, a landing counts at most `drop` units of fall (0: none; the landing's cost is Landed's).
    bool ThrownFall(float& drop);
    /// @brief She landed: the throw ends, and its landing costs her a little (only while the throw still goes on).
    void Landed();
    /// @brief She caught a ledge (the hang): the throw ends, with no landing to pay.
    void Caught();

    /// @brief What the camera frames of a climb (Camera.cpp's framing sources): the bone she holds by, to carry its anchor with the dragon, and
    ///        the part of the dragon ahead of her. Read their world placement in the camera's own frame, on the game thread.
    /// @brief Where the camera faces on a dragon (Camera.cpp's climb facing): the spine from a flank, a leg or a wing; the head from its
    ///        back; on along the neck (from the spine through the head) at the head.
    enum class Goal { None = -1, Spine, Head, Forward };
    struct Frame {
        RE::NiPointer<RE::NiAVObject> on, ahead;
        RE::NiPointer<RE::NiAVObject> body, head, spine;   ///< the dragon's 3D root (its frame), its head and its spine (NPC Spine2); may be null
        Goal                          goal  = Goal::None;
        bool                          holds = false;   ///< she is on it, or on her way: else only easing out after she let go
    };
    /// @return false off a dragon (and after the tail once she let go)
    bool Framing(Frame& out);
    /// @brief The collision group of the dragon whose contacts her controller drops now, 0 for none. @note One atomic: the physics step's.
    std::uint32_t DropGroup();
    /// @brief The contact callback dropped `contacts` of hers with that group in one call. Off the dragon, a run of calls with none (or
    ///        the time limit) ends the dropping.
    void Dropped(int contacts);
    /// @brief The player's graph is sent `name`: when it is Whirlwind Sprint's dash and a dragon with its holds is within fPullRange, the pull
    ///        onto it begins and the event is not sent (vanilla's dash would cover the climb's clips). @pre `name` is interned (BSFixedString's).
    bool TakesShout(const char* name);

    /// @brief Her heading while she is on a dragon (the climb's): CharFacing's facing takes it in place of its own.
    bool Heading(float& heading);
    /// @brief How she is drawn, about her feet and in her own space (x right, y ahead, z up): RootOffset's Incline puts it before her root
    ///        bone's rotation. Identity off a dragon; not only while she is on: she comes upright after.
    hky::physics::Quat Tilt();
    /// @brief Her hands on the holds, 0 the left; a weight above 0 replaces the hand's other answers (CharHands, after hang::Hands).
    /// @return false off a dragon
    bool Hands(std::array<hky::locomotion::HandAnswer, 2>& out);

}  // namespace CB::feature::controller::dragon
