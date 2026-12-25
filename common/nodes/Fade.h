#pragma once

#include <hky/layout/CBFadeModifier.h>
#include <Common/Base/hkBase.h>
#include <Behavior/Behavior/BehaviorGraph/hkbBehaviorGraph.h>
#include <Behavior/Behavior/Condition/hkbCondition.h>
#include <Behavior/Behavior/Context/hkbContext.h>
#include <Behavior/Behavior/Modifier/hkbModifier.h>

#include <cstddef>

/// @file
/// @brief CBFadeModifier, CB's own Havok modifier: how much of a layer shows, faded in while a condition holds and out when it does not.
///        The layout is schema/modifiers/CBFadeModifier.yaml's: the hosts register the class from that descriptor (ClassBook.h).

namespace CB::nodes {

    class FadeModifier : public ::hkbModifier {
    public:
        static constexpr const char* kClassName = "CBFadeModifier";

        ::hkbCondition* m_condition;   ///< +0x50, counted; null always holds
        ::hkReal        m_riseTime;    ///< +0x58, seconds
        ::hkReal        m_fallTime;    ///< +0x5c, seconds
        ::hkReal        m_most;        ///< +0x60, 0..1
        ::hkReal        m_weight;      ///< +0x64, out
        ::hkReal        m_along;       ///< +0x68, runtime, this clone's own: how far in, 0..1, before it is eased

        /// @brief The finish constructor: the vtable on loaded bytes; serialized members stay as loaded.
        explicit FadeModifier(::hkFinishLoadedObjectFlag flag);
        /// @brief The cloneNode copy: the file's fields, its own runtime.
        FadeModifier(const FadeModifier& other);
        ~FadeModifier() override;

        const ::hkClass* getClassType() const override;
        void             update(const ::hkbContext& context, ::hkReal timestep) override;
        bool             isValid(::hkStringPtr& errorString) const override;
        ::hkbNode*       cloneNode(::hkbBehaviorGraph& rootBehavior) const override;
    };
    HKY_LAYOUT_CHECK(FadeModifier, hky::layout::CBFadeModifier);
    HKY_LAYOUT_FIELD(FadeModifier, m_condition, hky::layout::CBFadeModifier, condition);
    HKY_LAYOUT_FIELD(FadeModifier, m_riseTime, hky::layout::CBFadeModifier, riseTime);
    HKY_LAYOUT_FIELD(FadeModifier, m_fallTime, hky::layout::CBFadeModifier, fallTime);
    HKY_LAYOUT_FIELD(FadeModifier, m_most, hky::layout::CBFadeModifier, most);
    HKY_LAYOUT_FIELD(FadeModifier, m_weight, hky::layout::CBFadeModifier, weight);

}  // namespace CB::nodes
