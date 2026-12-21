#pragma once

/// @file
/// @brief Fires a shout word's spell the way a released shout looks and sounds, without vanilla's shout state machine.
/// @note  CastSpellImmediate applies a spell's effects but skips what the magic caster does around a real release: its
///        magic effects' Release sounds (MGEF SNDD; Whirlwind Sprint's is VOCShoutFXSprintFireSD) and, for effects that
///        end at once (duration 0), their imagespace (MGEF data; Whirlwind Sprint's is MAGShoutSprint03). Fire casts the
///        spell and plays both itself, from each of the spell's effects, so any shout's word gets its own.

namespace RE {
    class Actor;
    class SpellItem;
}

namespace CB::feature::shouts {

    /// @brief Casts `spell` on `actor` (self) and plays its effects' Release sounds from the actor, and their imagespace
    ///        when the actor is the player. Main thread.
    void Fire(RE::Actor& actor, RE::SpellItem& spell);

}  // namespace CB::feature::shouts
