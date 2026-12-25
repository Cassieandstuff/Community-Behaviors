#include "PCH.h"

#include "features/Float Tracks/FloatTrackBindingModifier.h"

#include "features/Advanced Controller/CharGraph.h"
#include "features/Advanced Controller/CharPoseSearchSchema.h"

#include <platform/anim/FloatSlotValue.h>
#include <platform/classes/ClassRegistry.h>
#include <platform/game/Character.h>
#include <platform/profile/Hitch.h>

#include <Animation/Animation/Rig/hkaSkeleton.h>
#include <Behavior/Behavior/Character/hkbCharacter.h>
#include <Behavior/Behavior/Character/hkbCharacterSetup.h>

#include <algorithm>
#include <cmath>
#include <new>
#include <optional>
#include <string>
#include <string_view>

namespace CB::feature::floattracks {

    namespace {

        constexpr const char* kClassName = "CBFloatTrackBindingModifier";

        void Finish(void* object)
        {
            if (object) new (object) FloatTrackBindingModifier(::hkFinishLoadedObjectFlag{});
        }
        void Cleanup(void* object) { static_cast<FloatTrackBindingModifier*>(object)->~FloatTrackBindingModifier(); }
        /// @note As the exe's own type infos take it: a finish constructor run on a scratch buffer, its vtable read off.
        const void* Vtable()
        {
            alignas(FloatTrackBindingModifier) unsigned char scratch[sizeof(FloatTrackBindingModifier)] = {};
            Finish(scratch);
            return *reinterpret_cast<const void* const*>(scratch);
        }
        /// @note Registered whatever the flags: a behavior holding this class must load, and an unregistered class name loads with a null vtable.
        [[maybe_unused]] const bool s_declared =
            platform::classes::Declare({ kClassName, sizeof(FloatTrackBindingModifier), &Finish, &Cleanup, &Vtable });

        /// @note By name every frame, as the float slot reader does: a skeleton can be swapped, and a slot list is short.
        int SlotIndex(const ::hkbCharacter* character, std::string_view name)
        {
            const ::hkbCharacterSetup* setup    = character ? character->m_setup : nullptr;
            const ::hkaSkeleton*       skeleton = setup ? setup->m_animationSkeleton.val() : nullptr;
            if (!skeleton || name.empty()) return -1;
            for (int i = 0; i < skeleton->m_floatSlots.getSize(); ++i) {
                const char* slot = skeleton->m_floatSlots[i].cString();
                if (slot && name == slot) return i;
            }
            return -1;
        }

        /// @return the slot's blended value, or nothing when it is unwritten, the float track is off or the skeleton lacks it.
        std::optional<float> Read(const ::hkbContext& context, ::hkbGeneratorOutput& out, const char* slot)
        {
            if (!slot || !*slot || !out.m_tracks || !out.isValid(::hkbGeneratorOutput::TRACK_FLOAT_SLOTS)) return std::nullopt;
            const int index = SlotIndex(context.m_character, slot);
            if (index < 0) return std::nullopt;
            const auto& header = out.getTrackHeader(::hkbGeneratorOutput::TRACK_FLOAT_SLOTS);
            return platform::anim::SlotValue(static_cast<const float*>(out.getTrackData(::hkbGeneratorOutput::TRACK_FLOAT_SLOTS)), header.m_numData,
                                             header.m_onFraction, index);
        }

    }  // namespace

    /// @brief hkbNode::m_userData's bit for a modifier without a modify of its own: hkbModifier::callModify passes over one that has it.
    static constexpr ::hkUlong kNoModify = 2;

    FloatTrackBindingModifier::FloatTrackBindingModifier(::hkFinishLoadedObjectFlag flag) : hkbModifier(flag), m_slot(flag)
    {
        m_userData &= ~kNoModify;
        m_in   = 1.0f;
        m_step = 0.0f;
    }

    FloatTrackBindingModifier::FloatTrackBindingModifier(const FloatTrackBindingModifier& other)
    :   hkbModifier(other),
        m_slot(other.m_slot),
        m_unsetValue(other.m_unsetValue),
        m_fadeIn(other.m_fadeIn),
        m_value(other.m_unsetValue)
    {
        m_userData &= ~kNoModify;
    }

    const ::hkClass* FloatTrackBindingModifier::getClassType() const
    {
        static const auto* const cls = static_cast<const ::hkClass*>(platform::classes::ClassOf(kClassName));
        return cls;
    }

    /// @note A slot already written when the node comes in fades in too: the node's coming in is when it is first seen.
    void FloatTrackBindingModifier::activate(const ::hkbContext&)
    {
        m_in   = 0.0f;
        m_step = 0.0f;
    }

    void FloatTrackBindingModifier::update(const ::hkbContext&, ::hkReal timestep)
    {
        m_step = std::isfinite(timestep) && timestep > 0.0f ? timestep : 0.0f;
    }

    void FloatTrackBindingModifier::modify(const ::hkbContext& context, ::hkbGeneratorOutput& inOut)
    {
        CB_HITCH("FloatTrackBindingModifier::modify");
        const float dt    = m_step;
        m_step            = 0.0f;
        const float unset = std::isfinite(m_unsetValue) ? m_unsetValue : 0.0f;
        float       now   = unset;
        if (const auto slot = Read(context, inOut, m_slot.cString())) {
            const float fade = std::isfinite(m_fadeIn) && m_fadeIn > 0.0f ? dt / m_fadeIn : 1.0f;
            m_in             = std::clamp(m_in + fade, 0.0f, 1.0f);
            now              = unset + (*slot - unset) * m_in;
        } else {
            m_in = 0.0f;
        }
        if (now == m_value) return;
        m_value = now;
        /// @note CB's class registration states no output role, so Havok copies no member back.
        RE::Actor* actor = platform::game::ActorOf(context.m_character);
        if (!actor) return;
        namespace ch = CB::feature::controller;
        if (const std::string v = ch::motion::BoundVariable(context, *this, "value"); !v.empty()) ch::SetGraphFloat(actor, v, m_value);
    }

    bool FloatTrackBindingModifier::isValid(::hkStringPtr&) const { return true; }

    ::hkbNode* FloatTrackBindingModifier::cloneNode(::hkbBehaviorGraph&) const { return new FloatTrackBindingModifier(*this); }

}  // namespace CB::feature::floattracks
