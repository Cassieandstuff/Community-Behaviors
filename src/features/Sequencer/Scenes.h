#pragma once

#include <PCH.h>

#include <string>
#include <string_view>

class hkbCharacter;

/// @file
/// @brief Sequencer scenes: which role each reference plays in the scene it is in. A CBClipClusterGenerator reads its
///        character's role to pick its row, so both halves of a paired sequence run one node and each plays its own.

namespace CB::feature::sequencer {

    /// @return the reference whose graph `character` is (an actor, or an object such as a door); null for none.
    RE::TESObjectREFR* RefOf(const ::hkbCharacter* character);

    /// @return `ref`'s role in its scene; hky::relay::kSelfRole outside one.
    std::string RoleOf(RE::FormID ref);

    /// @brief `ref` plays `role` until ClearRole.
    void SetRole(RE::FormID ref, std::string_view role);
    void ClearRole(RE::FormID ref);

}  // namespace CB::feature::sequencer
