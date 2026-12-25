#pragma once

/// @file
/// @brief The item the player has selected and where a hand would take it (item reach plan, stage 1), shown on the debug
///        HUD; and the Activate press on it, which sends her to it: presses queue, and for each she walks to where a hand comes to it (her graph's
///        CB_InteractPath, on by IN_Walk: features/Path/PathWalk.h), turns,
///        plays the pickup for its height (Advanced Locomotion's TR_PickUp, by pose search) and takes it as her palm touches. That one follows the
///        other is the graph's doing: she has arrived, so CB_Attach holds her, and that starts the clip; from here comes only when it may. What she took
///        stays in that hand until it is behind her hip (CharHeldItem.h).
/// @note  Whatever she could be sent to is picked up in full view: with no way to it, or out of her reach, she plays the pickup from where she is and
///        the item is put in her hand at the touch. It never goes straight into the inventory for that.
/// @note  One hand at a time, turn about, while both are free: the one that took the last item brings it behind her hip as the other goes out. A hand
///        that holds something is left out of it. With both full she puts her weapons away first, and they stay away.
/// @note  A move of her own (a climb, a vault) breaks the queue off too. Pressed on a move, an item waits for her feet; on a hold it is taken at once, as
///        on a horse: there is no pickup to play, and both her hands are on it.
/// @note  What is queued is not selected any more, by the game or by Better Third Person Selection.
/// @note  Her own stick held one way breaks it off: what her hand is already at is taken, the rest stay where they are. Sprint runs her there.
/// @note  The selection is the game's own crosshair target, so it is Better Third Person Selection's pick when that mod
///        runs and the game's when it does not. SKSE's CrosshairRefEvent is not used: with no target it names what
///        could be carried off at a distance (grabPickRef), and cannot say which of the two it named.

#include <hky/locomotion/Hands.h>
#include <hky/locomotion/Reach.h>

#include <array>

namespace RE {
    class Actor;
}

namespace CB::feature::controller::itemreach {

    /// @brief Puts the hand reaching for an item, and one busy with what it took, over `hand`, CharHands' answer for the frame (0 the
    ///        left): the item wins its hand from a lean, and gives it up to a move or a hold (OffFeet). A hand doing neither is left as it is.
    /// @note  Any thread: what it reads is a copy Tick writes under a lock.
    void Hands(std::array<hky::locomotion::HandAnswer, 2>& hand);

    /// @brief Whether she is being led to an item (path::walk::Leads): the stick the movement model has is then not the player's, and nothing that
    ///        goes by what the player means (CharIntent.h) may read it. Any thread.
    bool Leads();

    /// @brief Whether a pickup is hers now, from the moment she stands to take it until its clip is over: her hands then have something to do.
    /// @note  A free hand that finds a counter to lean on blends the lean pose over the pickup, and that blend scales the clip's float slots with
    ///        it (by 1 - weight squared): the touch and the hand's own track then never reach what they are asked for. Any thread.
    bool Busy();

    /// @brief Whether a pickup has her or either of her arms: from the press until the last hand is back from behind her hip. Nothing else may take an
    ///        arm off what it holds then, the other one included: on a ledge she would have neither on it. Any thread.
    /// @note  Longer than Busy at both ends: a stick pushed as she rises ends the pickup, and the hand is on its way to her hip for 0.8 s yet.
    bool Claims();

    /// @brief What a reach needs of `actor`, read off its skeleton as last drawn, whatever it is doing: the shoulders, how long each arm is to the
    ///        palm, and which hands hold nothing. False without a third-person skeleton.
    /// @note  Drawn after hand IK: an arm that was driven may have its collarbone turned, and so its shoulder moved, by the solve.
    bool Body(RE::Actor& actor, hky::locomotion::ReachBody& out);

}  // namespace CB::feature::controller::itemreach
