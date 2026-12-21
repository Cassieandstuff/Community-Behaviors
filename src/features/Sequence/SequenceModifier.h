#pragma once

#include <hky/layout/CBSequenceField.h>
#include <hky/layout/CBSequenceKind.h>
#include <hky/layout/CBSequenceModifier.h>
#include <hky/locomotion/Sequence.h>

#include <Common/Base/hkBase.h>
#include <Behavior/Behavior/BehaviorGraph/hkbBehaviorGraph.h>
#include <Behavior/Behavior/Context/hkbContext.h>
#include <Behavior/Behavior/Event/hkbEvent.h>
#include <Behavior/Behavior/Modifier/hkbModifier.h>

#include <string_view>

/// @file
/// @brief CBSequenceModifier, CB's own Havok modifier: the receiving end of a sequence and its player (traversal-cell-build.md 8c-3;
///        hky::locomotion::SequencePlayer does the playing). The layout is schema/modifiers/CBSequenceModifier.yaml's: the platform
///        registers the class from that descriptor (platform/classes) and checks the sizes agree.
/// @note  The sender's side is Send and Listening: any thread may call them.

namespace CB::feature::sequence {

    /// @brief CBSequenceKind: a step kind and the event it raises.
    struct SequenceKind {
        ::hkStringPtr m_kind;    ///< +0x00
        ::hkStringPtr m_event;   ///< +0x08
    };
    HKY_LAYOUT_CHECK(SequenceKind, hky::layout::CBSequenceKind);

    /// @brief CBSequenceField: a step's field and the variable that takes it.
    struct SequenceField {
        ::hkStringPtr m_field;      ///< +0x00
        ::hkStringPtr m_variable;   ///< +0x08
    };
    HKY_LAYOUT_CHECK(SequenceField, hky::layout::CBSequenceField);

    class SequenceModifier : public ::hkbModifier {
    public:
        ::hkStringPtr           m_channel;     ///< +0x50
        ::hkArray<SequenceKind>  m_kinds;      ///< +0x58
        ::hkArray<SequenceField> m_fields;     ///< +0x68
        ::hkStringPtr           m_doneEvent;   ///< +0x78
        ::hkStringPtr           m_failEvent;   ///< +0x80
        ::hkInt8                m_clock;       ///< +0x88, SequenceClock
        ::hkInt32               m_step;        ///< +0x8c, out
        ::hkInt32               m_steps;       ///< +0x90, out
        ::hkBool                m_active;      ///< +0x94, out
        void*                   m_runtime;     ///< +0x98, runtime: the player and the events heard (not serialized)

        /// @brief The finish constructor: the vtable on loaded bytes; serialized members stay as loaded.
        explicit SequenceModifier(::hkFinishLoadedObjectFlag flag);
        SequenceModifier(const SequenceModifier& other);
        ~SequenceModifier() override;
        const ::hkClass* getClassType() const override;
        void             activate(const ::hkbContext& context) override;
        void             update(const ::hkbContext& context, ::hkReal timestep) override;
        void             handleEvent(const ::hkbContext& context, const ::hkbEvent e) override;
        void             deactivate(const ::hkbContext& context) override;
        bool             isValid(::hkStringPtr& errorString) const override;
        ::hkbNode*       cloneNode(::hkbBehaviorGraph& rootBehavior) const override;
    };
    HKY_LAYOUT_CHECK(SequenceModifier, hky::layout::CBSequenceModifier);

    /// @brief Posts `packet` to `actor` on `channel`; its reply comes on the graph's thread. A packet no one takes is told so
    ///        ("not taken") when another is posted over it.
    void Send(const RE::Actor* actor, std::string_view channel, hky::locomotion::SeqPacket packet);
    /// @return whether `actor`'s graph listens on `channel` for `kind` (empty: anything) now
    bool Listening(const RE::Actor* actor, std::string_view channel, std::string_view kind = {});

}  // namespace CB::feature::sequence
