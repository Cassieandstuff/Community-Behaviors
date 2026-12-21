#pragma once

#include <hky/layout/CBLimbHoldControlsModifier.h>
#include <Common/Base/hkBase.h>
#include <Behavior/Behavior/BehaviorGraph/hkbBehaviorGraph.h>
#include <Behavior/Behavior/Context/hkbContext.h>
#include <Behavior/Behavior/Modifier/hkbModifier.h>

/// @file
/// @brief CBLimbHoldControlsModifier, CB's own Havok modifier: how far a limb may be drawn off its pose to stay where it came down, told to the
///        driver in LimbHoldDriver.cpp (traversal plan 2bbb). The layout is schema/modifiers/CBLimbHoldControlsModifier.yaml's: the platform
///        registers the class from that descriptor (platform/classes) and checks the sizes agree.

namespace CB::feature::limbhold {

    class LimbHoldControlsModifier : public ::hkbModifier {
    public:
        ::hkReal m_maxOffset;   ///< +0x50, game units
        ::hkReal m_release;     ///< +0x54, seconds
        ::hkReal m_maxDrop;     ///< +0x58, game units
        ::hkInt8 m_source;      ///< +0x5c, Source

        /// @brief The finish constructor: the vtable on loaded bytes; serialized members stay as loaded.
        explicit LimbHoldControlsModifier(::hkFinishLoadedObjectFlag flag);
        LimbHoldControlsModifier(const LimbHoldControlsModifier& other);

        const ::hkClass* getClassType() const override;
        /// @brief Tells the driver this frame's limits.
        /// @note  Overridden even apart from that: hkbNode's own marks the node update-free, and the graph then skips copying bound
        ///        variables into it.
        void             update(const ::hkbContext& context, ::hkReal timestep) override;
        bool             isValid(::hkStringPtr& errorString) const override;
        ::hkbNode*       cloneNode(::hkbBehaviorGraph& rootBehavior) const override;
    };
    HKY_LAYOUT_CHECK(LimbHoldControlsModifier, hky::layout::CBLimbHoldControlsModifier);

}  // namespace CB::feature::limbhold
