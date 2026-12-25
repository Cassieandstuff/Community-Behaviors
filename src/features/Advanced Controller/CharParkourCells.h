#pragma once

#include <hky/locomotion/ParkourRun.h>
#include <hky/runtime/Physics.h>

#include <memory>

/// @file
/// @brief The player's parkour over our built cells (the new moves in the game): ParkourRun's world, read from the cells' last published
///        builds (cells::Built), each build's place graph through PlaceNodes.
/// @note  Never waits for a build: a cell not built yet has no nodes, and she has the base controller there (graph-in-game.md, "While a cell
///        isn't ready"). Asking a build copies a pointer under a lock held for nothing else (CharCells' shelf).
/// @note  An id names one build's stop: (slot << 23) | the stop's PlaceNodes id. The build of the node she is on, or going to, is held
///        while she is (Update's `on`), also when her cell is built again under her: the id stays valid. Asked from it, `nodes` gives the
///        new build's stops, with its stop at her hold's place as hers; with none there, the old build's stops along her line beside them.
///        Stale says when she is on an old build. Builds let go are freed on CharCells' pool, never on the physics step.
/// @note  One cell's place graph holds its neighbours' copies within its border: the nodes near her are the build of the cell she is in,
///        and, while held, the build she is on, so a node across the border she leapt from is still found.
/// @invariant One thread: the physics step that runs ParkourRun.

namespace CB::feature::controller::cells {

    class ParkourCells {
    public:
        explicit ParkourCells(const hky::locomotion::HopBody& body = {});
        ~ParkourCells();
        ParkourCells(const ParkourCells&)            = delete;
        ParkourCells& operator=(const ParkourCells&) = delete;

        /// @brief Takes up the builds published now for `at` (her feet, the world's frame), keeping the build of `on` (ParkourRun::On, -1:
        ///        none). Once a step, before the run's update.
        void Update(const hky::physics::Vec3& at, int on);
        /// @brief Lets go of every build it holds (her steps stopped: parkour off, a load), on CharCells' pool.
        void Clear();
        /// @brief ParkourRun's world: `nodes` and `blocked` over the builds Update took up. `clear` and `front` are left empty (BodySweep's).
        /// @pre   This outlives every ParkourRun made with it.
        hky::locomotion::ParkourWorld World();
        /// @brief Whether the cell holding `at` and its eight neighbours are built (cells::Ready).
        [[nodiscard]] bool Around(const hky::physics::Vec3& at) const;
        /// @brief Whether the cell holding `at` is built.
        [[nodiscard]] bool Here(const hky::physics::Vec3& at) const;
        /// @brief Whether `id` reads an older build than its cell has published now: she is on a place built again under her, or its cell
        ///        was let go or detached. False for an id no held build has.
        [[nodiscard]] bool Stale(int id) const;

    private:
        struct Impl;
        std::unique_ptr<Impl> m;
    };

}  // namespace CB::feature::controller::cells
