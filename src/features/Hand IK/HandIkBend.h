#pragma once

/// @file
/// @brief The least bend a holding elbow keeps (HandIkSolve.cpp, SoftReach): the user's, climbers keep a little bend and it reads as effort.
///        Live from the Debug page for the session, read every frame.

namespace CB::feature::handik {

    /// @brief Radians from straight; 12 degrees by default: plainly bent on a ledge or a dragon, the hand at most some 0.3 units short of a
    ///        hold at the arm's full length. 0 is the old straight arm. Any thread.
    inline constexpr float kElbowBend = 0.2094395f;
    float                  ElbowBend();
    void  SetElbowBend(float radians);

}  // namespace CB::feature::handik
