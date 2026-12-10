#pragma once

#include <cstdint>

/// @file
/// @brief The graph's shout layer (Integrated Thuum's CB_ShoutLayer, over Advanced Locomotion's pose search): which shout
///        plays, and how much of the body it takes.
/// @note  The layer is two parametric blends at PoseSearch.hkx's root. fShoutUpper blends the shout over the pose
///        search's upper body (vanilla's UpperBody mask), fShoutLegs over its legs, so an ordinary shout plays on the
///        torso while the legs keep walking, and a shout that needs the legs (the charge jump's kneel) takes them too.
///        Both pick their child by iCBShout (Shout). CB eases both weights toward their targets on the main thread
///        (fShoutBlendTime seconds, [Shouts]), so a shout fades in and out instead of popping.
/// @note  The clips drive the shout through annotations, handled on the main thread:
///        - `CB_ShoutSpeak.<moment>` (StartShort, StartLong, EndShort, EndLong) says the playing shout's line for that
///          moment (ShoutVoice.h);
///        - `CB_ShoutRelease.<word>` (0-2) casts that word's spell and adds its cooldown to the thu'um pool.
///        The playing shout is the layer's child's: Whirlwind Sprint for the charge, the equipped shout for Generic.

namespace CB::feature::shouts::layer {

    /// @brief The layer's children, by iCBShout. The graph's selectors list them in this order.
    enum class Shout : std::int32_t {
        Generic         = 0,   ///< any shout without a child of its own
        WhirlwindCharge = 1,   ///< the charge jump: a blend over fJumpChargeMeter, legs included
    };

    /// @brief Plays `shout` on the layer: the upper body, and the legs too when `legs`. Main thread.
    void Begin(Shout shout, bool legs);

    /// @brief Fades the layer out; iCBShout keeps its child until both weights are back at 0. Main thread.
    void End();

}  // namespace CB::feature::shouts::layer
