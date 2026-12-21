#pragma once

#include <hky/layout/CBSlopeLayerModifier.h>
#include <Common/Base/hkBase.h>
#include <Behavior/Behavior/BehaviorGraph/hkbBehaviorGraph.h>
#include <Behavior/Behavior/Context/hkbContext.h>
#include <Behavior/Behavior/Generator/hkbGeneratorOutput.h>
#include <Behavior/Behavior/Modifier/hkbModifier.h>

/// @file
/// @brief CBSlopeLayerModifier, CB's own Havok modifier: what GASP's slope clips do with a body, over whichever clip plays and as much as the way is
///        steep (traversal plan 2iii; hky::locomotion::SlopeLayer). The layout is schema/modifiers/CBSlopeLayerModifier.yaml's: the platform
///        registers the class from that descriptor (platform/classes) and checks the sizes agree.

namespace CB::feature::slopelayer {

    /// @brief A character's: how steep it is drawn now, its clips' shapes, and its skeleton's bones.
    struct State;

    class SlopeLayerModifier : public ::hkbModifier {
    public:
        ::hkReal      m_share;      ///< +0x50
        ::hkReal      m_time;       ///< +0x54, seconds
        ::hkReal      m_grade;      ///< +0x58, deg
        ::hkReal      m_slope;      ///< +0x5c, out: deg, up is positive
        ::hkStringPtr m_walk;       ///< +0x60
        ::hkStringPtr m_walkUp;     ///< +0x68
        ::hkStringPtr m_walkDown;   ///< +0x70
        ::hkStringPtr m_run;        ///< +0x78
        ::hkStringPtr m_runUp;      ///< +0x80
        ::hkStringPtr m_runDown;    ///< +0x88
        State*        m_state;      ///< +0x90, runtime: this clone's own

        /// @brief The finish constructor: the vtable on loaded bytes; serialized members stay as loaded.
        explicit SlopeLayerModifier(::hkFinishLoadedObjectFlag flag);
        SlopeLayerModifier(const SlopeLayerModifier& other);
        ~SlopeLayerModifier() override;

        const ::hkClass* getClassType() const override;
        void             activate(const ::hkbContext& context) override;
        void             update(const ::hkbContext& context, ::hkReal timestep) override;
        /// @brief Poses the body as update left it, her feet where they were.
        void             modify(const ::hkbContext& context, ::hkbGeneratorOutput& inOut) override;
        bool             isValid(::hkStringPtr& errorString) const override;
        ::hkbNode*       cloneNode(::hkbBehaviorGraph& rootBehavior) const override;
    };
    HKY_LAYOUT_CHECK(SlopeLayerModifier, hky::layout::CBSlopeLayerModifier);

}  // namespace CB::feature::slopelayer
