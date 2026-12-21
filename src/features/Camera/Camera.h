#pragma once

/// @file
/// @brief CB's third-person camera (bCamera): what other features read from it.

namespace CB::feature::camera {

    /// @brief The camera's world yaw, in Skyrim's convention (angle.z: radians clockwise from +y), while CB drives the
    ///        third-person camera.
    /// @return false while it does not: bCamera off, True Directional Movement or SmoothCam loaded, VR, another camera
    ///         state current, or no camera frame within the last quarter second. Thread-safe.
    bool ControlYaw(float& yaw);

    /// @brief The camera's pitch, positive looking down (radians), under ControlYaw's conditions. Thread-safe.
    bool ControlPitch(float& pitch);

    /// @brief While the player blocks (settings.ini [Camera] bBlockRecenter, default on): the world yaw the body faces.
    ///        It starts at the body's heading when the block begins and the look stick turns it; the camera eases in
    ///        behind it.
    /// @return false when the player is not blocking, the target lock is framing a fight (it wins), the player rides,
    ///         or ControlYaw would return false. Thread-safe.
    bool BlockFacing(float& yaw);

}  // namespace CB::feature::camera
