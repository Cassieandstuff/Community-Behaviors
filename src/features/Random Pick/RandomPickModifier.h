#pragma once

#include <hky/layout/CBRandomPickModifier.h>
#include <hky/locomotion/RandomPick.h>
#include <Common/Base/hkBase.h>
#include <Behavior/Behavior/BehaviorGraph/hkbBehaviorGraph.h>
#include <Behavior/Behavior/Condition/hkbCondition.h>
#include <Behavior/Behavior/Context/hkbContext.h>
#include <Behavior/Behavior/Modifier/hkbModifier.h>

/// @file
/// @brief CBRandomPickModifier, CB's own Havok modifier: every so often one of several, at random (hky::locomotion::RandomPick), an idle's breaks
///        first. The layout is schema/modifiers/CBRandomPickModifier.yaml's: the platform registers the class from that descriptor
///        (platform/classes) and checks the sizes agree.

namespace CB::feature::randompick {

    class RandomPickModifier : public ::hkbModifier {
    public:
        ::hkbCondition*              m_condition;   ///< +0x50, counted; null always holds
        ::hkInt32                    m_count;       ///< +0x58
        ::hkReal                     m_leastWait;   ///< +0x5c, seconds
        ::hkReal                     m_mostWait;    ///< +0x60, seconds
        ::hkBool                     m_playing;     ///< +0x64, in
        ::hkBool                     m_active;      ///< +0x65, out
        ::hkInt32                    m_pick;        ///< +0x68, out
        hky::locomotion::RandomPick* m_state;       ///< +0x70, runtime: this clone's own

        /// @brief The finish constructor: the vtable on loaded bytes; serialized members stay as loaded.
        explicit RandomPickModifier(::hkFinishLoadedObjectFlag flag);
        RandomPickModifier(const RandomPickModifier& other);
        ~RandomPickModifier() override;

        const ::hkClass* getClassType() const override;
        void             update(const ::hkbContext& context, ::hkReal timestep) override;
        bool             isValid(::hkStringPtr& errorString) const override;
        ::hkbNode*       cloneNode(::hkbBehaviorGraph& rootBehavior) const override;
    };
    HKY_LAYOUT_CHECK(RandomPickModifier, hky::layout::CBRandomPickModifier);

}  // namespace CB::feature::randompick
