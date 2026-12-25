#pragma once

#include "CharGround.h"
#include "CharMovementModel.h"

#include <hky/locomotion/Holds.h>
#include <hky/locomotion/Places.h>
#include <hky/locomotion/Rail.h>

/// @file
/// @brief The player on a rail: a narrow top (a fence, a beam, a post, a bridge's parapet), traversal plans 2c and 2j. On a thin
///        one she moves along its middle and nowhere else; on one with room across it she walks as on any ground, and is held
///        only at a side that drops away.
/// @note  Going on is one question, asked as she walks: the next foothold the way the stick points, within one step of her pace
///        (locomotion::PlaceAnswer::step). On a beam it is a little further on; past its end, over a gap, from post to post, it is
///        through the air, and she goes by herself once the stick has been held at it a moment (TakeStep). Out of reach she stops short,
///        and Jump reaches for it.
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

    /// @brief Whether parkour keeps her now: on a rail, or hanging. The dodge is refused meanwhile: it would throw her off.
    /// @note  The way down off a rail is the careful trigger (CharCareful.h) held as the stick pushes off its side or end (Grow); off a hold,
    ///        the same with the stick away from the wall (the ground states' hang step). Sprint was it until 2026-12-21. Any thread.
    bool Keeps();

    /// @brief Whether she is on something that does not rest her, with the stick held, and the leap from it is to be taken as if Jump were
    ///        pressed: a post bounds on to the next (the user's, 2026-12-14). Landed on it with the stick held, at once; walked on, once
    ///        it is meant.
    bool Bounds();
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
    /// @param deflection the stick's own length, 0 to 1 (StickAxes): `in` has it as 1 once the intent has read it. Below 0: `in`'s.
    void Steer(const RE::NiPoint3& at, bool sprint, move::State& state, move::Input& in, move::Caps& caps, float deflection = -1.0f);

    /// @brief The stick as the player holds it, before Steer.
    bool Stick(bool& pushing, float& heading);
    /// @brief The stick as held, in the world, with its length (0 to 1): Stick's heading is only its way. @return whether she pushes it
    bool StickAxes(float& x, float& y);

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
        bool  along = false;             ///< up and down again as she goes: its place goes with her
        float fromX = 0.0f, fromY = 0.0f;
        float score = 0.0f;              ///< the place query's for it, 0 for none of its places
        bool  hold = false;              ///< her hands end it: the place is where her feet hang, under `lip` (CharHang.h)
        hky::locomotion::LipPoint lip;
        /// @brief Up the wall to it by her run (locomotion::WallRun): after `toWall` seconds in the air a foot is on it, and the rest of `airTime` is
        ///        up it. She leaves the ground within `goAt` of the place, and runs on to there first.
        bool  wall = false;
        float toWall = 0.0f, goAt = 0.0f;
        bool  here   = false;            ///< ... it ends a flight from where she is, with no run up to it (WallArc::here)
        float left   = 0.0f;             ///< ... and what she still has of her run when her hands are there (units/s): with `up` she goes on over it
        float footX = 0.0f, footY = 0.0f;   ///< where she is when her foot is on it: a slope comes out toward her
        bool  up   = false;              ///< `hold`: no hanging there, straight on up over it
        bool  high = false;              ///< `vz` is how high she has to go, not the least that gets her there
        bool  next = false;              ///< only to get higher: from there she goes on to the hold at `nextTo` by herself
        hky::physics::Vec3 nextTo;
    };
    /// @brief `leap` worked out again from where she is now: she goes on moving while she winds up for it.
    void Reaim(const Hull& hull, float speed, Leap& leap);
    /// @brief She is winding up for a leap: the end ahead is left over, not stopped at.
    void Gathering(bool on);
    /// @brief Whether at (vx, vy) units/s she is about to pass the end of the rail she is on.
    bool AtEnd(const Hull& hull, float vx, float vy, float dt);

    /// @brief How far the stick has got with taking her off an edge, 0 to 1, and how deep it is; false when it asks for no such thing.
    bool SteppingOff(float& share, float& needs, float& drop);
    /// @brief Whether something stands in the way close before her along the rail, the stick held that way: a post by the beam (locomotion::RailStop).
    ///        `heading` is to it.
    /// @note  What is found there is hopped on to without a press, as a low step is walked up (the user's, 2026-12-15). With nothing to hop on to she
    ///        walks on, and her body finds out whether she gets by.
    bool Hops(const Hull& hull, float speed, float& heading);
    /// @brief What Jump does now, when it is anything but the plain jump: onto the fence in front; off a rail to the place the
    ///        query picked (or to none); or, going along one at (vx, vy) units/s, up and down again further along it.
    bool TakeJump(const Hull& hull, float vx, float vy, Leap& out);
    /// @brief Her next step, when it is through the air: goes when she is at where it leaves from, and the stick has been held at it a moment
    ///        (intent::Meant), at any pace; from a rail, or from ground that ends in a drop. Never to nowhere (that is Jump's), and never on to
    ///        what her body walks to: no higher than `stepUp` (the controller's step height, units) with no gap between.
    bool TakeStep(const Hull& hull, float speed, float stepUp, Leap& out);
    /// @brief When that step comes, at her pace now, and how fast it goes up (units/s); false for none within a second.
    bool StepSoon(const Hull& hull, float speed, float stepUp, float& seconds, float& vz);

    /// @brief She is in the air toward `leap`'s place: what is there is traced now and asked about from there, so the step after it is
    ///        known before she comes down.
    void Flew(const Hull& hull, const Leap& leap, float facing);
    /// @brief Where she is going through the air, for the query.
    struct Flight {
        hky::locomotion::Rail rail;
        hky::physics::Vec3    to;
        float                 pace = 0.0f;
    };
    bool Flying(Flight& out);
    /// @brief The speed the stick asks for (units/s): her reach.
    void SetPace(float pace);

    /// @brief How much further than her own push a leap to a place may reach (PlaceTunables::leapReach), 1 to 2: this session's.
    float                          LeapReach();
    void                           SetLeapReach(float reach);
    /// @brief How much her leaps go by flow now (RouteAsk::flow): none while she is careful (CharCareful.h), else as set, this session's.
    float                          Flow();
    float                          FlowSet();
    void                           SetFlow(float flow);
    /// @brief What the place query goes by, her leap's reach in it.
    hky::locomotion::PlaceTunables Rules();

    /// @brief How her level is tilted by where the player looks (PlaceQuery::tilt): 0 about the camera's resting pitch, up as it looks
    ///        up past that, down as it looks down.
    float LookTilt();

}  // namespace CB::feature::controller::rail
