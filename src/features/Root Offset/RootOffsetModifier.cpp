#include "PCH.h"

#include "features/Root Offset/RootOffsetModifier.h"
#include "features/Root Offset/RootOffsetDriver.h"

#include <platform/profile/Hitch.h>
#include <platform/classes/ClassRegistry.h>

#include <algorithm>
#include <cmath>
#include <new>

namespace CB::feature::rootoffset {

    namespace {

        constexpr const char* kClassName = "CBRootOffsetControlsModifier";

        void Finish(void* object)
        {
            if (object) new (object) RootOffsetControlsModifier(::hkFinishLoadedObjectFlag{});
        }
        void Cleanup(void* object) { static_cast<RootOffsetControlsModifier*>(object)->~RootOffsetControlsModifier(); }
        /// @note As the exe's own type infos take it: a finish constructor run on a scratch buffer, its vtable read off.
        const void* Vtable()
        {
            alignas(RootOffsetControlsModifier) unsigned char scratch[sizeof(RootOffsetControlsModifier)] = {};
            Finish(scratch);
            return *reinterpret_cast<const void* const*>(scratch);
        }
        /// @note Registered whatever the flags: a behavior holding this class must load, and an unregistered class name loads with a null
        ///       vtable.
        [[maybe_unused]] const bool s_declared =
            platform::classes::Declare({ kClassName, sizeof(RootOffsetControlsModifier), &Finish, &Cleanup, &Vtable });

    }  // namespace

    RootOffsetControlsModifier::RootOffsetControlsModifier(::hkFinishLoadedObjectFlag flag) : hkbModifier(flag) { m_userData |= 2; }

    RootOffsetControlsModifier::RootOffsetControlsModifier(const RootOffsetControlsModifier& other)
    :   hkbModifier(other),
        m_maxOffset(other.m_maxOffset),
        m_part(other.m_part),
        m_mode(other.m_mode),
        m_source(other.m_source)
    {
        m_userData |= 2;
    }

    const ::hkClass* RootOffsetControlsModifier::getClassType() const
    {
        static const auto* const cls = static_cast<const ::hkClass*>(platform::classes::ClassOf(kClassName));
        return cls;
    }

    void RootOffsetControlsModifier::update(const ::hkbContext& context, ::hkReal timestep)
    {
        CB_HITCH("RootOffsetControlsModifier::update");
        const bool  turn = m_part == static_cast<::hkInt8>(Part::Turn);
        const float most = std::isfinite(m_maxOffset) ? std::clamp(m_maxOffset, 0.0f, turn ? 180.0f : 200.0f) : 0.0f;
        hky::locomotion::RootOffsetLimit limit{ turn ? most * 0.017453292f : most, m_mode == 1   ? hky::locomotion::RootOffsetMode::Hold
                                                                                  : m_mode == 2 ? hky::locomotion::RootOffsetMode::Release
                                                                                                : hky::locomotion::RootOffsetMode::Follow };
        Allow(context.m_character, turn ? Part::Turn : Part::Place, limit, static_cast<Source>(m_source), timestep);
    }

    bool RootOffsetControlsModifier::isValid(::hkStringPtr&) const { return true; }

    ::hkbNode* RootOffsetControlsModifier::cloneNode(::hkbBehaviorGraph&) const { return new RootOffsetControlsModifier(*this); }

}  // namespace CB::feature::rootoffset
