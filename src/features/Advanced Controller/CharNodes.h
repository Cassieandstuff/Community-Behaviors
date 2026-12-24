#pragma once

#include "CharAffordance.h"
#include "CharGround.h"

#include <hky/locomotion/Confirm.h>
#include <hky/locomotion/HeightField.h>
#include <hky/locomotion/NavGrid.h>
#include <hky/locomotion/NodeGraph.h>
#include <hky/locomotion/Shimmy.h>
#include <hky/nav/NavMesh.h>
#include <hky/nav/Walls.h>

#include <cmath>
#include <map>
#include <memory>
#include <vector>

/// @file
/// @brief The world round her read into a height field block by block, and the nodes and links of its tops (traversal plan 2u:
///        locomotion::HeightField, NodeGraph), for the rail she walks (CharRail.h); which foot came down on which node (2v); and a test view of
///        it all, with the way through the nodes the stick asks for (NodeRoute), and the lips her hands could hold (2w).
/// @note  Read while parkour is on. The view is off at every launch; the Parkour page turns it on for the session, and the HUD draws it
///        (bDebugHud).
/// @note  One block is read a physics step, under the world's read lock; all else is one worker's, below the game's own threads.

namespace CB::feature::controller::nodes {

    /// @brief The view's switch.
    bool On();
    void SetOn(bool on);

    struct World {
        hky::locomotion::HeightField field;
        hky::locomotion::NodeGraph   graph;
        std::vector<hky::locomotion::HoldReach> reaches;   ///< of the graph's holds: a hand goes over from one to the other
        std::vector<hky::nav::Link>             links;     ///< our own tiles' links between sections, every loaded cell's (traversal-cell-build.md step 3)
        /// @brief The one navmesh outside: the game's floor and our layer over it, for a way through them. The worker builds cells in it
        ///        while others ask: it locks itself.
        std::shared_ptr<const hky::nav::NavWorld> own;
        /// @brief The navmesh of where she is, for anyone's way (FindPath, Nearest): outside `own`, inside the interior's own navmesh (the
        ///        game's floor only, no links). Locks itself, as `own`.
        /// @note  The NPC router keeps to `own`, so nothing indoors is answered by ours: a way here is not an NPC's path.
        std::shared_ptr<const hky::nav::NavWorld> floor;
        /// @brief Every loaded cell's walls (traversal-cell-build.md step 4b): upright faces of the solids, each a surface of its own.
        std::vector<hky::nav::WallSurface> walls;
        /// @brief Every loaded cell's holds off our own tiles' solids (step 4c), and a hand's reaches between them (indices into `ourHolds`).
        std::vector<hky::locomotion::Hold>      ourHolds;
        std::vector<hky::locomotion::HoldReach> ourReaches;
        /// @brief Places on `ourHolds` (hold, point) by the 128-unit square they lie in: what is near is asked of a few squares, not of every hold.
        std::map<std::pair<int, int>, std::vector<std::pair<int, int>>> holdsAt;
        static constexpr float kHoldSquare = 128.0f;
        /// @brief Each place on our holds within `reach` along the ground of (x, y).
        template <class F>
        void HoldsNear(float x, float y, float reach, F&& each) const
        {
            const int r = static_cast<int>(std::ceil(reach / kHoldSquare)), cx = static_cast<int>(std::floor(x / kHoldSquare)), cy = static_cast<int>(std::floor(y / kHoldSquare));
            for (int v = -r; v <= r; ++v)
                for (int u = -r; u <= r; ++u) {
                    const auto it = holdsAt.find({ cx + u, cy + v });
                    if (it == holdsAt.end()) continue;
                    for (const auto& [h, n] : it->second) {
                        const auto& p = ourHolds[static_cast<std::size_t>(h)].points[static_cast<std::size_t>(n)];
                        if (std::hypot(p.at.x - x, p.at.y - y) <= reach) each(p);
                    }
                }
        }

        /// @brief Whether the cell under `feet` has a tile of our own.
        [[nodiscard]] bool Owns(const hky::physics::Vec3& feet) const
        {
            constexpr float kCell = 4096.0f;
            return own && own->HasOwnCell(static_cast<int>(std::floor(feet.x / kCell)), static_cast<int>(std::floor(feet.y / kCell)));
        }
    };
    /// @brief What is known now, a town round her and the same for her and for anyone; null before anything is. Any thread's, and it does not change under who holds it.
    std::shared_ptr<const World> Known();

    /// @brief One physics step of the player's. With the view on, and everything round her read, it goes on to the cells loaded about her, a
    ///        block at a time, and tells the log what reading each whole cell costs; those are counted and let go.
    void Look(const Hull& hull, const affordance::Wish& wish, float facing);

}  // namespace CB::feature::controller::nodes
