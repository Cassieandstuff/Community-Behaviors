#pragma once

/// @file
/// @brief The item the player has selected and where a hand would take it (item reach plan, stage 1), shown on the debug
///        HUD; and the Activate press on it, which sends her to it: presses queue, and for each she walks to where a hand comes to it, turns,
///        plays the pickup for its height (Advanced Locomotion's TR_PickUp, by pose search) and takes it as her palm touches. What she took
///        stays in that hand until it is behind her hip (CharHeldItem.h).
/// @note  Whatever she could be sent to is picked up in full view: with no way to it, or out of her reach, she plays the pickup from where she is and
///        the item is put in her hand at the touch. It never goes straight into the inventory for that.
/// @note  One hand at a time, turn about, while both are free: the one that took the last item brings it behind her hip as the other goes out. A hand
///        that holds something is left out of it. With both full she puts her weapons away first, and they stay away.
/// @note  What is queued is not selected any more, by the game or by Better Third Person Selection.
/// @note  Her own stick held one way breaks it off: what her hand is already at is taken, the rest stay where they are. Sprint runs her there.
/// @note  The selection is the game's own crosshair target, so it is Better Third Person Selection's pick when that mod
///        runs and the game's when it does not. SKSE's CrosshairRefEvent is not used: with no target it names what
///        could be carried off at a distance (grabPickRef), and cannot say which of the two it named.

#include <hky/locomotion/Hands.h>

#include <array>

namespace CB::feature::controller {
    struct Hull;
}

namespace CB::feature::controller::itemreach {

    /// @brief [Character] bItemReach (char_item_reach) at launch, then SetOn.
    bool On();
    /// @brief Switch it from the next frame and write [Character] bItemReach.
    void SetOn(bool on);

    /// @brief [Character] bItemReachTake (char_item_take) at launch, then SetTakeOn.
    bool TakeOn();
    /// @brief Switch it from the next press and write [Character] bItemReachTake.
    void SetTakeOn(bool on);

    /// @brief Puts the hand reaching for an item, and one busy with what it took, over `hand`, CharHands' answer for the frame (0 the
    ///        left): the item wins its hand from a rail. A hand doing neither is left as it is.
    /// @note  Any thread: what it reads is a copy Tick writes under a lock.
    void Hands(std::array<hky::locomotion::HandAnswer, 2>& hand);

    /// @brief One physics step of the player's: where she would stand for the item asked about, once for each. Nothing asked, it costs nothing.
    void Solve(const Hull& hull);

    /// @brief Whether she is being led to an item: the stick the movement model has is then not the player's, and nothing that goes by what the
    ///        player means (CharIntent.h) may read it. Any thread.
    bool Leads();

}  // namespace CB::feature::controller::itemreach
