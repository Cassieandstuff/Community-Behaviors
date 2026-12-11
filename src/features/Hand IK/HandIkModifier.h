#pragma once

#include <hky/layout/CBHandIkModifier.h>
#include <hky/layout/CBHandIkModifierHand.h>
#include <hky/locomotion/Dock.h>
#include <Common/Base/hkBase.h>
#include <Behavior/Behavior/BehaviorGraph/hkbBehaviorGraph.h>
#include <Behavior/Behavior/Context/hkbContext.h>
#include <Behavior/Behavior/Modifier/hkbModifier.h>

/// @file
/// @brief CBHandIkModifier, CB's own Havok modifier: hands reaching for bound targets (solved after the graph, after
///        foot IK, from the character data's hkbHandIkDriverInfo) and the root docking so the hands land. The layout is
///        schema/modifiers/CBHandIkModifier.yaml's.
/// @note  One modifier for both, as the user settled (2026-12-11): the dock's gap is the mean of the enabled hands'.

namespace CB::feature::handik {

    struct HandIkModifierHand {
        ::hkVector4 m_target;            ///< +0x00, bind a VECTOR3/VECTOR4 variable at `hands:<i>/target`
        ::hkInt32   m_handIndex;         ///< +0x10, into hkbHandIkDriverInfo::m_hands
        ::hkReal    m_onFraction;        ///< +0x14
        ::hkReal    m_fadeInDuration;    ///< +0x18
        ::hkReal    m_fadeOutDuration;   ///< +0x1c
        ::hkInt8    m_targetSpace;       ///< +0x20, schema enum HandIkSpace
        ::hkBool    m_enable;            ///< +0x21
    };
    HKY_LAYOUT_CHECK(HandIkModifierHand, hky::layout::CBHandIkModifierHand);
    HKY_LAYOUT_FIELD(HandIkModifierHand, m_handIndex, hky::layout::CBHandIkModifierHand, handIndex);
    HKY_LAYOUT_FIELD(HandIkModifierHand, m_enable, hky::layout::CBHandIkModifierHand, enable);

    class HandIkModifier : public ::hkbModifier {
    public:
        enum Space : ::hkInt8 { kWorld = 0, kModel = 1 };
        enum Translate : ::hkInt8 { kHorizontal = 0, kFull = 1 };

        ::hkArray<HandIkModifierHand> m_hands;           ///< +0x50
        ::hkReal                      m_dockWeight;      ///< +0x60
        ::hkReal                      m_dockDuration;    ///< +0x64
        ::hkInt8                      m_dockCurve;       ///< +0x68, schema enum BlendCurve
        ::hkInt8                      m_dockTranslate;   ///< +0x69
        bool                          m_warnedUndriven = false;   ///< +0x6a, runtime
        float                         m_timestep = 0;    ///< +0x6c, runtime: update's, for modify
        hky::locomotion::Dock         m_dock;            ///< +0x70, runtime (24 bytes)

        explicit HandIkModifier(::hkFinishLoadedObjectFlag flag);
        HandIkModifier(const HandIkModifier& other);

        const ::hkClass* getClassType() const override;
        /// @brief The dock starts over.
        void             activate(const ::hkbContext& context) override;
        /// @brief Keeps the timestep for modify.
        /// @note  Overridden even apart from that: hkbNode's own marks the node update-free.
        void             update(const ::hkbContext& context, ::hkReal timestep) override;
        /// @brief States each enabled hand's reach for the post-graph solve, and adds the dock's step to the frame's
        ///        root motion.
        void             modify(const ::hkbContext& context, ::hkbGeneratorOutput& inOut) override;
        bool             isValid(::hkStringPtr& errorString) const override;
        ::hkbNode*       cloneNode(::hkbBehaviorGraph& rootBehavior) const override;
    };
    HKY_LAYOUT_CHECK(HandIkModifier, hky::layout::CBHandIkModifier);
    HKY_LAYOUT_FIELD(HandIkModifier, m_hands, hky::layout::CBHandIkModifier, hands);
    HKY_LAYOUT_FIELD(HandIkModifier, m_dockTranslate, hky::layout::CBHandIkModifier, dockTranslate);

}  // namespace CB::feature::handik
