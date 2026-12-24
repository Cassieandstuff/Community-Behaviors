#pragma once

#include <PCH.h>

#include <vector>

/// @file
/// @brief The door drawing (door_handles): each tracked hinged door's handles, hinge axis and angle, drawn on CB's own
///        overlay.
/// @note  Its own overlay and its own switch, apart from the character debug HUD, so it becomes one entry of the common
///        debug list as it stands.

namespace CB::feature::doors {

    /// @brief One door as the overlay draws it. World space, game units.
    struct DoorDrawing {
        std::vector<RE::NiPoint3> handles;          ///< each CBHandle node
        RE::NiPoint3              pivot;            ///< a point on the hinge axis
        RE::NiPoint3              axis;             ///< unit
        float                     reach    = 0.0f;  ///< how far the axis is drawn each way from the pivot
        float                     angle    = 0.0f;  ///< radians from closed
        float                     maxAngle = 0.0f;  ///< radians: the hinge's limit
    };

    /// @return whether the drawing is switched on. Read once, the first time it is asked; any thread.
    bool DrawingOn();

    /// @brief Replaces what the overlay draws.
    /// @pre   The game thread, every frame while doors are tracked: a drawing not replaced for a quarter second is dropped.
    void PublishDoors(std::vector<DoorDrawing> doors);

}  // namespace CB::feature::doors
