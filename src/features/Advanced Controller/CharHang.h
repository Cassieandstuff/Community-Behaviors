#pragma once

#include "CharGround.h"
#include "CharMovementModel.h"
#include "CharRail.h"

#include <hky/locomotion/Hands.h>
#include <hky/locomotion/Hang.h>
#include <hky/locomotion/HangPose.h>

#include <array>

/// @file
/// @brief The player's hands as a way to go on (traversal plan 2w): Jump at a lip her feet do not get onto is a leap to hang from it; there she
///        holds, goes along it by her hands (locomotion::Shimmy), climbs up, leaps on or lets go.
/// @note  The lips and the arcs are the node graph's (CharNodes.h, locomotion::FindLeap). Where her body is, how she is posed and where her
///        hands are all come from one clip on one lip (locomotion::Hang), so they cannot part.
/// @note  The engine sees her in the air: InAir with no gravity, the ground states' step carrying her. Why not a state of its own: CharRail.h's.
/// @note  Three threads meet here, each call under one lock: the ground states' step (physics), the player's frame (her facing), and the
///        graph's writes and hands (the same frame). Game units.

namespace CB::feature::controller::hang {

    /// @brief The leap Jump does from `hull` toward `heading`, when it is to a hold, and its score against a place's (locomotion::LeapScore).
    /// @note  The lip is looked at with a few rays here: the field's columns are 8 wide, and it is the world as it was read.
    /// @note  The same list wherever she stands (the user's, 2026-12-16): tops for her feet, holds, ways up and walls to run up, less what she can walk to.
    /// @param close the next thing there is, whatever flows (rail::Flow): a hop past something in the way
    bool Offer(const Hull& hull, float heading, float speed, rail::Leap& out, float& score, bool close = false);

    /// @brief `leap` worked out again from where she is now, as rail::Reaim does any other: she goes on moving while she winds up.
    /// @return false when it is off: up a wall, she has not the speed for it any more
    bool Reaim(const Hull& hull, float speed, rail::Leap& leap);
    /// @brief She has left the ground for something she only goes on to on the way to a hold (rail::Leap::next).
    void GoingOn(const rail::Leap& leap);
    /// @brief Whether she is on it now and goes on, once for each; `heading` is to that hold.
    /// @note  It is the same press: what Jump began, the stick held on carries through.
    bool GoesOn(const Hull& hull, bool pushing, float stick, float& heading);

    /// @brief She has left the ground for `leap`'s hold.
    void Approach(const rail::Leap& leap);
    /// @brief One step of that flight, `left` seconds from its end, falling at `velocity`.
    /// @return whether she has it: the hang begins, and Step runs from this step on
    bool Reached(const Hull& hull, const hky::physics::Vec3& velocity, float left, float dt);
    /// @brief Falling, past a hold of our own tiles' (step 4c) higher than where she left the ground (`from`, units): her hands have it, and the
    ///        hang begins. Whatever she was doing in the air.
    /// @param leftEdge she walked or jumped off ground at `from` (not launched: a let-go, a throw), so the careful catch of the edge she left may run.
    bool Grab(const Hull& hull, const hky::physics::Vec3& velocity, float from, float dt, bool leftEdge = true);
    /// @brief Careful down from a top (the user's, 2026-12-20; traversal-hfw.md P1.6): she has just walked off an edge with the careful
    ///        trigger held where the arc off it lands far under it (HangsOver). Sends the graph a Down step: its warp carries her from the top
    ///        to hang from that edge (DownStep). @return whether she goes down by it; else she falls, and Grab may catch the edge
    bool Down(const Hull& hull, const hky::physics::Vec3& velocity);
    /// @brief What her going down to the hang does this step.
    enum class Downs : std::uint8_t { None, Going, Hangs, Falls };
    /// @brief One step of it: `follows`, the graph's warp carries her this step. Hangs once the warp has landed her (the hang begins, Step
    ///        runs from the next step on); Falls when the graph never carried her.
    Downs DownStep(const Hull& hull, bool follows);
    /// @brief How many times Jump has been pressed, every device as mapped, the air included (where the game asks for none).
    std::uint32_t JumpPresses();
    /// @brief How many times Sneak has been pressed, as JumpPresses counts Jump.
    std::uint32_t SneakPresses();
    /// @brief One step of hanging. `velocity` (units/s) carries her; `leap` is set with HangMove::Leap.
    hky::locomotion::HangMove Step(const Hull& hull, float dt, hky::physics::Vec3& velocity, rail::Leap& leap);
    /// @param letGo she let go of it (Sneak): Grab leaves that hold alone for kLetGoFor, so the next falling step doesn't catch it again.
    void Leave(const char* why, bool letGo = false);
    /// @brief Her climb up, or reach by hand, through the graph (traversal-hfw.md P1.6): what `move`, the coded hang's, becomes while the
    ///        step sent for it runs. `follows`: the graph's warp carries her this step. While it does she climbs (a reach goes on as the
    ///        coded hang has it); once it has landed her she stands (a reach: she hangs there); a step the graph never took leaves the coded
    ///        one as it was, and is told done when that one ends.
    hky::locomotion::HangMove Graph(hky::locomotion::HangMove move, bool follows);

    /// @brief [Character] bLeapOn (char_leap_on) at launch, then SetLeapOn: with the stick held on where no hand gets any further, she leaps by
    ///        herself. It was Jump that got her there, and what it began goes on while the stick says so.
    bool LeapOn();
    void SetLeapOn(bool on);

    /// @brief What hangs plays `pose` (locomotion::HangPoser), in Advanced Locomotion's TR_HangBlend: the player and everyone else.
    /// @param main where the catch and climb is, a share of it
    void Play(RE::Actor& actor, const hky::locomotion::HangPose& pose, float main);

    /// @brief The catch, hang and climb, once it is read; null before. It stays where it is.
    const hky::locomotion::HangClip* Clip();
    /// @brief `lip` as the world has it now, by a few rays: the field it was found in is as coarse as its columns. @return false: nothing there
    bool LipNow(const Hull& hull, hky::locomotion::LipPoint& lip);
    /// @brief She is on her way to a hold, or on one.
    bool Busy();
    /// @brief She has hold of one: nothing pulls her down, whatever the engine's state for her says.
    bool Holding();
    /// @brief The player's frame, before the model's step: no stick, and on a hold no speed. False when not Busy.
    bool Steer(move::State& state, move::Input& in);
    /// @brief And after it: she turns from `heading` to the wall.
    /// @note  Not before: in the air the model turns her back along the speed she ran up with, and between the two she shook.
    void Face(move::State& state, float heading, float dt);
    /// @brief How far she is drawn lying forward, about her feet (radians): along a wall that leans back from her.
    float Lean();
    /// @brief Where her hands are, 0 the left; false when they are the hand solver's own.
    bool Hands(std::array<hky::locomotion::HandAnswer, 2>& out);

}  // namespace CB::feature::controller::hang
