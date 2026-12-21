#pragma once

#include <hky/layout/CBRootOffsetControlsModifier.h>
#include <Common/Base/hkBase.h>
#include <Behavior/Behavior/BehaviorGraph/hkbBehaviorGraph.h>
#include <Behavior/Behavior/Context/hkbContext.h>
#include <Behavior/Behavior/Modifier/hkbModifier.h>

/// @file
/// @brief CBRootOffsetControlsModifier, CB's own Havok modifier: how far one part (place or turn) of the body a character is drawn as may
///        part from the one physics moves, told to the driver in RootOffsetDriver.cpp (traversal plan 2t). The layout is
///        schema/modifiers/CBRootOffsetControlsModifier.yaml's: the platform registers the class from that descriptor (platform/classes)
///        and checks the sizes agree.
/// @note  Controls and driver apart, as Havok's own foot and hand IK have them: the graph says what is allowed where it is, the driver
///        does it once for the whole body, after the pose is blended and before a limb is solved.

namespace CB::feature::rootoffset {

    class RootOffsetControlsModifier : public ::hkbModifier {
    public:
        ::hkReal m_maxOffset;   ///< +0x50, game units or degrees
        ::hkInt8 m_part;        ///< +0x54, Part
        ::hkInt8 m_mode;        ///< +0x55, hky::locomotion::RootOffsetMode
        ::hkInt8 m_source;      ///< +0x56, Source

        /// @brief The finish constructor: the vtable on loaded bytes; serialized members stay as loaded.
        explicit RootOffsetControlsModifier(::hkFinishLoadedObjectFlag flag);
        RootOffsetControlsModifier(const RootOffsetControlsModifier& other);

        const ::hkClass* getClassType() const override;
        /// @brief Tells the driver this frame's limits.
        /// @note  Overridden even apart from that: hkbNode's own marks the node update-free, and the graph then skips copying bound
        ///        variables into it.
        void             update(const ::hkbContext& context, ::hkReal timestep) override;
        bool             isValid(::hkStringPtr& errorString) const override;
        ::hkbNode*       cloneNode(::hkbBehaviorGraph& rootBehavior) const override;
    };
    HKY_LAYOUT_CHECK(RootOffsetControlsModifier, hky::layout::CBRootOffsetControlsModifier);

}  // namespace CB::feature::rootoffset
