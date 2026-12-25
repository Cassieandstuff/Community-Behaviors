#pragma once

#include <hky/locomotion/LinkStops.h>
#include <hky/nav/NavMesh.h>
#include <hky/runtime/Physics.h>

#include <memory>
#include <vector>

/// @file
/// @brief The graph in the game (master plan round 3): the world hook's cells and bodies into HKY's cell builder (NavCells), each loaded
///        cell's place graph, potentials and links built on workers of our own and published by swap.
/// @note  `[Performance] iNavWorkers` (the Settings page; default 2, at most iMaxThreads): the builder's workers, at BELOW_NORMAL.
/// @note  Bodies count at rest only: a reference's fixed bodies are one copy, placed by its root; a keyframed or dynamic body is a copy of
///        its own, read where it comes to rest. What moves without resting is round 4's.
/// @note  Until D1c, our own tiles go into a navmesh of their own (Tiles), with the game's floor under them, beside the height field's,
///        so one run can compare the two.

/// @note NavCellBuild only declared: NavCells.h reaches the hop rules' Hold (Hop.h), and the files that include this one also include the
///       height field's (NavGrid.h): the two cannot meet in one source.
namespace hky::locomotion { struct NavCellBuild; }

namespace CB::feature::controller::cells {

    /// @brief Whether the cell has its graph built (a cell not ready reads as unknown, never empty).
    bool Ready(RE::FormID cell);
    /// @brief The same for the attached cell holding `point` (game units).
    bool ReadyAt(const hky::physics::Vec3& point);
    /// @brief The cell's published build; null when not ready. Any thread: a pointer copied under a lock held for nothing else.
    std::shared_ptr<const hky::locomotion::NavCellBuild> Built(RE::FormID cell);
    /// @brief Lets go of a build on CharCells' pool, so the last reference is never dropped (the whole place graph freed) on the caller's
    ///        thread: the physics step's.
    void Release(std::shared_ptr<const hky::locomotion::NavCellBuild> build);
    /// @brief The published builds whose cell, grown by `radius`, holds `at` (game units), the one `at` is in first; an interior: just it.
    ///        Any thread: a lookup under CharCells' lock, never a wait for a build.
    std::vector<std::shared_ptr<const hky::locomotion::NavCellBuild>> BuiltNear(const hky::physics::Vec3& at, float radius);
    /// @brief Our tiles, from the cell field and the links of potentials (D1a); null before the first cell attaches.
    std::shared_ptr<const hky::nav::NavWorld> Tiles();
    /// @brief What answered later (a bake read, a cell's land) is in: the cells waiting are asked again now, not after their retry.
    void SourcesChanged();

    /// @brief The navmesh a way from `from` to `to` is asked of: ours (Tiles) when both ends lie in cells built with something placed in
    ///        them, else `old` (the height field's, until D1c). Any thread.
    std::shared_ptr<const hky::nav::NavWorld> RouteWorld(const hky::physics::Vec3& from, const hky::physics::Vec3& to, std::shared_ptr<const hky::nav::NavWorld> old);

    /// @brief One of our links' moves, as a traveller's parts read them (NavCells::StopsOf); empty for a link of the old tiles, or of a
    ///        cell built again since. Any thread.
    std::vector<hky::locomotion::LinkStop> StopsOf(const hky::nav::Link& link);

    /// @brief The cell's navmeshes as they are now, copied (the game's own floor, for NavWorld::AddCell). Main thread only.
    hky::nav::CellSource NavmeshesOf(RE::TESObjectCELL& cell);

}  // namespace CB::feature::controller::cells
