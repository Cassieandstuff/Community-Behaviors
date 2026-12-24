#pragma once

#include <hky/layout/CBAttributeDrainModifier.h>
#include <Common/Base/hkBase.h>
#include <Behavior/Behavior/BehaviorGraph/hkbBehaviorGraph.h>
#include <Behavior/Behavior/Condition/hkbCondition.h>
#include <Behavior/Behavior/Context/hkbContext.h>
#include <Behavior/Behavior/Generator/hkbGeneratorOutput.h>
#include <Behavior/Behavior/Modifier/hkbModifier.h>

/// @file
/// @brief CBAttributeDrainModifier, CB's own Havok modifier: its actor spends an attribute as the clips under it ask, by a
///        float track. The layout is schema/modifiers/CBAttributeDrainModifier.yaml's: the platform registers the class
///        from that descriptor (platform/classes) and checks the sizes agree.
/// @note  Why a float track: a clip says what it costs (a real sprint drains only while a sprinting clip plays), and a
///        condition in the graph says when (in combat), where code used to decide both.
/// @note  Why it is spent at Actor_UpdateSprint and not here: graphs update on Havok's job threads, and an actor value
///        is the game thread's. The node only adds to a table; the game's own per-actor sprint update spends it.

namespace CB::feature::drain {

    class AttributeDrainModifier : public ::hkbModifier {
    public:
        /// @brief What it spends (schema enum DrainAttribute).
        enum Attribute : ::hkInt8 { kStamina = 0, kMagicka = 1, kHealth = 2 };

        ::hkbCondition* m_condition;          ///< +0x50, counted; null always holds
        ::hkStringPtr   m_slot;               ///< +0x58, the float slot's name, byte-exact
        ::hkReal        m_rate;               ///< +0x60, points per second at a track value of 1
        ::hkInt8        m_attribute;          ///< +0x64
        ::hkBool        m_fromSprint;         ///< +0x65, the track's 1 is the game's sprint cost by worn weight
        float           m_step      = 0.0f;   ///< +0x68, runtime: the last update's length, spent by the next modify
        int             m_unused    = 0;      ///< +0x6c, runtime

        /// @brief The finish constructor: the vtable on loaded bytes; serialized members stay as loaded.
        explicit AttributeDrainModifier(::hkFinishLoadedObjectFlag flag);
        AttributeDrainModifier(const AttributeDrainModifier& other);
        /// @note Retracts the node from the table: a graph torn down while the node is active destroys its clone without
        ///       deactivating it.
        ~AttributeDrainModifier() override;

        const ::hkClass* getClassType() const override;
        void             activate(const ::hkbContext& context) override;
        /// @brief Keeps the step's length for modify.
        /// @note  Overridden even apart from that: hkbNode's own marks the node update-free, and the graph then skips
        ///        copying bound variables into it.
        void             update(const ::hkbContext& context, ::hkReal timestep) override;
        /// @brief Reads the slot from the pose it wraps and adds this step's cost to the table, while the condition holds.
        void             modify(const ::hkbContext& context, ::hkbGeneratorOutput& inOut) override;
        void             deactivate(const ::hkbContext& context) override;
        bool             isValid(::hkStringPtr& errorString) const override;
        ::hkbNode*       cloneNode(::hkbBehaviorGraph& rootBehavior) const override;
    };
    HKY_LAYOUT_CHECK(AttributeDrainModifier, hky::layout::CBAttributeDrainModifier);

}  // namespace CB::feature::drain
