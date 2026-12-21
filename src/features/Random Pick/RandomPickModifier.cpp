#include "PCH.h"

#include "features/Random Pick/RandomPickModifier.h"

#include "features/Advanced Controller/CharGraph.h"
#include "features/Advanced Controller/CharPoseSearchSchema.h"

#include <platform/profile/Hitch.h>
#include <platform/classes/ClassRegistry.h>
#include <platform/game/Character.h>

#include <algorithm>
#include <cmath>
#include <new>
#include <random>
#include <string>

namespace CB::feature::randompick {

    namespace {

        constexpr const char* kClassName = "CBRandomPickModifier";

        void Finish(void* object)
        {
            if (object) new (object) RandomPickModifier(::hkFinishLoadedObjectFlag{});
        }
        void Cleanup(void* object) { static_cast<RandomPickModifier*>(object)->~RandomPickModifier(); }
        /// @note As the exe's own type infos take it: a finish constructor run on a scratch buffer, its vtable read off.
        const void* Vtable()
        {
            alignas(RandomPickModifier) unsigned char scratch[sizeof(RandomPickModifier)] = {};
            Finish(scratch);
            return *reinterpret_cast<const void* const*>(scratch);
        }
        /// @note Registered whatever the flags: a behavior holding this class must load, and an unregistered class name loads with a null vtable.
        [[maybe_unused]] const bool s_declared = platform::classes::Declare({ kClassName, sizeof(RandomPickModifier), &Finish, &Cleanup, &Vtable });

        float Roll()
        {
            thread_local std::minstd_rand engine{ std::random_device{}() };
            return std::uniform_real_distribution<float>(0.0f, 1.0f)(engine);
        }

    }  // namespace

    /// @note Bit 2 of m_userData: it has no modify of its own, and is passed over there.
    RandomPickModifier::RandomPickModifier(::hkFinishLoadedObjectFlag flag) : hkbModifier(flag)
    {
        m_userData |= 2;
        m_state = nullptr;
    }

    RandomPickModifier::RandomPickModifier(const RandomPickModifier& other)
    :   hkbModifier(other),
        m_condition(other.m_condition),
        m_count(other.m_count),
        m_leastWait(other.m_leastWait),
        m_mostWait(other.m_mostWait),
        m_playing(false),
        m_active(false),
        m_pick(0),
        m_state(nullptr)
    {
        m_userData |= 2;
        if (m_condition) m_condition->addReference();
    }

    RandomPickModifier::~RandomPickModifier()
    {
        if (m_condition && m_cloneState == CLONE_STATE_CLONE) m_condition->removeReference();
        delete m_state;
    }

    const ::hkClass* RandomPickModifier::getClassType() const
    {
        static const auto* const cls = static_cast<const ::hkClass*>(platform::classes::ClassOf(kClassName));
        return cls;
    }

    void RandomPickModifier::update(const ::hkbContext& context, ::hkReal timestep)
    {
        CB_HITCH("RandomPickModifier::update");
        if (!m_state) m_state = new hky::locomotion::RandomPick;
        const auto seconds = [](float v) { return std::isfinite(v) ? std::clamp(v, 0.0f, 3600.0f) : 0.0f; };
        m_state->Step(!m_condition || m_condition->isTrue(context), m_playing, { m_count, seconds(m_leastWait), seconds(m_mostWait) }, timestep, &Roll);
        if (m_state->Active() == static_cast<bool>(m_active)) return;
        m_active = m_state->Active(), m_pick = m_state->Pick();
        /// @note CB's class registration states no output role, so Havok copies no member back. The pick first: what selects by it starts with `active`.
        RE::Actor* actor = platform::game::ActorOf(context.m_character);
        if (!actor) return;
        namespace ch = CB::feature::controller;
        if (const std::string v = ch::motion::BoundVariable(context, *this, "pick"); !v.empty()) ch::SetGraphInt(actor, v, m_pick);
        if (const std::string v = ch::motion::BoundVariable(context, *this, "active"); !v.empty()) ch::SetGraphBool(actor, v, m_active);
        if (actor->IsPlayerRef() && m_active) LOG_INFO("random pick: '{}' asks for {} of {}", m_name.cString() ? m_name.cString() : "", static_cast<int>(m_pick), static_cast<int>(m_count));
    }

    bool RandomPickModifier::isValid(::hkStringPtr&) const { return true; }

    ::hkbNode* RandomPickModifier::cloneNode(::hkbBehaviorGraph&) const { return new RandomPickModifier(*this); }

}  // namespace CB::feature::randompick
