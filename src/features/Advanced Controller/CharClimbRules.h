#pragma once

#include <cstdint>

/// @file
/// @brief What mod authors say may and may not be climbed (traversal-hfw.md P4): JSON rules under
///        `Data/SKSE/Plugins/Community Behaviors/Climbing/`, read once (the first cell built asks), by base form, EditorID or model path.
/// @note  A file holds `{ "climbing": [ { "form": "Skyrim.esm|0x0001A2B3", "climb": "never" }, { "editorID": "...", "climb": "always" },
///        { "model": "Architecture\\Whiterun\\WRTempleOfKynareth01.nif", "climb": "never" } ] }`. A model path is matched as the engine
///        finds a resource, case and slashes aside, with or without its leading `meshes\`. A rule by form or EditorID goes before one by model;
///        of two of a kind, the one read last; files are read in their names' order.
/// @note  The cell build asks it of every triangle's reference (CharNodes): `Never` is laid down as ground (walked on, never held: no holds,
///        no post rings, no beams on it), `Always` as a thing built or placed (held where its shape allows, a rock or a cliff too). The land
///        itself is never changed.

namespace CB::feature::controller::climbrules {

    enum class Climb : std::uint8_t { Default, Never, Always };

    /// @brief What the rules say of the reference `ref` (a FormID; 0: nothing). Remembered per reference.
    /// @note  The game's thread (it reads the reference's base form).
    Climb Of(std::uint32_t ref);

}  // namespace CB::feature::controller::climbrules
