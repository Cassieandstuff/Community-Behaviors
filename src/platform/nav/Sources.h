#pragma once

#include <PCH.h>

#include <hky/locomotion/CellField.h>
#include <hky/locomotion/MeshModel.h>
#include <hky/locomotion/NavCells.h>

#include <string_view>

/// @file
/// @brief What the cells' builder (CharCells, HKY NavCells) reads from the game: a model's mesh and a cell's field. The seam between
///        nav-ai, who calls them, and traversal, who answers them (TR-A0b's bake cache and A2's collision; G2's land and water).
/// @note  Called on the builder's thread, never the game's: an answer may read a file or build a mesh, never take the physics world's lock.
///        Each answer is here it is, later (the cell's build waits and asks again), or none. Never an empty thing for one not read yet.
/// @note  The answer's owner is the source: immutable once given; a published cell build keeps its pointer, so a cache may let it go.

namespace CB::platform::nav {

    /// @brief A model's mesh for navigation, byte-exact names as world::Body gives them.
    /// @param part "" for the model's fixed parts as one, in the reference's root frame (a whole-model bake, or the fixed bodies'
    ///        collision put together); else that part alone, in its node's frame (a keyframed or dynamic body)
    /// @param weight how much waits for it (NavCellSources::model): read the heaviest first, so a missing shell or wall is in before barrels
    hky::locomotion::NavSourced<hky::locomotion::MeshModel> ModelFor(std::string_view model, std::string_view part, float weight);

    /// @brief The cell's ground, water and author volumes over its grid square and NavCellSettings::border round it, with no placed mesh
    ///        painted in. None: an interior with no land.
    hky::locomotion::NavSourced<hky::locomotion::CellField> FieldFor(RE::FormID cell);

}  // namespace CB::platform::nav
