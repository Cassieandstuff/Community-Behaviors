#include "PCH.h"

#include "features/Fade/FadeModifier.h"

#include "features/Advanced Controller/CharGraph.h"
#include "features/Advanced Controller/CharPoseSearchSchema.h"

#include <platform/profile/Hitch.h>
#include <platform/classes/ClassRegistry.h>
#include <platform/game/Character.h>

#include <algorithm>
#include <cmath>
#include <new>
#include <string>

namespace CB::feature::fade {

    namespace {

        constexpr const char* kClassName = "CBFadeModifier";
        /// @brief Most there is of a layer. @note At 1 a parametric blender lets go of its other child: the bones the mask leaves out would have no pose.
        constexpr float kMost = 0.995f;

        void Finish(void* object)
        {
            if (object) new (object) FadeModifier(::hkFinishLoadedObjectFlag{});
        }
        void Cleanup(void* object) { static_cast<FadeModifier*>(object)->~FadeModifier(); }
        /// @note As the exe's own type infos take it: a finish constructor run on a scratch buffer, its vtable read off.
        const void* Vtable()
        {
            alignas(FadeModifier) unsigned char scratch[sizeof(FadeModifier)] = {};
            Finish(scratch);
            return *reinterpret_cast<const void* const*>(scratch);
        }
        /// @note Registered whatever the flags: a behavior holding this class must load, and an unregistered class name loads with a null vtable.
        [[maybe_unused]] const bool s_declared = platform::classes::Declare({ kClassName, sizeof(FadeModifier), &Finish, &Cleanup, &Vtable });

    }  // namespace

    /// @note Bit 2 of m_userData: it has no modify of its own, and is passed over there.
    FadeModifier::FadeModifier(::hkFinishLoadedObjectFlag flag) : hkbModifier(flag)
    {
        m_userData |= 2;
        m_along = 0.0f;
    }

    FadeModifier::FadeModifier(const FadeModifier& other)
    :   hkbModifier(other),
        m_condition(other.m_condition),
        m_riseTime(other.m_riseTime),
        m_fallTime(other.m_fallTime),
        m_most(other.m_most),
        m_weight(0.0f),
        m_along(0.0f)
    {
        m_userData |= 2;
        if (m_condition) m_condition->addReference();
    }

    FadeModifier::~FadeModifier()
    {
        if (m_condition && m_cloneState == CLONE_STATE_CLONE) m_condition->removeReference();
    }

    const ::hkClass* FadeModifier::getClassType() const
    {
        static const auto* const cls = static_cast<const ::hkClass*>(platform::classes::ClassOf(kClassName));
        return cls;
    }

    void FadeModifier::update(const ::hkbContext& context, ::hkReal timestep)
    {
        CB_HITCH("FadeModifier::update");
        const bool  in   = !m_condition || m_condition->isTrue(context);
        const float time = in ? m_riseTime : m_fallTime;
        const float by   = std::isfinite(time) && time > 0.0f ? timestep / time : 1.0f;
        m_along          = std::clamp(m_along + (in ? by : -by), 0.0f, 1.0f);
        const float most = std::isfinite(m_most) ? std::clamp(m_most, 0.0f, kMost) : 0.0f;
        const float now  = most * m_along * m_along * (3.0f - 2.0f * m_along);
        if (now == m_weight) return;
        const bool shows = now > 0.0f, showed = m_weight > 0.0f;
        m_weight         = now;
        /// @note CB's class registration states no output role, so Havok copies no member back.
        RE::Actor* actor = platform::game::ActorOf(context.m_character);
        if (!actor) return;
        namespace ch = CB::feature::controller;
        if (const std::string v = ch::motion::BoundVariable(context, *this, "weight"); !v.empty()) ch::SetGraphFloat(actor, v, m_weight);
        if (actor->IsPlayerRef() && shows != showed) LOG_INFO("fade: '{}' {}", m_name.cString() ? m_name.cString() : "", shows ? "comes in" : "is out");
    }

    bool FadeModifier::isValid(::hkStringPtr&) const { return true; }

    ::hkbNode* FadeModifier::cloneNode(::hkbBehaviorGraph&) const { return new FadeModifier(*this); }

}  // namespace CB::feature::fade
