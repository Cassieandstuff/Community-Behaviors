#pragma once

#include <cstdint>

/// @file
/// @brief The Whirlwind Sprint charge jump (shout_charge_jump, under shout_movement and char_ground_states): landing with
///        Jump held, and holding it fChargeJumpDelay longer, charges a launch straight up, its height set by how far the
///        charge got.
/// @note  Split by thread. The physics step (CharStateWrapper) runs the charge: it asks WordMax once at the landing that
///        starts it and holds the answer, reads the graph's scale, posts signals and publishes values. The main thread
///        (Tick, after each input dispatch) writes the graph variables, raises the graph events, speaks the words, fires
///        the launch's word and adds its cost to the pool. Graph calls never run on the physics thread.
/// @note  The words: Wuld as the charge starts, Nah at lock 1, Kest at lock 2. Released before lock 2, the launch is the
///        Nah launch (half height), scaled a little by the hold; at lock 2 it is the full launch. Only the launch fires a
///        spell: the reached word's (ShoutFire.h), its release sound and imagespace with it.
/// @note  The voice is vanilla's own split (ShoutVoice.h): "Wuld" as the charge starts (the held shout's first word),
///        then "Nah" or "Nah Kest" at the launch.

namespace CB::feature::controller::charge {

    /// @brief What the physics step tells the main thread, in order.
    enum class Signal : std::uint8_t {
        Start,    ///< the charge began (Wuld): JumpChargeStart
        Lock,     ///< a lock was reached (`word` 1 Nah, 2 Kest): JumpChargeLock
        Launch,   ///< released at `word`: JumpChargeLaunch, that word's spell
        Cancel,   ///< the charge ended without a launch: JumpChargeCancel
        Apex,     ///< a charged launch stopped rising: JumpChargeApex
    };

    /// @brief settings.ini [Shouts] tunables, read once.
    struct Tunables {
        /// @brief fChargeJumpDelay: seconds Jump stays held after the landing before the charge starts; she moves freely
        ///        until then. Why: started at the landing, it took every early press in a run of jumps.
        float delay   = 3.0f;
        float time    = 1.0f;      ///< fChargeJumpTime: seconds from the charge's start to lock 2
        float lock1   = 0.5f;      ///< fChargeJumpLock1: the meter (0-1) at lock 1
        float height  = 1000.0f;   ///< fChargeJumpHeight: game units of the full (Kest) launch
        float holdMin = 0.8f;      ///< fChargeJumpHoldMin: the Nah launch's share of its height released at once
    };
    const Tunables& Tune();

    /// @brief Whether the charge jump is switched on (shout_movement and shout_charge_jump).
    bool On();

    /// @brief The highest word a charge started now reaches: 0 = no charge (fewer than two of Whirlwind Sprint's words
    ///        unlocked), 1 = Nah, 2 = Kest. Read from the words and the pool at the call: the physics step asks once, at
    ///        the landing that starts a charge, and holds the answer to its launch.
    /// @note  Any thread. A word's unlocked flag is set on the main thread and the pool's values are atomics, so a
    ///        physics-thread read is at most a frame behind.
    /// @note  With the thu'um pool on (ThuumPool.h) a charge starts only while the pool is not empty, and the launch
    ///        adds the cooldown of the words it reached to the pool's debt, as vanilla's Whirlwind Sprint of that many
    ///        words would: a Kest launch costs a full Whirlwind Sprint. A cancelled charge costs nothing.
    int WordMax();

    /// @brief fJumpChargeScale as the graph last held it, 1 when the graph does not declare it. Any thread.
    float GraphScale();

    /// @brief Queues `s` for the main thread. Physics thread.
    void Post(Signal s, int word = 0);

    /// @brief The values the main thread writes to the graph: the latest call wins. Physics thread.
    /// @param meter    the charge's progress 0-1 (0 when not charging)
    /// @param word     the word reached (0 Wuld, 1 Nah, 2 Kest), held through a charged launch's flight
    /// @param wordMax  the highest word the charge can reach (WordMax at its start), held like `word`; 0 otherwise
    /// @param vz       the vertical velocity, game units/s (+ up)
    /// @param apex     a charged launch has stopped rising
    /// @param toApex   seconds to the apex, as predicted at a charged launch
    void Publish(float meter, int word, int wordMax, float vz, bool apex, float toApex);

}  // namespace CB::feature::controller::charge
