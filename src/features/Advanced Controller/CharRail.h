#pragma once

#include "CharGround.h"
#include "CharMovementModel.h"

#include <hky/locomotion/Places.h>
#include <hky/locomotion/Rail.h>

/// @file
/// @brief The player on a rail: a narrow top (a fence, a beam, a post, a bridge's parapet), traversal plans 2c and 2j. On a thin
///        one she moves along its middle and nowhere else; on one with room across it she walks as on any ground, and is held
///        only at a side that drops away.
/// @note  Going on is one question, asked as she walks: the next foothold the way the stick points, within one step of her pace
///        (locomotion::PlaceAnswer::step). On a beam it is a little further on; past its end, over a gap, from post to post, it is
///        through the air, and she goes by herself (TakeStep). Out of reach she stops short, and Jump reaches for it.
/// @note  It lives inside CB's Grounded mode, and the engine sees her standing on the ground, which she is. Why not a character
///        state of its own (HK_CHARACTER_USER_STATE_2, as first planned): nothing in the engine knows that state, so two of
///        its readers crash (a step, a save loaded without CB) and a dozen more had to be told what it meant, for a move
///        that differs from standing only in where the feet may go.
/// @note  Three threads of work meet here, each call under one lock: the ground states' step (physics), the place query after
///        it, and the player's frame (the stick). Game units unless said.

namespace CB::feature::controller::rail {

    /// @brief [Character] bParkour (char_parkour) at launch, then SetOn. Needs the ground states.
    bool On();
    void SetOn(bool on);

    /// @brief Whether the player is on a rail now.
    bool Riding();
    /// @brief Whether the rail where she is has room across it: there she walks by the ground's rules, and is asked about by them.
    bool Roomy();
    /// @brief The rail she is on; false when on none.
    bool Current(hky::locomotion::Rail& out);

    /// @brief What the query read underfoot this step, for Enter.
    void NoteFooting(const hky::locomotion::Footing& under);
    /// @brief Puts her on the rail under her feet, when there is one and it is not just been left. `landed` reads the top afresh
    ///        at once; else it goes by the last NoteFooting.
    /// @pre The ground states hold her Grounded.
    bool Enter(const Hull& hull, float facing, bool landed);
    void Leave(const char* why, float seconds = 0.15f);
    /// @brief The floor under her on a rail, when the rays found none: the rail, which was traced as a top to stand on. Writes it to
    ///        `fv` as a ray's hit and returns true; false off a rail, over a gap or beside it, or where a foot set down finds nothing.
    /// @note  Why (2026-12-12): on a top a few units wide, over a crack or between the sticks of a wattle fence all nine rays can miss
    ///        for a step, and one step with no floor is a fall. Four of five falls in that run were this.
    bool Stand(const Hull& hull, FloorVerdict& fv);

    /// @brief Follows the rail on, a few points a step.
    void Grow(const Hull& hull);

    /// @brief The ground step's last word on a rail: (vx, vy), her velocity (Havok units/s along the ground), keeps only its part
    ///        along the rail, held to what still stops at its end, and (hx, hy, hz) takes her along it, up and down as `ground`
    ///        does. False off a rail, or when this step walks off its end.
    /// @note  The rail says where she may go, never how steep it is: that is the floor query's, as anywhere she walks. It once
    ///        guessed its own slope from its points, and slid her down the side of a fence post (2026-12-12).
    bool Move(const Hull& hull, const hky::locomotion::Surface& ground, float dt, bool sprint, float& vx, float& vy, float& hx, float& hy, float& hz);

    /// @brief The player's frame: turns the stick into the way along the rail it means, or with it pushed off the side into a
    ///        turn on the spot, and keeps the model's velocity along the rail.
    void Steer(const RE::NiPoint3& at, bool sprint, move::State& state, move::Input& in, move::Caps& caps);

    /// @brief The stick as the player holds it, before Steer.
    bool Stick(bool& pushing, float& heading);

    /// @brief The launch numbers the query and the leaps share: the ground states set them each step.
    void SetLaunch(const hky::locomotion::LaunchTunables& t);
    hky::locomotion::LaunchTunables Launch();
    /// @brief The place query's answer, for the next Jump.
    void Answer(const hky::locomotion::PlaceAnswer& a);

    /// @brief A jump to somewhere.
    struct Leap {
        const char* what = "";
        bool  aimed = false;             ///< at a place: the flight is steered to be there when it comes down
        float x = 0.0f, y = 0.0f, z = 0.0f;   ///< ... this one
        float vz = 0.0f, airTime = 0.0f;
        float vx = 0.0f, vy = 0.0f;      ///< units/s along the ground
        /// @brief Up onto something thin: with Jump still held at the top of it she goes on over, this way (unit), at `overSpeed`.
        bool  over = false;
        float overX = 0.0f, overY = 0.0f, overSpeed = 0.0f;
    };
    /// @brief What Jump does now, when it is anything but the plain jump: onto the fence in front; off a rail to the place the
    ///        query picked (or to none); or, going along one at (vx, vy) units/s, up and down again further along it.
    bool TakeJump(const Hull& hull, float vx, float vy, Leap& out);
    /// @brief Her next step, when it is through the air: goes when she is at where it leaves from. On to the next foothold at any pace,
    ///        or at a sprint off to nowhere; from a rail, or from ground that ends in a drop.
    bool TakeStep(const Hull& hull, float speed, Leap& out);
    /// @brief When that step comes, at her pace now, and how fast it goes up (units/s); false for none within a second.
    bool StepSoon(const Hull& hull, float speed, float& seconds, float& vz);

    /// @brief She is in the air toward `leap`'s place: what is there is traced now and asked about from there, so the step after it is
    ///        known before she comes down.
    void Flew(const Hull& hull, const Leap& leap, float facing, bool sprint);
    /// @brief Where she is going through the air, for the query.
    struct Flight {
        hky::locomotion::Rail rail;
        hky::physics::Vec3    to;
        float                 pace = 0.0f;
        bool                  sprint = false;
    };
    bool Flying(Flight& out);
    /// @brief The speed the stick asks for (units/s): her reach.
    void SetPace(float pace);

    /// @brief How her level is tilted by where the player looks (PlaceQuery::tilt): 0 about the camera's resting pitch, up as it looks
    ///        up past that, down as it looks down.
    float LookTilt();

}  // namespace CB::feature::controller::rail
