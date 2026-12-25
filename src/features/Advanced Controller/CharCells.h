#pragma once

#include <hky/locomotion/LinkStops.h>
#include <hky/nav/NavMesh.h>
#include <hky/runtime/Physics.h>

#include <functional>
#include <memory>
#include <vector>

/// @file
/// @brief The graph in the game (master plan round 3): the world hook's cells and bodies into HKY's cell builder (NavCells), each loaded
///        cell's place graph, potentials and links built on workers of our own and published by swap.
/// @note  `[Performance] iNavWorkers` (the Settings page; default 2, at most iMaxThreads): the builder's workers, at BELOW_NORMAL.
/// @note  Bodies count at rest only: a reference's fixed bodies are one copy, placed by its root; a keyframed or dynamic body is a copy of
///        its own, read where it comes to rest. What moves without resting is round 4's.
/// @note  Our tiles (Tiles) hold the game's floor under our own layer: the one navmesh NPCs on our ways are routed on (D1c).

/// @note NavCellBuild only declared: NavCells.h reaches the hop rules' Hold (Hop.h), and the files that include this one also include the
///       height field's (NavGrid.h): the two cannot meet in one source.
namespace hky::locomotion {
    struct NavCellBuild;
    class CellField;
    struct LinkSpot;
}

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
    /// @brief The navmesh to walk on at `at`, on foot: indoors the interior's own (the game's, made when it attached), outdoors our tiles
    ///        (the game's floor from the attach, our layer once built). Null where none is yet. Any thread: a pointer copied under the
    ///        shelf's lock; hold it for as long as it is read.
    std::shared_ptr<const hky::nav::NavWorld> FloorAt(const hky::physics::Vec3& at);
    /// @brief Our tiles, from the cell field and the links of potentials (D1a); null before the first cell attaches.
    std::shared_ptr<const hky::nav::NavWorld> Tiles();
    /// @brief What answered later (a bake read, a cell's land) is in: the cells waiting are asked again now, not after their retry.
    void SourcesChanged();

    /// @brief Our tiles (Tiles) for a way from `from` to `to` when both ends lie in exterior cells built with something placed in them,
    ///        else null: no way of ours there (indoors never), and the engine's own pathing goes on. Any thread.
    std::shared_ptr<const hky::nav::NavWorld> RouteWorld(const hky::physics::Vec3& from, const hky::physics::Vec3& to);
    /// @brief The built cells' fields, by point (locomotion::FieldAt): what a way's narrow tops are read on (BeamsOf). Any thread.
    /// @note  It holds each build it has read while it lives, so a cell built again meanwhile frees none: one per question, not kept.
    std::function<const hky::locomotion::CellField*(const hky::physics::Vec3&)> Fields();

    /// @brief One of our links' moves, as a traveller's parts read them (NavCells::StopsOf); empty for a link of a cell built again since.
    ///        Any thread.
    std::vector<hky::locomotion::LinkStop> StopsOf(const hky::nav::Link& link);
    /// @brief The same link's moves as the player's parkour takes them (NavCells::SpotsOf, a person's body): what an NPC's run is given
    ///        one by one (CharNpcMoves). Any thread. Only where NavCells.h is included is the element whole.
    std::vector<hky::locomotion::LinkSpot> SpotsOf(const hky::nav::Link& link);

    /// @brief The cell's navmeshes as they are now, copied (the game's own floor, for NavWorld::AddCell). Main thread only.
    hky::nav::CellSource NavmeshesOf(RE::TESObjectCELL& cell);

}  // namespace CB::feature::controller::cells
