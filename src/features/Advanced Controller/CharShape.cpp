#include "PCH.h"

#include "CharShape.h"

#include <platform/profile/Hitch.h>
#include <platform/classes/ClassRegistry.h>
#include <platform/game/Character.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <mutex>
#include <new>

namespace CB::feature::controller::shape {

    namespace {

        constexpr const char* kClassName = "CBCollisionShapeModifier";
        /// @brief Seconds an ask lasts: the modifier says it every frame it is active, and none at all once it is not.
        constexpr double kFresh = 0.25;

        double Now() { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); }

        struct State {
            std::mutex lock;
            Want       graph;
            double     graphAt = -1.0e9;
            bool       fits    = false;
            float      room    = 0.0f;
            double     grantAt = -1.0e9;
        };
        State& S()
        {
            static State s;
            return s;
        }

        float Length(float v, float most) { return std::isfinite(v) ? std::clamp(v, 0.0f, most) : 0.0f; }

        void Finish(void* object)
        {
            if (object) new (object) CollisionShapeModifier(::hkFinishLoadedObjectFlag{});
        }
        void Cleanup(void* object) { static_cast<CollisionShapeModifier*>(object)->~CollisionShapeModifier(); }
        /// @note As the exe's own type infos take it: a finish constructor run on a scratch buffer, its vtable read off.
        const void* Vtable()
        {
            alignas(CollisionShapeModifier) unsigned char scratch[sizeof(CollisionShapeModifier)] = {};
            Finish(scratch);
            return *reinterpret_cast<const void* const*>(scratch);
        }
        /// @note Registered whatever the flags: a behavior holding this class must load, and an unregistered class name loads with a null
        ///       vtable.
        [[maybe_unused]] const bool s_declared = platform::classes::Declare({ kClassName, sizeof(CollisionShapeModifier), &Finish, &Cleanup, &Vtable });

    }  // namespace

    void Ask(const RE::Actor* actor, const Want& want)
    {
        if (!actor || !actor->IsPlayerRef() || (!(want.radius > 0.0f) && !(want.height > 0.0f))) return;
        State&           s = S();
        std::scoped_lock lock(s.lock);
        s.graph   = { Length(want.radius, 100.0f), Length(want.height, 400.0f), Length(want.rate, 5000.0f) };
        s.graphAt = Now();
    }

    bool Asked(Want& out)
    {
        State&           s = S();
        std::scoped_lock lock(s.lock);
        if (Now() - s.graphAt < kFresh) return out = s.graph, true;
        return false;
    }

    void Grant(bool fits, float room)
    {
        State&           s = S();
        std::scoped_lock lock(s.lock);
        s.fits = fits, s.room = room, s.grantAt = Now();
    }

    bool Granted(bool& fits, float& room)
    {
        State&           s = S();
        std::scoped_lock lock(s.lock);
        fits = s.fits, room = s.room;
        return Now() - s.grantAt < kFresh;
    }

    CollisionShapeModifier::CollisionShapeModifier(::hkFinishLoadedObjectFlag flag) : hkbModifier(flag) { m_userData |= 2; }

    CollisionShapeModifier::CollisionShapeModifier(const CollisionShapeModifier& other)
    :   hkbModifier(other), m_radius(other.m_radius), m_height(other.m_height), m_rate(other.m_rate), m_room(other.m_room), m_fits(other.m_fits)
    {
        m_userData |= 2;
    }

    const ::hkClass* CollisionShapeModifier::getClassType() const
    {
        static const auto* const cls = static_cast<const ::hkClass*>(platform::classes::ClassOf(kClassName));
        return cls;
    }

    void CollisionShapeModifier::update(const ::hkbContext& context, ::hkReal)
    {
        CB_HITCH("CollisionShapeModifier::update");
        const RE::Actor* actor = platform::game::ActorOf(context.m_character);
        Ask(actor, { m_radius, m_height, m_rate });
        /// @note Read back after the graph's step, its output bindings copy these to their variables: no grant yet is no fit, and no room
        ///       known.
        bool  fits = false;
        float room = 0.0f;
        const bool known = actor && actor->IsPlayerRef() && Granted(fits, room);
        m_fits = known && fits;
        m_room = known ? room : 0.0f;
    }

    bool CollisionShapeModifier::isValid(::hkStringPtr&) const { return true; }

    ::hkbNode* CollisionShapeModifier::cloneNode(::hkbBehaviorGraph&) const { return new CollisionShapeModifier(*this); }

}  // namespace CB::feature::controller::shape
