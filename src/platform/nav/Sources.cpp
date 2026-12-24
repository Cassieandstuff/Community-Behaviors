#include "PCH.h"

#include "platform/nav/Sources.h"

/// @file
/// @brief Until traversal answers them (TR-A0b, A2, G2): every model and field none, so the builder runs, logs and publishes empty cells.
/// @note  Traversal replaces these bodies; nothing else calls them.

namespace CB::platform::nav {

    hky::locomotion::NavSourced<hky::locomotion::MeshModel> ModelFor(std::string_view, std::string_view, float) { return {}; }

    hky::locomotion::NavSourced<hky::locomotion::CellField> FieldFor(RE::FormID) { return {}; }

}  // namespace CB::platform::nav
