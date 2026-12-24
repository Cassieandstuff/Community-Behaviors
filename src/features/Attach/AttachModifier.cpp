#include "PCH.h"

#include "features/Attach/AttachModifier.h"

#include <platform/classes/ClassRegistry.h>

#include <atomic>
#include <new>

namespace CB::feature::attach {

    namespace {

        constexpr const char* kOffsetClassName   = "CBOffset";
        constexpr const char* kModifierClassName = "CBAttachModifier";

        void FinishOffset(void* object)
        {
            if (object) new (object) OffsetObject(::hkFinishLoadedObjectFlag{});
        }
        void CleanupOffset(void* object) { static_cast<OffsetObject*>(object)->~OffsetObject(); }
        const void* OffsetVtable()
        {
            alignas(OffsetObject) unsigned char scratch[sizeof(OffsetObject)] = {};
            FinishOffset(scratch);
            return *reinterpret_cast<const void* const*>(scratch);
        }

        void FinishModifier(void* object)
        {
            if (!object) return;
            const auto*             made = new (object) AttachModifier(::hkFinishLoadedObjectFlag{});
            static std::atomic<int> told{ 0 };
            /// @note Told here, where every node passes: one that is switched off never activates. An object with no name is ModifierVtable's.
            const char* name = made->m_name.cString();
            if (!name || !*name || told.fetch_add(1) >= 3) return;
            /// @warning Its offset may not be finished yet (no vtable), but its members are as loaded.
            LOG_INFO("attach: '{}' is loaded, {}, its offset {}", name, made->m_enable ? "on (it does nothing yet)" : "off",
                     made->m_offset ? std::format("{} row(s), hand {}, side {}", made->m_offset->m_rows.getSize(), static_cast<int>(made->m_offset->m_hand),
                                                  static_cast<int>(made->m_offset->m_side)) :
                                      std::string("none"));
        }
        void CleanupModifier(void* object) { static_cast<AttachModifier*>(object)->~AttachModifier(); }
        const void* ModifierVtable()
        {
            alignas(AttachModifier) unsigned char scratch[sizeof(AttachModifier)] = {};
            FinishModifier(scratch);
            return *reinterpret_cast<const void* const*>(scratch);
        }

        /// @note Registered whatever the flags: a behavior holding these classes must load.
        [[maybe_unused]] const bool s_offsetDeclared   = platform::classes::Declare({ kOffsetClassName, sizeof(OffsetObject), &FinishOffset, &CleanupOffset, &OffsetVtable });
        [[maybe_unused]] const bool s_modifierDeclared = platform::classes::Declare(
            { kModifierClassName, sizeof(AttachModifier), &FinishModifier, &CleanupModifier, &ModifierVtable });

    }  // namespace

    /// @warning The array is finish-constructed too: default-constructed, it would zero what the graph just loaded.
    OffsetObject::OffsetObject(::hkFinishLoadedObjectFlag flag) : hkReferencedObject(flag), m_rows(flag) {}

    OffsetObject::~OffsetObject() = default;

    const ::hkClass* OffsetObject::getClassType() const
    {
        static const auto* const cls = static_cast<const ::hkClass*>(platform::classes::ClassOf(kOffsetClassName));
        return cls;
    }

    hky::locomotion::Offset OffsetObject::Offset() const
    {
        hky::locomotion::Offset out;
        out.rows.reserve(static_cast<std::size_t>(m_rows.getSize()));
        for (int i = 0; i < m_rows.getSize(); ++i) out.rows.push_back({ m_rows[i](0), m_rows[i](1), m_rows[i](2) });
        out.hand  = static_cast<hky::locomotion::OffsetHand>(m_hand);
        out.fixed = m_side == 1;
        return out;
    }

    /// @note Bit 2 of m_userData: it has no modify of its own, and is passed over there.
    /// @warning The string members are finish-constructed too: default-constructed, they would zero what the graph just loaded.
    AttachModifier::AttachModifier(::hkFinishLoadedObjectFlag flag)
    :   hkbModifier(flag),
        m_attachEvent(flag),
        m_detachEvent(flag),
        m_attachedEvent(flag),
        m_lostEvent(flag)
    {
        m_userData |= 2;
        m_runtime = nullptr;
    }

    AttachModifier::AttachModifier(const AttachModifier& other)
    :   hkbModifier(other),
        m_target(other.m_target),
        m_handle(other.m_handle),
        m_path(other.m_path),
        m_offset(other.m_offset),
        m_offsetOut(nullptr),
        m_attachEvent(other.m_attachEvent),
        m_detachEvent(other.m_detachEvent),
        m_attachedEvent(other.m_attachedEvent),
        m_lostEvent(other.m_lostEvent),
        m_facing(other.m_facing),
        m_blendIn(other.m_blendIn),
        m_maxPull(other.m_maxPull),
        m_miss(0.0f),
        m_active(false),
        m_runtime(nullptr)
    {
        m_userData |= 2;
    }

    AttachModifier::~AttachModifier() = default;

    const ::hkClass* AttachModifier::getClassType() const
    {
        static const auto* const cls = static_cast<const ::hkClass*>(platform::classes::ClassOf(kModifierClassName));
        return cls;
    }

    void AttachModifier::activate(const ::hkbContext&) {}
    void AttachModifier::update(const ::hkbContext&, ::hkReal) {}
    void AttachModifier::deactivate(const ::hkbContext&) {}

    ::hkbNode* AttachModifier::cloneNode(::hkbBehaviorGraph&) const { return new AttachModifier(*this); }

}  // namespace CB::feature::attach
