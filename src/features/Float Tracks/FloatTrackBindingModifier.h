#pragma once

#include <hky/layout/CBFloatTrackBindingModifier.h>
#include <Common/Base/hkBase.h>
#include <Behavior/Behavior/BehaviorGraph/hkbBehaviorGraph.h>
#include <Behavior/Behavior/Context/hkbContext.h>
#include <Behavior/Behavior/Generator/hkbGeneratorOutput.h>
#include <Behavior/Behavior/Modifier/hkbModifier.h>

#include <string>

/// @file
/// @brief CBFloatTrackBindingModifier, CB's own Havok modifier: one float slot of the pose it wraps, as the graph blended it,
///        written to a graph variable. The layout is schema/modifiers/CBFloatTrackBindingModifier.yaml's: the platform registers
///        the class from that descriptor (platform/classes) and checks the sizes agree.
/// @note  Why: the clips' float tracks are one kind of data read two ways. The pose search measures a track from the clip; the
///        behavior reads it here, blended (the AnimationDriven dial, an event's strength).
/// @note  How the engine blends a slot (decomp, float-slot-blending.md, 1.6.1170): unset is HK_REAL_MAX and never mixed in; a
///        slot only the incoming state writes is at full value from its first frame, hence `fadeIn`; one only the outgoing state
///        writes falls as 1 - w*w to 0. With the float track off its numbers are left over, so it is read only while on.

namespace CB::feature::floattracks {

    class FloatTrackBindingModifier : public ::hkbModifier {
    public:
        ::hkStringPtr m_slot;              ///< +0x50, the float slot's name, byte-exact
        ::hkReal      m_unsetValue;        ///< +0x58, what an unwritten slot reads as
        ::hkReal      m_fadeIn;            ///< +0x5c, seconds
        ::hkReal      m_value;             ///< +0x60, out
        float         m_in      = 1.0f;    ///< +0x64, runtime: how far the fade is, 0..1
        float         m_step    = 0.0f;    ///< +0x68, runtime: the last update's length, used by the next modify

        /// @brief The finish constructor: the vtable on loaded bytes; serialized members stay as loaded.
        explicit FloatTrackBindingModifier(::hkFinishLoadedObjectFlag flag);
        FloatTrackBindingModifier(const FloatTrackBindingModifier& other);

        const ::hkClass* getClassType() const override;
        void             activate(const ::hkbContext& context) override;
        /// @brief Keeps the step's length for modify.
        /// @note  Overridden even apart from that: hkbNode's own marks the node update-free, and the graph then skips copying
        ///        bound variables into it.
        void             update(const ::hkbContext& context, ::hkReal timestep) override;
        /// @brief Reads the slot from the pose it wraps and writes `value`, and the variable it is bound to when it changed.
        void             modify(const ::hkbContext& context, ::hkbGeneratorOutput& inOut) override;
        bool             isValid(::hkStringPtr& errorString) const override;
        ::hkbNode*       cloneNode(::hkbBehaviorGraph& rootBehavior) const override;
    };
    HKY_LAYOUT_CHECK(FloatTrackBindingModifier, hky::layout::CBFloatTrackBindingModifier);

}  // namespace CB::feature::floattracks
