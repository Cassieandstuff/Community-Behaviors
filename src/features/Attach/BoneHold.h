#pragma once

#include <hky/locomotion/Attach.h>
#include <hky/runtime/Physics.h>

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <vector>

/// @file
/// @brief The player held on to a bone of somebody else's body (a dragon): the body's bones, watched as they are drawn, and in the physics step
///        the velocity that keeps her on the one she holds (hky::locomotion::MovingParts and AttachPin).
/// @note  It moves nothing by itself and raises no event. Who runs her step asks Carried, moves her by `rides` + `closes`, turns her to `facing`,
///        and when it is lost lets her go with `leaves`.
/// @note  Hers only, and one body at a time. Every call is under one lock, so any thread may make it but Follow and Unfollow: they let go of a body's 3D, which may be the last hold on it.
/// @note  Game units, world space.

namespace CB::feature::attach {

    /// @brief Watches `body`'s bones (byte-exact names) from now on, in place of any watched before. Main thread.
    /// @return false: no 3D, or one of the bones isn't there (told in the log); nothing is watched then
    /// @note  As she comes near, not at the catch: a bone's velocity is known from its second frame on.
    bool Follow(RE::Actor& body, std::span<const std::string> bones);
    /// @brief Watches nothing any more. Main thread. Held on to it still, she loses it at the next step.
    void Unfollow();
    /// @brief The body watched, 0 for none.
    std::uint32_t Followed();

    /// @brief The bones as they were last drawn, in Follow's order, and `dt` seconds before: what traversal's search for a hold reads (SkinAsk).
    struct Bones {
        std::vector<hky::physics::Transform> now, before;
        float                                dt = 0.0f;   ///< 0: seen once so far, and `before` is `now`
    };
    /// @return false: none watched, or not there any more
    bool Pose(Bones& out);

    /// @brief She holds on to `bone` (Follow's order) from the next step on.
    /// @param offset where her feet are for the hold: right of her facing, ahead, up (hanging: about minus her reach)
    /// @note  Going from one hold to the next on the same body is Hold again: what is between is closed over `blendIn`.
    void Hold(int bone, const hky::locomotion::HoldOn& hold, const hky::physics::Vec3& offset, const hky::locomotion::AttachPin::Tunables& t = {});
    /// @brief She lets go by herself. @return what she goes on with, from the last step
    hky::physics::Vec3 LetGo();
    bool               Holds();

    /// @brief One physics step of hers, before the controller's.
    /// @param feet, facing hers now
    /// @param stopped the last step could not take her along. Only true once she no longer meets the body she's on.
    /// @return none: she holds on to nothing. Lost, it is told once, and she holds on to nothing from then on.
    std::optional<hky::locomotion::AttachPin::Out> Carried(const hky::physics::Vec3& feet, float facing, float dt, bool stopped = false);
    /// @brief Where the hold is for her body drawn at `feet`, for her hands.
    /// @note  From her, and not the bone's own place: that is drawn at another moment of the frame than she is, and her hand would trail or run ahead.
    std::optional<hky::physics::Vec3> HoldFrom(const hky::physics::Vec3& feet);

}  // namespace CB::feature::attach
