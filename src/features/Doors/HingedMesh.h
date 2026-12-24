#pragma once

#include <PCH.h>

#include <hky/locomotion/DoorHinge.h>

#include <memory>
#include <string>
#include <string_view>
#include <vector>

/// @file
/// @brief Door meshes turned into hinged ones as the game loads them (the experiment doors.physics). Once per mesh file, on the shared
///        template every placed copy is cloned from: the hinge is read from the mesh's Open sequence, the panel's body is
///        given mass, the handles are added, and the mesh's own animation is taken off.
/// @note  Files are untouched: a mesh or texture replacer keeps working, and the hinge is the replacer's.
/// @note  A test: one mesh (HingedMesh.cpp, kTestMesh).

namespace CB::feature::doors {

    /// @brief A handle is a plain node of this prefix under the panel: "CBHandle:Front". A mesh may carry its own.
    /// @note  Never "CME" or "MOV": the names Immersive Equipment Displays and XP32 use.
    inline constexpr std::string_view kHandlePrefix = "CBHandle:";

    struct HingedMesh {
        std::string               panel;   ///< the node that turns
        hky::locomotion::DoorHinge hinge;
        /// @brief Its handles in the panel's space, game units: the mesh's own, or the two guessed ones.
        std::vector<hky::locomotion::DoorGrip> grips;
    };

    /// @return the hinge of the mesh at `modelPath` (a form's model, with or without Meshes), null when it was not made one.
    /// @note  Any thread. A mesh is made one before anything can clone it.
    std::shared_ptr<const HingedMesh> FindHingedMesh(const char* modelPath);

}  // namespace CB::feature::doors
