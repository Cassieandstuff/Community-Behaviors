#pragma once

#include <hky/layout/CBBodyTurnModifier.h>
#include <Common/Base/hkBase.h>
#include <Behavior/Behavior/BehaviorGraph/hkbBehaviorGraph.h>
#include <Behavior/Behavior/Context/hkbContext.h>
#include <Behavior/Behavior/Generator/hkbGeneratorOutput.h>
#include <Behavior/Behavior/Modifier/hkbModifier.h>

/// @file
/// @brief CBBodyTurnModifier, CB's own Havok modifier: her legs drawn turned to the way she goes, and her chest and weight into a turn the
///        playing clip does not have (traversal plan 2ddd; hky::locomotion::BodyTurn). The layout is schema/modifiers/CBBodyTurnModifier.yaml's:
///        the platform registers the class from that descriptor (platform/classes) and checks the sizes agree.
/// @note  Skyrim's COM carries the pelvis and the spine side by side, so it is the bone that turns: about its own place, the spine then turning
///        back over its three bones. The root stays, and with it the camera's bone.

namespace CB::feature::bodyturn {

    /// @brief A character's: where its body is between the clip and its way, and its skeleton's bones.
    struct State;

    class BodyTurnModifier : public ::hkbModifier {
    public:
        ::hkReal m_maxLegs;    ///< +0x50, deg
        ::hkReal m_maxTwist;   ///< +0x54, deg
        ::hkReal m_maxLean;    ///< +0x58, deg
        ::hkReal m_legsTime;   ///< +0x5c, seconds
        ::hkReal m_bodyTime;   ///< +0x60, seconds
        ::hkReal m_legs;       ///< +0x64, out: deg, clockwise
        ::hkReal m_twist;      ///< +0x68, out
        ::hkReal m_lean;       ///< +0x6c, out: deg, to her right
        State*   m_state;      ///< +0x70, runtime: this clone's own

        /// @brief The finish constructor: the vtable on loaded bytes; serialized members stay as loaded.
        explicit BodyTurnModifier(::hkFinishLoadedObjectFlag flag);
        BodyTurnModifier(const BodyTurnModifier& other);
        ~BodyTurnModifier() override;

        const ::hkClass* getClassType() const override;
        void             activate(const ::hkbContext& context) override;
        void             update(const ::hkbContext& context, ::hkReal timestep) override;
        /// @brief Poses the body as update left it.
        void             modify(const ::hkbContext& context, ::hkbGeneratorOutput& inOut) override;
        bool             isValid(::hkStringPtr& errorString) const override;
        ::hkbNode*       cloneNode(::hkbBehaviorGraph& rootBehavior) const override;
    };
    HKY_LAYOUT_CHECK(BodyTurnModifier, hky::layout::CBBodyTurnModifier);

}  // namespace CB::feature::bodyturn
