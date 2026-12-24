#pragma once

#include <cstdint>
#include <string_view>

class hkbCharacter;
class hkbClipGenerator;

/// @file
/// @brief Clip binding at run time: a clip CB places in front of a character binds per character, by that character's
///        own roster, instead of through the engine's LoadClips stamp on a template every project shares. The roster is
///        its project's, from the folders its characters' `Characters\` files list (CB's compile): a clip outside them
///        does not bind.

namespace CB::feature::sequencer {

    /// @return `animation`'s binding index in `character`'s roster: the position of the LAST entry whose file name
    ///         matches (LoadClips' key and rule, codec::resource::ClipSlotKey); -1 when the roster has none.
    /// @note  Cached per roster (its string data), so a project's characters share one table.
    std::int64_t IndexOf(const ::hkbCharacter* character, std::string_view animation);

    /// @brief Binds `clone` (a character's own clone of a clip generator) to `animation` in that character's roster.
    /// @return false, leaving `clone` as it was, when the roster lacks `animation`.
    /// @pre   `clone` is not active: the index is read when it activates.
    bool Bind(const ::hkbCharacter* character, ::hkbClipGenerator* clone, std::string_view animation);

}  // namespace CB::feature::sequencer
