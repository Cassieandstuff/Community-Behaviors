#pragma once

/// @file
/// @brief The player's thu'um slots (thuum_pool, under shout_movement): one pool of slots, like D&D 5e ki points, in
///        place of vanilla's single shout cooldown.
/// @note  The slot count follows the dragon souls collected (the misc stat "Dragon Souls Collected", which spending a
///        soul on a word does not lower). Points are fractional: the whole part is the full slots, the rest is the one
///        slot refilling, so slots refill one after another.
/// @note  Vanilla is driven, not replaced. A shout's release sets HighProcessData::voiceRecoveryTime; the tick sees it
///        rise, spends a slot per word, and writes the timer back: 0 while a slot is full, else the time until the next
///        slot fills, so vanilla's own "can't shout yet" check does the gating.

namespace CB::feature::shouts::pool {

    /// @brief settings.ini [Shouts] tunables, read once.
    struct Tunables {
        int   base     = 1;       ///< iThuumSlotsBase: slots before any dragon soul
        int   perSlot  = 1;       ///< iThuumSoulsPerSlot: dragon souls collected per extra slot
        int   max      = 10;      ///< iThuumSlotsMax
        float slotTime = 15.0f;   ///< fThuumSlotTime: seconds to refill one slot, times ShoutRecoveryMult
    };
    const Tunables& Tune();

    /// @brief Whether the pool is switched on (shout_movement and thuum_pool).
    bool On();

    /// @brief The slot count. Any thread.
    int Slots();

    /// @brief Points 0..Slots(): full slots plus the refilling one's share. Any thread.
    float Points();

    /// @brief The full slots, floor(Points()). Any thread.
    int Full();

    /// @brief Spends `n` slots' worth of points; short of that, empties the pool, the refilling slot included.
    /// @pre   Main thread.
    /// @return whether all `n` were full.
    bool Spend(int n);

}  // namespace CB::feature::shouts::pool
