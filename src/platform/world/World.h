#pragma once

#include <PCH.h>

#include <hky/locomotion/HandleChain.h>
#include <hky/runtime/Physics.h>

#include <cstdint>
#include <optional>
#include <span>
#include <string>

/// @file
/// @brief The world hook (contextual-traversal B2): the cells the game attaches, every body that enters or leaves a physics world, when bodies
///        wake and sleep, and the handle chain that carries each moving body's placement and gravity. One hook for everything that builds on
///        the world (the place graph, the cell field, the clouds), so none of them listens to Havok itself.
/// @note  Delivery:
///        - CellAttached runs on the main thread, synchronously, at the frame the hook first sees the cell attached and its physics world made:
///          the cell's data is there to read.
///        - Every other event comes on the hook's one delivery thread, in order for each body, never under Havok's lock. A body's events are
///          never out of order; two bodies' may be.
///        - CellDetaching comes through that queue after the removals the game made before the hook saw the cell go, and for an interior
///          after the removal of every body it still held there. It can be a frame late, so read the land and water at CellAttached. An
///          exterior body can still be removed after its cell's CellDetaching.
/// @note  Every BodyAdded is paired with exactly one BodyRemoved: when a world is deleted or an interior detaches, the hook sends the
///        removals of the bodies it still holds there. An interior attached again gets its bodies added again.
/// @note  Not delivered: bodies with no reference (the land, which the cell field reads itself) and actors' bodies.
/// @note  The chain answers for now, not for the event being delivered: a body removed since answers nullopt.

namespace CB::platform::world {

    /// @brief A serial the hook hands out when a body is added; never reused. A freed entity's address can come back for a new body, so the
    ///        pointer is no key.
    using BodyId   = std::uint64_t;
    /// @brief The physics world (hkpWorld*), only to tell worlds apart: exterior cells share one, each interior has its own.
    using WorldKey = const void*;

    enum class Motion : std::uint8_t { Fixed, Keyframed, Dynamic };

    struct CellInfo {
        RE::FormID         cell     = 0;
        RE::FormID         space    = 0;       ///< the worldspace; 0 indoors
        bool               interior = false;
        std::int32_t       x = 0, y = 0;       ///< the exterior grid square
        hky::physics::Aabb bounds;             ///< game units: the grid square, all heights; indoors, everything
        WorldKey           world = nullptr;
    };

    /// @brief A body as it was when added, copied under the world's lock.
    struct Body {
        BodyId                  id   = 0;
        RE::FormID              ref  = 0;
        /// @brief The attached cell whose grid square held the body's node when it was added (indoors, the interior cell), not the reference's
        ///        parent cell: persistent references sit in the worldspace's persistent cell, which never attaches. 0 when no attached cell held it.
        RE::FormID              cell = 0;
        std::string             model;         ///< the base form's model path, byte-exact as its TESModel gives it
        /// @brief The name of the node the collision object hangs on, byte-exact; "" when that node is the reference's 3D root.
        std::string             part;
        hky::physics::Transform place;         ///< the part node's world transform, game units (the frame its bake is in)
        /// @brief The reference's 3D root's world transform when added, game units: where a bake of the whole model goes. A reference can have
        ///        no body on its root (a windmill's only collision on its blades), so this is not some other body's place.
        hky::physics::Transform root;
        Motion                  motion = Motion::Fixed;
        std::uint8_t            layer  = 0;    ///< the collision layer
        /// @brief The hkpWorld. Inside BodyAdded it is alive, and so is the bhkWorld that owns it, so bhkWorldLock(world) works; outside it,
        ///        only a key.
        WorldKey                world  = nullptr;
        /// @brief The hkpEntity. Inside BodyAdded it is alive: the hook holds a Havok reference on it, its world and the world's bhkWorld from
        ///        the copy until every listener's BodyAdded has returned, and drops them on the main thread (a last release frees through the
        ///        thread's hkMemoryRouter, which the delivery thread has none of).
        /// @note  BodyAdded comes only while the body is still in its world as the hook knows it; one removed before it is never delivered,
        ///        nor its later events. It can still be removed during BodyAdded: read it under the world's lock, and its BodyRemoved comes
        ///        next. An entity or world read in from packfile data isn't reference counted, so the hook can't hold it, and that body is
        ///        never delivered.
        /// @warning Valid only inside BodyAdded. Never keep it, or add or remove a reference on it.
        const void*             entity = nullptr;
    };

    /// @brief What a consumer hears. Every method has an empty default.
    class Listener {
    public:
        virtual ~Listener() = default;
        virtual void CellAttached(const CellInfo& cell) {}
        /// @brief The cell's first burst of bodies is in: a second with no body added to it, or 5 s after its CellAttached. Bodies added later
        ///        still come as BodyAdded.
        virtual void CellSettled(RE::FormID cell) {}
        virtual void CellDetaching(const CellInfo& cell) {}
        virtual void BodyAdded(const Body& body) {}
        virtual void BodyRemoved(BodyId id) {}
        /// @brief A body's motion changed without leaving the world (a static building switched to physics). Only real changes.
        virtual void MotionChanged(BodyId id, Motion motion) {}
        /// @brief Havok put these bodies' islands to sleep or woke them.
        virtual void Awake(std::span<const BodyId> ids, bool awake) {}
    };

    /// @brief Adds `listener` (never removed, never deleted by the hook).
    /// @return false once the hook has started (its first frame with a listener), when nothing would replay what came before
    /// @note  Call during static initialization or plugin load. The hook does nothing while no one listens.
    bool Subscribe(Listener* listener);

    /// @brief The attached cell holding `point` (game units): the exterior grid square's, or indoors the interior cell; 0 for none.
    RE::FormID CellAt(const hky::physics::Vec3& point);

    /// @brief The body's link in its world's chain: its own for a keyframed or dynamic body, the root for a fixed one or one the hook does
    ///        not hold.
    /// @note  Every moving body's link sits straight under its world's root: the chain is flat until something needs a body to carry
    ///        another's override.
    hky::locomotion::HandleChain::LinkId LinkOf(BodyId id);
    /// @brief The body's placement now (as of the main thread's last frame), game units.
    std::optional<hky::physics::Transform> World(BodyId id);
    /// @brief The gravity the body feels now, in its own frame, game units / s².
    std::optional<hky::physics::Vec3> Gravity(BodyId id);
    /// @brief A pinned body's link is read every frame whatever its sleep (a count): an actor holding or using a handle on it pins it.
    void Pin(BodyId id);
    void Unpin(BodyId id);

}  // namespace CB::platform::world
