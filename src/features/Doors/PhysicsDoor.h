#pragma once

#include <PCH.h>

#include <cstddef>
#include <string>
#include <string_view>

/// @file
/// @brief A hinged door (PhysicsDoor.cpp) opened in a Sequencer scene: the opener's clip, not the motor alone, swings it.

namespace CB::feature::doors {

    /// @brief The annotation on the opener's clip where its hand takes the handle: the door unlatches and follows the clip.
    inline constexpr std::string_view kDoorGrip = "DoorGrip";
    /// @brief The annotation where the hand lets go: the motor finishes the opening on the mesh's own curve.
    inline constexpr std::string_view kDoorRelease = "DoorRelease";

    /// @brief `door` opens in the Sequencer scene `opener` plays with it. It stays latched until the scene's clip reaches
    ///        kDoorGrip, then its motor follows the clip from there to kDoorRelease along the mesh's opening curve, then
    ///        finishes the opening. A clip with no kDoorGrip opens it at once. Each frame of the scene, grip `grip`'s place
    ///        in the world is written into the opener's graph variable `handleVariable` (a vector, w 0), since the handle
    ///        moves with the panel and a packet sets a variable once. A scene that ends early leaves the opening to the
    ///        motor alone.
    /// @return false, nothing changed, when the physics door test is off or `door`'s panel is not loaded as a hinged one.
    /// @pre    The game thread; `door` in a scene (sequencer::StartScene) with `opener`.
    bool TakeForScene(RE::TESObjectREFR* door, RE::Actor* opener, std::size_t grip, std::string handleVariable);

}  // namespace CB::feature::doors
