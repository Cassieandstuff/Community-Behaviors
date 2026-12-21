#pragma once

#include <cstdint>

/// @file
/// @brief A shout's voice, spoken from its own dialogue lines without the dialogue system: no equipped shout, no
///        condition evaluation, no dialogue state.
/// @note  Vanilla voices a shout through the `VoicePowers` quest's four topics, one per moment of the shout (Moment).
///        Each line names its shout in a GetEquippedShout condition, which is how the dialogue system picks it while
///        that shout is equipped. Here the lines are read as data instead: at first use every topic of those subtypes
///        is scanned for the shout its lines name, and Speak plays the first such line whose voice file exists for the
///        speaker's voice type, the way the engine's own speak routine plays a line (AE 0x14067a9d0): the dialogue
///        output model, the dialogue voice category, following the speaker.

namespace RE {
    class Actor;
    class TESShout;
}

namespace CB::feature::shouts::voice {

    /// @brief The moments vanilla voices, by their topic subtype (TESTopic::Subtype).
    enum class Moment : std::uint16_t {
        StartShort = 51,   ///< VPSS: a tapped shout's one word ("Wuld")
        StartLong  = 52,   ///< VPSL: a held shout's first word, said as the charge starts ("Wuld")
        EndShort   = 53,   ///< VPES: released at two words, the second ("Nah")
        EndLong    = 54,   ///< VPEL: released at three words, the second and third ("Nah Kest")
    };

    /// @brief Speaks `shout`'s line for `moment` from `actor`. False when no line of that shout and moment has a voice
    ///        file for the actor's voice type, or the sound could not start.
    /// @pre   Main thread, after the data has loaded.
    bool Speak(RE::Actor& actor, const RE::TESShout& shout, Moment moment);

}  // namespace CB::feature::shouts::voice
