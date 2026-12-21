#pragma once

/// @file
/// @brief What the player means by the stick, for the moves that go without Jump (the user's, 2026-12-21): a vault, a stride on to a low top, a roll
///        through an opening, a step through the air off a beam. Each goes at any gait once the stick has been held at it, within kCone of straight
///        at it, for kHold, while she moves at it. The sprint state is not asked.
/// @note  Why the stick's history and not its reading now: a stick swept past a fence on the way round it pointed at it for a frame, and a
///        moment's look is no meaning. What a move goes at is often known only as it is decided (the fence's face, the top's place), so the
///        samples are kept and asked about it then.
/// @note  Fed once a ground step of the player's (Note), asked on the same step. Game units; headings are radians, clockwise from +y.

namespace CB::feature::controller::intent {

    /// @brief The stick is held within this of straight at what she goes at (radians): about 30 deg.
    inline constexpr float kCone = 0.5236f;
    /// @brief For this long (seconds), with no break.
    inline constexpr float kHold = 0.25f;
    /// @brief Moving at it: her run within this of it (radians, 45 deg) ...
    inline constexpr float kMoving = 0.7854f;
    /// @brief ... once she goes faster than this (units/s); slower she is standing, and the stick alone says it.
    inline constexpr float kSlowest = 30.0f;

    /// @brief One ground step's reading: the stick as the player holds it (`pushing`, its world heading) and her velocity along the ground.
    void Note(bool pushing, float stick, float vx, float vy);
    /// @brief Seconds the stick has been held at `heading` (kCone) while she moved at it, back from the latest reading; 0 when the latest is not.
    float HeldAt(float heading);
    /// @brief Whether that is kHold or more.
    inline bool Meant(float heading) { return HeldAt(heading) >= kHold; }
    /// @brief Whether the stick is held within kCone of `heading` now: for a move that waits on the hold, not to start one for nothing.
    bool Toward(float heading);

}  // namespace CB::feature::controller::intent
