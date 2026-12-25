#pragma once

#include <hky/layout/CBCollisionShapeModifier.h>
#include <Common/Base/hkBase.h>
#include <Behavior/Behavior/BehaviorGraph/hkbBehaviorGraph.h>
#include <Behavior/Behavior/Context/hkbContext.h>
#include <Behavior/Behavior/Modifier/hkbModifier.h>

/// @file
/// @brief The shape she collides with, as her behavior graph asks for it (CBCollisionShapeModifier, traversal plan 2za). The modifier
///        asks; CharPogo grants, on the capsule the game's own radius change puts her on.
/// @note  The player's alone so far: the pogo's slots are where the capsule is written.

namespace RE {
    class Actor;
}

namespace CB::feature::controller::shape {

    /// @brief What is asked for. Game units at scale 1; 0 keeps her own.
    struct Want {
        float radius = 0.0f;
        float height = 0.0f;   ///< the top over her feet
        float rate   = 0.0f;   ///< units/s; 0 = the game's own
    };

    /// @brief Asked of `actor` this frame (the modifier, while active). Neither a radius nor a height is no ask.
    void Ask(const RE::Actor* actor, const Want& want);
    /// @brief What the graph asks of the player now; false when it asks for nothing.
    bool Asked(Want& out);
    /// @brief What physics granted the player this step (CharPogo): the whole of what was asked, and how high the top could be (game units at scale 1).
    void Grant(bool fits, float room);
    /// @brief The last grant; false when none is fresh (not on her capsule yet, or nothing asked).
    bool Granted(bool& fits, float& room);

    class CollisionShapeModifier : public ::hkbModifier {
    public:
        ::hkReal m_radius;   ///< +0x50
        ::hkReal m_height;   ///< +0x54
        ::hkReal m_rate;     ///< +0x58
        ::hkReal m_room;     ///< +0x5C, out
        ::hkBool m_fits;     ///< +0x60, out

        explicit CollisionShapeModifier(::hkFinishLoadedObjectFlag flag);
        CollisionShapeModifier(const CollisionShapeModifier& other);

        const ::hkClass* getClassType() const override;
        /// @brief Asks for the shape, and answers with what was granted. Overridden even apart from that: hkbNode's own marks the node update-free, and the graph then skips
        ///        copying bound variables into it.
        void             update(const ::hkbContext& context, ::hkReal timestep) override;
        bool             isValid(::hkStringPtr& errorString) const override;
        ::hkbNode*       cloneNode(::hkbBehaviorGraph& rootBehavior) const override;
    };
    HKY_LAYOUT_CHECK(CollisionShapeModifier, hky::layout::CBCollisionShapeModifier);

}  // namespace CB::feature::controller::shape
