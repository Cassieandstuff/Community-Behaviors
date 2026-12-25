#pragma once

#include <Common/Base/hkBase.h>
#include <BSHavok/bhkWorld.h>

#include <hky/locomotion/MeshEdges.h>
#include <hky/runtime/Physics.h>

#include <platform/physics/QueryTag.h>

#include <cstdint>
#include <vector>

class hkpEntity;
class hkpWorld;

/// @file
/// @brief The game's collision near a point as triangles, read out of its shapes: what a ray can only be asked about, seen whole.
/// @note  The broad phase gives the bodies in the box and each mesh's own tree its triangles in it, so a town costs what is close by, not
///        what is loaded. Boxes and hulls are given as the triangles of their faces; round shapes (a sphere, a capsule, a cylinder) as a
///        closed twelve-sided prism when at least 10 units round, else left out and counted.

namespace CB::platform::physics {

    struct TriangleBox {
        hky::physics::Vec3 min, max;   ///< game units, world
        std::uint64_t      layers = ~0ull;   ///< bit n set: bodies on collision layer n are read
        bool               fixedOnly = false;   ///< only bodies that never move
        bool               landOnly  = false;   ///< only the land's own shape is read: no mesh in the box is walked (a cell's land)
    };
    /// @brief What a triangle came from.
    struct TriangleSource {
        std::uint8_t layer = 0;        ///< its body's collision layer
        bool         land  = false;    ///< the land itself, told by its shape: its layer (17) is also what some meshes are on
        std::uint32_t ref  = 0;        ///< the reference it is of (its FormID), 0 when none is known: what a climbing rule names (CharClimbRules)
        std::uint32_t material = 0;    ///< what it is made of, the game's MATERIAL_ID (bhkShape::GetMaterialID); 0 unknown, and the land's for now
    };
    struct TriangleReport {
        int   bodies = 0, triangles = 0;
        int   round  = 0;       ///< shapes left out: round and thinner than 10 units, or of a kind not known here
        bool  full   = false;   ///< stopped at its most (kMostTriangles, kMostBodyTriangles): what is read is cut
        float ms     = 0.0f;
    };
    inline constexpr int kMostTriangles     = 24000;
    inline constexpr int kMostBodyTriangles = 1 << 18;   ///< one body read whole: a model is made of it once

    /// @brief Reads the triangles in `box` into `out` (world, game units, counter-clockwise from their front), under the world's read lock.
    /// @param sources what each triangle came from, when asked for
    /// @pre   Called where GameWorld may be: inside a character's update, outside the physics step.
    /// @note  On a thread of CB's own too: it is given a Havok memory router first (HavokThread), which the broad phase's query needs on
    ///        every call. Where none can be made (SE, VR) nothing is read, said once a caller.
    TriangleReport ReadTriangles(::bhkWorld* world, QueryTag& tag, const TriangleBox& box, std::vector<hky::locomotion::MeshTriangle>& out,
                                 std::vector<TriangleSource>* sources = nullptr);

    /// @brief One body's collision as triangles in the world (game units), under its world's read lock: what a model is made from when its
    ///        NIF has no bake (traversal's model provider).
    /// @param entity the hkpEntity (world::Body::entity, valid until its BodyRemoved); world its hkpWorld (world::Body::world)
    /// @param closed set when every leaf was a closed solid (a box, a hull, a round one read as a prism); a mesh or an unread leaf leaves it false
    /// @pre   Not inside the physics step: the hook's delivery thread, or a character's update.
    /// @note  Every mesh is walked key by key through its container, never asked by box. The thread is given a Havok memory router first,
    ///        as for ReadTriangles. At most kMostBodyTriangles, `full` set past them.
    /// @param materials one per triangle, what it is made of (the game's MATERIAL_ID; 0 unknown), when asked for
    TriangleReport ReadBodyTriangles(const ::hkpEntity* entity, const ::hkpWorld* world, std::vector<hky::locomotion::MeshTriangle>& out, bool& closed,
                                     std::vector<std::uint32_t>* materials = nullptr);
    /// @brief One body's shape box in its own frame (game units) and that frame in the world, under its world's read lock.
    /// @return false when it has no shape
    bool ReadBodyBox(const ::hkpEntity* entity, const ::hkpWorld* world, hky::physics::Transform& frame, hky::physics::Vec3& lo, hky::physics::Vec3& hi);

}  // namespace CB::platform::physics
