#pragma once

/// @file
/// @brief The player's thu'um pool (thuum_pool, under shout_movement): vanilla's shout cooldown turned into a debt that
///        shouts add to and that drains on its own, against a capacity that grows with the dragon souls collected.
/// @note  The debt lives in vanilla's own timer, HighProcessData::voiceRecoveryTime, so everything that reads it (the
///        compass meter, TrueHUD's shout emblem) follows. A released shout's cooldown (its word's recovery time, already
///        scaled by ShoutRecoveryMult) is added to the debt instead of replacing it (VoiceSpellFireHandler's call of
///        the timer's setter). A shout is allowed while the debt is under capacity (ActorMagicCaster::CheckCast); the
///        debt stops at the capacity, so a big shout empties the pool rather than overdrawing it.
/// @note  The drain runs at 1 + a ramp that grows the longer no shout is used (fThuumRegenRamp per second, reset by a
///        shout). Once the pool has emptied (debt at capacity) it stays empty fThuumDepletedHold seconds, then the ramp
///        grows fThuumDepletedPenalty times as fast until it is full again: a penalty on the acceleration, not a cap.
/// @note  The capacity is fThuumCapacityBase + fThuumCapacityPerSoul per dragon soul collected (the misc stat
///        "Dragon Souls Collected", which spending a soul on a word does not lower), up to fThuumCapacityMax: seconds of
///        cooldown it can hold. The debt is not saved: the pool is full after every load.

namespace CB::feature::shouts::pool {

    /// @brief settings.ini [Shouts] tunables, read once.
    struct Tunables {
        float capacityBase    = 30.0f;    ///< fThuumCapacityBase: seconds of cooldown before any dragon soul
        float capacityPerSoul = 10.0f;    ///< fThuumCapacityPerSoul: seconds per dragon soul collected
        float capacityMax     = 600.0f;   ///< fThuumCapacityMax
        float ramp            = 0.1f;     ///< fThuumRegenRamp: drain speed gained per second without a shout (1/s^2)
        float depletedPenalty = 0.25f;    ///< fThuumDepletedPenalty: the ramp's factor after the pool has emptied
        float depletedHold    = 5.0f;     ///< fThuumDepletedHold: seconds an emptied pool stays empty before refilling
    };
    const Tunables& Tune();

    /// @brief Whether the pool is switched on (shout_movement and thuum_pool).
    bool On();

    /// @brief Seconds of cooldown the pool holds. Any thread.
    float Capacity();

    /// @brief Seconds of cooldown owed. Any thread.
    float Debt();

    /// @brief What is left of the pool, 0 (empty) to 1 (full). Any thread.
    float Fill();

    /// @brief Whether a shout may start: the debt is under capacity. Any thread.
    bool CanShout();

    /// @brief Adds a shout's cooldown to the debt and resets the drain's ramp, as a released shout does.
    /// @pre   Main thread.
    void AddDebt(float seconds);

}  // namespace CB::feature::shouts::pool
