#pragma once

/// @file
/// @brief The item the player has selected and where a hand would take it (item reach plan, stage 1): shown on the debug
///        HUD, nothing follows it yet.
/// @note  The selection is the game's own crosshair target, so it is Better Third Person Selection's pick when that mod
///        runs and the game's when it does not. SKSE's CrosshairRefEvent is not used: with no target it names what
///        could be carried off at a distance (grabPickRef), and cannot say which of the two it named.

namespace CB::feature::controller::itemreach {

    /// @brief [Character] bItemReach (char_item_reach) at launch, then SetOn.
    bool On();
    /// @brief Switch it from the next frame and write [Character] bItemReach.
    void SetOn(bool on);

}  // namespace CB::feature::controller::itemreach
