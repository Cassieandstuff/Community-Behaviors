#pragma once

#include <BSHavok/bhkCharacterController.h>

/// @file
/// @brief The fall-start policy of CB's ground states: where a managed controller's fall is measured from.
/// @note  Engine facts (AE 1.6.1170): landing damage is `((drop - fJumpFallHeightMin) * Mult) ^ Exponent`, the drop being
///        m_fallStartHeight (ctrl+0x240, game units) minus the controller's z; time in the air does not count. It is
///        applied by bhkCharacterMoveFinishEvent's handler (0x14069f600) when kHitFlags (ctrl flag 0x80) is set, which
///        CB's EnterGrounded does. So the fall start is the whole policy.
/// @note  The rules, while CB runs the controller:
///        - leaving the ground (walking off, a requested InAir) re-bases at the current height with no forgiveness;
///        - a jump launch re-bases at the launch height with the launch's forgiveness (0 for every launch but the
///          charge jump's, which forgives its own rise);
///        - Rebase below re-bases in the air at the current height: the fall so far is forgiven;
///        - in the air the apex follows the height while it rises, as vanilla InAir does (0x140f01f40); the drop is
///          counted from `apex - forgiveness`, and the forgiveness holds until the next re-base;
///        - a value CB did not write (a load, a teleport, the ragdoll's start or get-up, a vanilla state while CB stood
///          aside) is adopted as the apex with no forgiveness;
///        - on the ground CB does not write it.
///        With no forgiveness anywhere this is vanilla's rule exactly.

namespace CB::feature::controller::fall {

    /// @brief A forgiveness no drop exceeds: the landing does no fall damage.
    inline constexpr float kForgiveAll = 1.0e7f;

    /// @brief Asks CB to re-base `ctrl`'s fall at its height on its next CB step, the drop then counted from
    ///        `forgive` game units below it (clamped to [0, kForgiveAll]): for a double jump, a dash, or anything that
    ///        should forgive the fall so far.
    /// @return false when CB does not manage `ctrl` (nothing is queued).
    /// @note   Any thread. Two requests before one step keep the larger forgiveness. A request that reaches a Grounded
    ///         step is dropped: leaving the ground re-bases anyway. A launch's own forgiveness is Launch's argument
    ///         inside the ground states, not this.
    bool Rebase(const ::bhkCharacterController& ctrl, float forgive = 0.0f);

}  // namespace CB::feature::controller::fall
