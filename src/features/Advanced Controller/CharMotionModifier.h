#pragma once

#include <hky/layout/CBMotionMaterial.h>
#include <hky/layout/CBMotionMaterialGroup.h>
#include <hky/layout/CBMotionModifier.h>
#include <hky/layout/CBMotionRule.h>
#include <hky/layout/CBMotionRuleOutput.h>
#include <hky/layout/CBMotionRuleTag.h>
#include <Common/Base/hkBase.h>
#include <Behavior/Behavior/BehaviorGraph/hkbBehaviorGraph.h>
#include <Behavior/Behavior/Context/hkbContext.h>
#include <Behavior/Behavior/Modifier/hkbModifier.h>

#include <cstddef>
#include <cstring>

/// @file
/// @brief CBMotionModifier, CB's own Havok modifier: the character controller's parameters as the graph sets them. The
///        layout is schema/modifiers/CBMotionModifier.yaml's: the platform registers the class from that descriptor
///        (platform/classes) and checks the sizes agree.
/// @note  Why a modifier: Havok composes through bindings, so every parameter can be bound to a graph variable that
///        states and expressions change (an attack holding the facing, a slower turn while carrying something), with no special
///        case in code and no ini. The integrators stay code (tuning::Current reads what this publishes): the predictor
///        rolls them forward, which a graph cannot.

namespace CB::feature::controller {

    /// @brief CBMotionRuleOutput: one output a rule sets.
    struct MotionRuleOutput {
        HK_DECLARE_POD_TYPE();
        ::hkStringPtr m_output;     ///< +0x00, the rule files' name for it
        ::hkReal      m_value;      ///< +0x08
        ::hkReal      m_halflife;   ///< +0x0c, <= 0 = the rule's
    };
    HKY_LAYOUT_CHECK(MotionRuleOutput, hky::layout::CBMotionRuleOutput);

    /// @brief CBMotionRuleTag: a motion-matching tag weight a rule adds.
    struct MotionRuleTag {
        HK_DECLARE_POD_TYPE();
        ::hkStringPtr m_tag;      ///< +0x00
        ::hkReal      m_weight;   ///< +0x08
        ::hkUint32    m_pad;
    };
    HKY_LAYOUT_CHECK(MotionRuleTag, hky::layout::CBMotionRuleTag);

    /// @brief CBMotionMaterial: one row of the grip table.
    struct MotionMaterial {
        HK_DECLARE_POD_TYPE();
        ::hkStringPtr m_material;   ///< +0x00, a material or group, as a rule file's group members are named
        ::hkReal      m_grip;       ///< +0x08, its friction
        ::hkUint32    m_pad;
    };
    HKY_LAYOUT_CHECK(MotionMaterial, hky::layout::CBMotionMaterial);

    /// @brief CBMotionMaterialGroup: a named set of materials, as a rule file's `materialGroups` entry.
    /// @note  Byte copies, as MotionRule's: the clone's rows share the loaded file's strings and arrays.
    struct MotionMaterialGroup {
        HK_DECLARE_POD_TYPE();
        MotionMaterialGroup() = default;
        MotionMaterialGroup(const MotionMaterialGroup& other) { std::memcpy(static_cast<void*>(this), &other, sizeof(*this)); }
        MotionMaterialGroup& operator=(const MotionMaterialGroup& other)
        {
            std::memcpy(static_cast<void*>(this), &other, sizeof(*this));
            return *this;
        }
        ::hkStringPtr          m_name;      ///< +0x00
        ::hkArray<::hkStringPtr> m_members; ///< +0x08
    };
    HKY_LAYOUT_CHECK(MotionMaterialGroup, hky::layout::CBMotionMaterialGroup);

    /// @brief CBMotionRule: a movement rule, as the rule files state one, authored in the graph.
    /// @note  Byte copies, as the POD declaration promises: the clone's rows share the loaded file's strings and arrays.
    struct MotionRule {
        HK_DECLARE_POD_TYPE();
        MotionRule() = default;
        MotionRule(const MotionRule& other) { std::memcpy(static_cast<void*>(this), &other, sizeof(*this)); }
        MotionRule& operator=(const MotionRule& other)
        {
            std::memcpy(static_cast<void*>(this), &other, sizeof(*this));
            return *this;
        }
        ::hkStringPtr               m_id;          ///< +0x00
        ::hkStringPtr               m_condition;   ///< +0x08, Relay text; empty = always
        ::hkArray<MotionRuleOutput> m_outputs;     ///< +0x10
        ::hkArray<MotionRuleTag>    m_tags;        ///< +0x20
        ::hkInt32                   m_priority;    ///< +0x30
        ::hkReal                    m_halflife;    ///< +0x34, <= 0 = each output's default
        ::hkInt8                    m_maxGait;     ///< +0x38, 1 Walk, 2 Run, 3 Sprint; 0 = none
        ::hkBool                    m_disabled;    ///< +0x39
        ::hkUint8                   m_pad[6];
    };
    HKY_LAYOUT_CHECK(MotionRule, hky::layout::CBMotionRule);

    class MotionModifier : public ::hkbModifier {
    public:
        /// @brief The members in schema order: tuning::Fields() (the movement profile, in authoring units), then
        ///        turnRateScale and an unused slot, then tuning::Extras' (kExtraFirst on), then the intent's rules
        ///        (kIntentFirst on, hky::locomotion::IntentRules' order).
        static constexpr std::size_t kValues = 55;
        static constexpr std::size_t kControlsFirst = 28, kExtraFirst = 30, kIntentFirst = 40;

        ::hkReal                m_values[kValues];   ///< +0x50
        ::hkArray<MotionRule>   m_rules;             ///< +0x130 (after 4 bytes of padding)
        ::hkReal                m_brace;             ///< +0x140, 0-1
        ::hkArray<MotionMaterial>      m_materials;       ///< +0x148
        ::hkArray<MotionMaterialGroup> m_materialGroups;  ///< +0x158
        ::hkUint8                      m_tail[8];         ///< the schema's closing pad to 16 (size 0x170): the class itself aligns to 8

        /// @brief The finish constructor: the vtable on loaded bytes; serialized members stay as loaded.
        explicit MotionModifier(::hkFinishLoadedObjectFlag flag);
        MotionModifier(const MotionModifier& other);
        /// @brief Drops what its rows were built into (the rule document, the grip table): a later node at this address builds its own.
        ~MotionModifier() override;

        const ::hkClass* getClassType() const override;
        /// @brief Publishes the members (bindings copied in) as the actor's profile (tuning::Publish).
        /// @note  Overridden even apart from that: hkbNode's own marks the node update-free, and the graph then skips
        ///        copying bound variables into it.
        void             update(const ::hkbContext& context, ::hkReal timestep) override;
        bool             isValid(::hkStringPtr& errorString) const override;
        ::hkbNode*       cloneNode(::hkbBehaviorGraph& rootBehavior) const override;
    };
    HKY_LAYOUT_CHECK(MotionModifier, hky::layout::CBMotionModifier);
    HKY_LAYOUT_FIELD(MotionModifier, m_values, hky::layout::CBMotionModifier, accel);
    HKY_LAYOUT_FIELD(MotionModifier, m_rules, hky::layout::CBMotionModifier, rules);
    HKY_LAYOUT_FIELD(MotionModifier, m_brace, hky::layout::CBMotionModifier, brace);
    HKY_LAYOUT_FIELD(MotionModifier, m_materials, hky::layout::CBMotionModifier, materials);
    HKY_LAYOUT_FIELD(MotionModifier, m_materialGroups, hky::layout::CBMotionModifier, materialGroups);

}  // namespace CB::feature::controller
