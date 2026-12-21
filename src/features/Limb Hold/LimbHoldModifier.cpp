#include "PCH.h"

#include "features/Limb Hold/LimbHoldModifier.h"
#include "features/Limb Hold/LimbHoldDriver.h"

#include <platform/profile/Hitch.h>
#include <platform/classes/ClassRegistry.h>

#include <algorithm>
#include <cmath>
#include <new>

namespace CB::feature::limbhold {

    namespace {

        constexpr const char* kClassName = "CBLimbHoldControlsModifier";

        void Finish(void* object)
        {
            if (object) new (object) LimbHoldControlsModifier(::hkFinishLoadedObjectFlag{});
        }
        void Cleanup(void* object) { static_cast<LimbHoldControlsModifier*>(object)->~LimbHoldControlsModifier(); }
        /// @note As the exe's own type infos take it: a finish constructor run on a scratch buffer, its vtable read off.
        const void* Vtable()
        {
            alignas(LimbHoldControlsModifier) unsigned char scratch[sizeof(LimbHoldControlsModifier)] = {};
            Finish(scratch);
            return *reinterpret_cast<const void* const*>(scratch);
        }
        /// @note Registered whatever the flags: a behavior holding this class must load, and an unregistered class name loads with a null
        ///       vtable.
        [[maybe_unused]] const bool s_declared =
            platform::classes::Declare({ kClassName, sizeof(LimbHoldControlsModifier), &Finish, &Cleanup, &Vtable });

    }  // namespace

    LimbHoldControlsModifier::LimbHoldControlsModifier(::hkFinishLoadedObjectFlag flag) : hkbModifier(flag) { m_userData |= 2; }

    LimbHoldControlsModifier::LimbHoldControlsModifier(const LimbHoldControlsModifier& other)
    :   hkbModifier(other),
        m_maxOffset(other.m_maxOffset),
        m_release(other.m_release),
        m_maxDrop(other.m_maxDrop),
        m_source(other.m_source)
    {
        m_userData |= 2;
    }

    const ::hkClass* LimbHoldControlsModifier::getClassType() const
    {
        static const auto* const cls = static_cast<const ::hkClass*>(platform::classes::ClassOf(kClassName));
        return cls;
    }

    void LimbHoldControlsModifier::update(const ::hkbContext& context, ::hkReal timestep)
    {
        CB_HITCH("LimbHoldControlsModifier::update");
        const auto within = [](float v, float most, float otherwise) { return std::isfinite(v) ? std::clamp(v, 0.0f, most) : otherwise; };
        Allow(context.m_character, { { within(m_maxOffset, 60.0f, 0.0f), within(m_release, 1.0f, 0.08f) }, within(m_maxDrop, 30.0f, 0.0f), static_cast<Source>(m_source) }, timestep);
    }

    bool LimbHoldControlsModifier::isValid(::hkStringPtr&) const { return true; }

    ::hkbNode* LimbHoldControlsModifier::cloneNode(::hkbBehaviorGraph&) const { return new LimbHoldControlsModifier(*this); }

}  // namespace CB::feature::limbhold
