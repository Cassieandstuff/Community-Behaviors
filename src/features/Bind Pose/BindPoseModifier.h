#pragma once

#include <hky/layout/CBBindPoseModifier.h>
#include <Common/Base/hkBase.h>
#include <Behavior/Behavior/BehaviorGraph/hkbBehaviorGraph.h>
#include <Behavior/Behavior/Context/hkbContext.h>
#include <Behavior/Behavior/Generator/hkbGeneratorOutput.h>
#include <Behavior/Behavior/Modifier/hkbModifier.h>
#include <Behavior/Behavior/Utils/hkbBoneWeightArray.h>

/// @file
/// @brief CBBindPoseModifier, CB's own Havok modifier: a different rest for her body, each bone turned by a fixed amount over
///        whatever plays (hky::locomotion::BindPose). The layout is schema/modifiers/CBBindPoseModifier.yaml's: the platform
///        registers the class from that descriptor (platform/classes) and checks the sizes agree.

namespace CB::feature::bindpose {

    /// @brief A clone's: its clips' turns, and its skeleton's bones.
    struct State;

    class BindPoseModifier : public ::hkbModifier {
    public:
        ::hkStringPtr            m_pose;        ///< +0x50
        ::hkStringPtr            m_against;     ///< +0x58, empty: the skeleton's rest
        ::hkInt32                m_frame;       ///< +0x60, -1: the clips' mean
        ::hkReal                 m_weight;      ///< +0x64
        ::hkbBoneWeightArray*    m_bones;       ///< +0x68, counted; null: every bone the clips turn
        ::hkArray<::hkStringPtr> m_holdLimbs;   ///< +0x70, end bones
        ::hkReal                 m_easeTime;    ///< +0x80, seconds
        ::hkReal                 m_shown;       ///< +0x84, runtime: the weight shown now, eased
        State*                   m_state;       ///< +0x88, runtime: this clone's own

        /// @brief The finish constructor: the vtable on loaded bytes; serialized members stay as loaded.
        explicit BindPoseModifier(::hkFinishLoadedObjectFlag flag);
        BindPoseModifier(const BindPoseModifier& other);
        ~BindPoseModifier() override;

        const ::hkClass* getClassType() const override;
        void             activate(const ::hkbContext& context) override;
        void             update(const ::hkbContext& context, ::hkReal timestep) override;
        /// @brief Turns the bones by the shown weight, then puts the held limbs back where they were.
        void             modify(const ::hkbContext& context, ::hkbGeneratorOutput& inOut) override;
        bool             isValid(::hkStringPtr& errorString) const override;
        ::hkbNode*       cloneNode(::hkbBehaviorGraph& rootBehavior) const override;
    };
    HKY_LAYOUT_CHECK(BindPoseModifier, hky::layout::CBBindPoseModifier);

}  // namespace CB::feature::bindpose
