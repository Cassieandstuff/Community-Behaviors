#pragma once

/// @file
/// @brief The camera tracks: numbers the player's clips author for CB's camera (bCamera), read from the skeleton's float
///        slots Camera:Boom, Camera:Fov, Camera:ShoulderX and Camera:ShoulderZ (platform/anim/FloatSlots.h).
/// @note  Every value is an offset on the player's own camera, 0 = no change, because Havok eases a slot to 0 when its
///        last writer fades out: the camera then returns to the player's settings by itself.

namespace CB::feature::camera::tracks {

    /// @brief player.ini [Camera], edited live from the menu. A switch turned off reads its tracks as unwritten.
    struct Settings {
        bool  boom     = true;   ///< bAuthoredBoom
        bool  fov      = true;   ///< bAuthoredFov
        bool  shoulder = true;   ///< bAuthoredShoulder
        float settle   = 0.15f;  ///< fAuthoredSettle: seconds a jump in an authored value eases over
    };

    /// @brief The settings now. Thread-safe; read once (player.ini, then the build's settings.ini).
    Settings Current();

    /// @brief Use `s` from the next frame on, without saving it.
    void Set(const Settings& s);

    /// @brief Writes the settings to player.ini [Camera]; false when the file could not be written.
    bool Save();

    /// @brief This frame's authored offsets, jumps smoothed.
    struct Values {
        float boom      = 0.0f;  ///< a fraction of the boom's length (-0.3 = 30% closer)
        float fov       = 0.0f;  ///< degrees
        float shoulderX = 0.0f;  ///< game units to the right
        float shoulderZ = 0.0f;  ///< game units up
    };

    /// @param restart the camera starts over this frame (third person entered): the authored values show at once.
    /// @pre   Called by the camera's update only, under its lock.
    Values Step(float dt, bool restart);

}  // namespace CB::feature::camera::tracks
