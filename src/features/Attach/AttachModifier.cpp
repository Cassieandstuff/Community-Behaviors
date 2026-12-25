#include "PCH.h"

#include "features/Attach/AttachModifier.h"

#include "features/Advanced Controller/CharGraph.h"
#include "features/Advanced Controller/CharPoseSearchSchema.h"
#include "features/Path/PathObject.h"
#include "features/Path/PathWalk.h"
#include "features/Warp/WarpModifier.h"

#include <platform/classes/ClassRegistry.h>
#include <platform/game/Character.h>

#include <Behavior/Behavior/BehaviorGraph/hkbBehaviorGraph.h>
#include <Behavior/Behavior/BehaviorGraph/hkbBehaviorGraphData.h>
#include <Behavior/Behavior/BehaviorGraph/hkbBehaviorGraphStringData.h>
#include <Behavior/Behavior/Character/hkbCharacter.h>
#include <Behavior/Behavior/Event/hkbEvent.h>

#include <PluginLogger.h>

#include <atomic>
#include <cmath>
#include <format>
#include <new>
#include <string>
#include <string_view>
#include <utility>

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
            LOG_INFO("attach: '{}' is loaded, {}, its offset {}", name, made->m_enable ? "on" : "off",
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

        namespace walk = CB::feature::path::walk;

        const char* Text(const ::hkStringPtr& s) { return s.cString() ? s.cString() : ""; }

        /// @brief One attachment's.
        struct Runtime {
            bool          asked = false;   ///< the attach event was heard: pinned at the next update, when the bound members are copied
            std::uint32_t turn  = 0;       ///< what holds her (walk::Pin), 0 nothing
            int           gave  = 0;       ///< times the offset was written since its variable last had it
            bool          shown = false;   ///< the outputs say it is pinned
        };

        /// @brief The name of the event `id` in the graph `context`'s node is in.
        std::string_view NameOf(const ::hkbContext& context, int id)
        {
            const ::hkbBehaviorGraph* graph = context.m_behavior ? context.m_behavior : (context.m_character ? context.m_character->m_behaviorGraph.val() : nullptr);
            const ::hkbBehaviorGraphData*       data  = graph ? graph->m_data.val() : nullptr;
            const ::hkbBehaviorGraphStringData* names = data ? data->m_stringData.val() : nullptr;
            if (!names || id < 0 || id >= names->m_eventNames.getSize()) return {};
            const char* name = names->m_eventNames[id].cString();
            return name ? name : "";
        }

    }  // namespace

    /// @warning The array is finish-constructed too: default-constructed, it would zero what the graph just loaded.
    OffsetObject::OffsetObject(::hkFinishLoadedObjectFlag flag) : hkReferencedObject(flag), m_rows(flag) {}

    OffsetObject::~OffsetObject() = default;

    const ::hkClass* OffsetObject::getClassType() const
    {
        static const auto* const cls = static_cast<const ::hkClass*>(platform::classes::ClassOf(kOffsetClassName));
        return cls;
    }

    const OffsetObject* AsOffset(const ::hkReferencedObject* object)
    {
        return object && object->getClassType() == static_cast<const ::hkClass*>(platform::classes::ClassOf(kOffsetClassName)) ? static_cast<const OffsetObject*>(object) : nullptr;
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

    AttachModifier::~AttachModifier()
    {
        auto* rt = static_cast<Runtime*>(m_runtime);
        if (rt && rt->turn) walk::Let(rt->turn);
        delete rt;
    }

    const ::hkClass* AttachModifier::getClassType() const
    {
        static const auto* const cls = static_cast<const ::hkClass*>(platform::classes::ClassOf(kModifierClassName));
        return cls;
    }

    void AttachModifier::activate(const ::hkbContext&)
    {
        if (!m_runtime) m_runtime = new Runtime;
        if (!*Text(m_attachEvent)) static_cast<Runtime*>(m_runtime)->asked = true;
    }

    void AttachModifier::handleEvent(const ::hkbContext& context, const ::hkbEvent e)
    {
        auto* rt = static_cast<Runtime*>(m_runtime);
        if (!rt) return;
        const std::string_view name = NameOf(context, e.getId());
        if (name.empty()) return;
        if (name == Text(m_attachEvent)) rt->asked = true;
        /// @note Let go in the same breath as it was asked for: whoever wanted it is done already, and attachedEvent must not start anything.
        else if (name == Text(m_detachEvent)) {
            rt->asked = false;
            if (rt->turn) walk::Let(std::exchange(rt->turn, 0u));
        }
    }

    void AttachModifier::update(const ::hkbContext& context, ::hkReal)
    {
        namespace ch = CB::feature::controller;
        /// @brief Writes of the offset that do not show in the variable, after which it is left alone.
        constexpr int kGives = 8;
        if (!m_runtime) m_runtime = new Runtime;
        auto* rt = static_cast<Runtime*>(m_runtime);
        /// @note The binding copies the variable into offsetOut, so it says whether the variable still has it: a graph that starts again has lost it.
        if (m_offsetOut == m_offset) rt->gave = 0;
        else if (m_offset && rt->gave < kGives) {
            ++rt->gave;
            const std::string v     = ch::motion::BoundVariable(context, *this, "offsetOut");
            const bool        given = !v.empty() && path::Put(context, v, m_offset);
            static std::atomic<int> lines{ 0 };
            if (lines.fetch_add(1) < 6) {
                if (given) LOG_INFO("attach: '{}' gives its offset, {} row(s), to '{}'", Text(m_name), m_offset->m_rows.getSize(), v);
                else LOG_WARN("attach: '{}' has nowhere to give its offset: offsetOut is bound to {}", Text(m_name), v.empty() ? std::string("nothing") : "'" + v + "', no POINTER variable");
            }
        }
        /// @note Every character's graph has these nodes, and nearly all of them hold nobody.
        if (!rt->asked && !rt->turn && !rt->shown) return;
        RE::Actor* actor = platform::game::ActorOf(context.m_character);
        if (!actor) return;

        static std::atomic<int> told{ 0 };
        const auto              lose = [&](const char* why) {
            if (rt->turn) walk::Let(std::exchange(rt->turn, 0u));
            if (told.fetch_add(1) < 200) LOG_INFO("attach: '{}' lets {} go: {}", Text(m_name), actor->GetName(), why);
            CB::feature::warp::RaiseEvent(context, Text(m_lostEvent));
        };
        const hky::physics::Vec3 at{ m_target(0), m_target(1), m_target(2) };
        if (std::exchange(rt->asked, false)) {
            if (!actor->IsPlayerRef()) lose("it holds only the player");
            else if (const std::uint32_t turn = walk::Pin(*actor, at)) {
                rt->turn = turn;
                if (told.fetch_add(1) < 200) LOG_INFO("attach: '{}' holds her for ({:.0f}, {:.0f}, {:.0f}), raises '{}'", Text(m_name), at.x, at.y, at.z, Text(m_attachedEvent));
                CB::feature::warp::RaiseEvent(context, Text(m_attachedEvent));
            /// @note Nothing is lost then: the arrival it heard of was one she has been sent on from since.
            } else if (told.fetch_add(1) < 200) LOG_INFO("attach: '{}' does not hold her: she is on her way elsewhere, or was let go", Text(m_name));
        }
        float miss = 0.0f;
        if (rt->turn) {
            const walk::Now now = walk::State();
            if (now.turn != rt->turn) rt->turn = 0;
            else if (now.broke) lose("her stick broke it off");
            else {
                const RE::NiPoint3 feet = actor->GetPosition();
                miss                    = std::hypot(now.to.feet.x - feet.x, now.to.feet.y - feet.y);
                if (m_maxPull > 0.0f && miss > m_maxPull) lose("it is too far from her");
            }
        }
        m_miss = miss, m_active = rt->shown = rt->turn != 0;
        if (const std::string v = ch::motion::BoundVariable(context, *this, "miss"); !v.empty()) ch::SetGraphFloat(actor, v, m_miss);
        if (const std::string v = ch::motion::BoundVariable(context, *this, "active"); !v.empty()) ch::SetGraphBool(actor, v, m_active);
    }

    void AttachModifier::deactivate(const ::hkbContext&)
    {
        m_active = false;
        auto* rt = static_cast<Runtime*>(m_runtime);
        if (!rt) return;
        if (rt->turn) walk::Let(std::exchange(rt->turn, 0u));
        rt->asked = rt->shown = false, rt->gave = 0;
    }

    ::hkbNode* AttachModifier::cloneNode(::hkbBehaviorGraph&) const { return new AttachModifier(*this); }

}  // namespace CB::feature::attach
