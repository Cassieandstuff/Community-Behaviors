#pragma once

/// @file
/// @brief The item the player has selected and where a hand would take it (item reach plan, stage 1), shown on the debug
///        HUD; and the Activate press on it held until her hand would be there (stage 2, before the hand moves).
/// @note  The selection is the game's own crosshair target, so it is Better Third Person Selection's pick when that mod
///        runs and the game's when it does not. SKSE's CrosshairRefEvent is not used: with no target it names what
///        could be carried off at a distance (grabPickRef), and cannot say which of the two it named.

#include <hky/locomotion/Hands.h>

#include <array>

namespace CB::feature::controller::itemreach {

    /// @brief [Character] bItemReach (char_item_reach) at launch, then SetOn.
    bool On();
    /// @brief Switch it from the next frame and write [Character] bItemReach.
    void SetOn(bool on);

    /// @brief [Character] bItemReachTake (char_item_take) at launch, then SetTakeOn.
    bool TakeOn();
    /// @brief Switch it from the next press and write [Character] bItemReachTake.
    void SetTakeOn(bool on);

    /// @brief Puts the hand reaching for an item (or coming back from one) over `hand`, CharHands' answer for the frame (0 the
    ///        left): the item wins its hand from a rail. The other hand is left as it is.
    /// @note  Any thread: what it reads is a copy Tick writes under a lock.
    void Hands(std::array<hky::locomotion::HandAnswer, 2>& hand);

}  // namespace CB::feature::controller::itemreach
