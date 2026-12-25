#pragma once

#include <hky/layout/CBAttachModifier.h>
#include <hky/layout/CBOffset.h>
#include <hky/locomotion/Pickup.h>

#include <Common/Base/hkBase.h>
#include <Behavior/Behavior/Context/hkbContext.h>
#include <Behavior/Behavior/Modifier/hkbModifier.h>

class hkbHandle;

/// @file
/// @brief CBOffset, CB's own Havok object for how a body stands for a place, and CBAttachModifier, which pins a body to one and gives its offset
///        to a CBPathModifier. Layouts are schema/arrays/CBOffset.yaml's and schema/modifiers/CBAttachModifier.yaml's: the platform registers
///        both classes from those descriptors (platform/classes) and checks the sizes agree.
/// @note  It gives its offset from its first update on, whatever is bound: CB writes the object into the variable itself, since its class
///        registration states no output role.
/// @note  Pinned to `target`, a place that stands still, she is held as CBPathModifier's `walk` left her: no stick, turned to it (path::walk::Pin),
///        and her hand makes up the last few units, so blendIn has nothing to close. `handle` and `path` are loaded and not read yet: a place that
///        moves (hky::locomotion::AttachPin).
/// @note  Hers only: anyone else's attachment is lost at once.

namespace CB::feature::path {
    class PathObject;
}

namespace CB::feature::attach {

    class OffsetObject : public ::hkReferencedObject {
    public:
        ::hkArray<::hkVector4> m_rows;   ///< +0x10: x the place over the feet, y how far ahead of them, z how far to the hand's side
        ::hkInt8               m_hand;   ///< +0x20, hky::locomotion::OffsetHand
        ::hkInt8               m_side;   ///< +0x21, 0 any, 1 fixed

        /// @brief The finish constructor: the vtable on loaded bytes; serialized members stay as loaded.
        explicit OffsetObject(::hkFinishLoadedObjectFlag flag);
        ~OffsetObject() override;
        const ::hkClass* getClassType() const override;

        /// @brief The game-free offset.
        hky::locomotion::Offset Offset() const;
    };
    HKY_LAYOUT_CHECK(OffsetObject, hky::layout::CBOffset);

    /// @brief `object` when it is a CBOffset, else null: a member is only as good as Havok's copy of the variable it is bound to.
    const OffsetObject* AsOffset(const ::hkReferencedObject* object);

    class AttachModifier : public ::hkbModifier {
    public:
        ::hkVector4       m_target;          ///< +0x50
        ::hkbHandle*      m_handle;          ///< +0x60
        path::PathObject* m_path;            ///< +0x68
        OffsetObject*     m_offset;          ///< +0x70, the node's own or bound
        OffsetObject*     m_offsetOut;       ///< +0x78, out: bound to a POINTER variable
        ::hkStringPtr     m_attachEvent;     ///< +0x80
        ::hkStringPtr     m_detachEvent;     ///< +0x88
        ::hkStringPtr     m_attachedEvent;   ///< +0x90
        ::hkStringPtr     m_lostEvent;       ///< +0x98
        ::hkReal          m_facing;          ///< +0xa0
        ::hkReal          m_blendIn;         ///< +0xa4
        ::hkReal          m_maxPull;         ///< +0xa8
        ::hkReal          m_miss;            ///< +0xac, out
        ::hkBool          m_active;          ///< +0xb0, out
        void*             m_runtime;         ///< +0xb8, runtime (not serialized)

        explicit AttachModifier(::hkFinishLoadedObjectFlag flag);
        AttachModifier(const AttachModifier& other);
        ~AttachModifier() override;
        const ::hkClass* getClassType() const override;
        void             activate(const ::hkbContext& context) override;
        void             handleEvent(const ::hkbContext& context, const ::hkbEvent e) override;
        void             update(const ::hkbContext& context, ::hkReal timestep) override;
        void             deactivate(const ::hkbContext& context) override;
        ::hkbNode*       cloneNode(::hkbBehaviorGraph& rootBehavior) const override;
    };
    HKY_LAYOUT_CHECK(AttachModifier, hky::layout::CBAttachModifier);

}  // namespace CB::feature::attach
