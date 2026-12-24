#include "PCH.h"

#include <platform/game/Render.h>
#include <platform/hooks/Override.h>
#include <platform/physics/GameGraph.h>

#include <Common/Base/hkBase.h>
#include <Common/Base/Math/Matrix/hkTransform.h>
#include <Common/Base/Math/Vector/hkVector4.h>
#include <Behavior/Behavior/Context/hkbContext.h>
#include <Behavior/Behavior/Modifier/SenseHandle/hkbSenseHandleModifier.h>
#include <Behavior/Behavior/Utils/hkbHandle.h>
#include <Behavior/Behavior/Utils/hkbHandleUtils.h>

#include <chrono>

/// @file
/// @brief Havok's handle modifiers in the behavior graph's units. The graph's world is game units; the physics world
///        is Havok units (bhkWorld's scale, 0.0142875). Bethesda converts by hand wherever its own code meets physics
///        (foot IK's raycast multiplies by the scale), but never used the handle modifiers, so nothing converts for
///        them: sensing asked the physics world about a game-unit point, and a handle on a body came back in Havok units.
/// @note  Two seams, every graph-facing value in game units:
///        - hkbSenseHandleModifier::senseInRigidBodies (the rigid body modes, 0-5): the sensor position and the distance
///          window in, m_distanceOut back out. The world query and the local frame search inside stay Havok's.
///        - hkbHandleUtils::getWorldFromHandle / getExtrapolatedWorldFromHandle: a body handle's translation out. Its
///          frames stay in body space, in Havok units, as Havok expects. A bone handle is already game units.
/// @note  Vanilla never runs these modifiers, so the conversion changes nothing it does. The scale is read from
///        bhkWorld's global, not a literal, so it follows anything that changes it.
/// @note  A ragdoll-bone sensor (an animation bone not set, a ragdoll bone set) is built from the body's motion, so its
///        position is Havok units already and is not scaled; its m_sensorLocalOffset is in Havok units too. Verified in
///        the exe (computeSensorPosWS, AE 1.6.1170 0x140afd890), not run in game.

namespace CB::feature {

    namespace {

        using SenseInRigidBodies = platform::hooks::Override<&::hkbSenseHandleModifier::senseInRigidBodies>;
        using WorldFromHandle    = platform::hooks::Override<&::hkbHandleUtils::getWorldFromHandle>;
        using Extrapolated       = platform::hooks::Override<&::hkbHandleUtils::getExtrapolatedWorldFromHandle>;

        /// @brief Game units to Havok units.
        float ToHavok() { return RE::bhkWorld::GetWorldScale(); }
        /// @brief Havok units to game units.
        float ToGame() { return RE::bhkWorld::GetWorldScaleInverse(); }

        /// @note senseInRigidBodies writes m_distanceOut only when it finds a handle, so the sentinel tells a new distance
        ///       (Havok units, converted) from last frame's (already game units, restored).
        void OnSenseInRigidBodies(SenseInRigidBodies::Next next, ::hkbSenseHandleModifier* self, const ::hkVector4& sensorPosWS,
                                  ::hkReal minDistance, ::hkReal maxDistance, const ::hkbContext& context)
        {
            const float toHavok        = ToHavok();
            const bool  ragdollSensor  = self->m_sensorAnimationBoneIndex < 0 && self->m_sensorRagdollBoneIndex >= 0;
            alignas(16) ::hkVector4 at = sensorPosWS;
            if (!ragdollSensor) at.mul4(::hkSimdReal(toHavok));

            const ::hkReal before = self->m_distanceOut;
            self->m_distanceOut   = -1.0f;
            next(self, at, minDistance * toHavok, maxDistance * toHavok, context);
            self->m_distanceOut = self->m_distanceOut >= 0.0f ? self->m_distanceOut * ToGame() : before;
        }

        void OnWorldFromHandle(WorldFromHandle::Next next, const ::hkbHandle& handle, ::hkTransform& worldFromHandle,
                               const ::hkQsTransform* worldFromModel, const ::hkQsTransform* poseLocal, int numPoseLocal)
        {
            next(handle, worldFromHandle, worldFromModel, poseLocal, numPoseLocal);
            if (handle.m_rigidBody) worldFromHandle.getTranslation().mul4(::hkSimdReal(ToGame()));
        }

        /// @note Only a body handle is extrapolated (the evaluate modifier asks it when the handle has a body and an
        ///       extrapolation time step).
        void OnExtrapolated(Extrapolated::Next next, const ::hkbHandle& handle, ::hkTransform& worldFromHandle, ::hkReal timeStep)
        {
            next(handle, worldFromHandle, timeStep);
            if (handle.m_rigidBody) worldFromHandle.getTranslation().mul4(::hkSimdReal(ToGame()));
        }

        /// @brief The debug list's tests.handle (an experiment): Advanced Locomotion's PS_HandleTest on for the player, and what the sensor finds logged
        ///        when it changes and at most once a second while it holds. Unproven in game.
        /// @note  Set every present: the graph's variables reset when it deactivates (VARIABLE_MODE_DISCARD_WHEN_INACTIVE).
        void OnHandleTestPresent(platform::game::PresentCall::Next next, std::uint32_t arg)
        {
            next(arg);
            auto* const player = RE::PlayerCharacter::GetSingleton();
            if (!player) return;
            platform::physics::GameGraph graph(player);
            if (!graph.SetVariable("PS_HandleTest", hky::runtime::Variable{ true })) return;
            hky::runtime::Variable found = false, distance = 0.0f, at = hky::runtime::Float4{};
            if (!graph.GetVariable("PS_HandleFound", found) || !graph.GetVariable("PS_HandleDistance", distance) ||
                !graph.GetVariable("PS_HandleTestPos", at))
                return;
            static bool                                  was = false;
            static std::chrono::steady_clock::time_point last{};
            const bool                                   now = std::get<bool>(found);
            const auto                                   t   = std::chrono::steady_clock::now();
            if (now == was && (!now || t - last < std::chrono::seconds(1))) return;
            was = now, last = t;
            const auto& p = std::get<hky::runtime::Float4>(at);
            const auto  h = player->GetPosition();
            LOG_INFO("handle test: {}; distance {:.1f}, at ({:.1f} {:.1f} {:.1f}), her feet ({:.1f} {:.1f} {:.1f})",
                     now ? "found" : "none", std::get<float>(distance), p.x, p.y, p.z, h.x, h.y, h.z);
        }

        [[maybe_unused]] const bool s_subscribed =
            (SenseInRigidBodies::Subscribe(&OnSenseInRigidBodies, platform::hooks::Priority::Normal, "HandleUnits"),
             WorldFromHandle::Subscribe(&OnWorldFromHandle, platform::hooks::Priority::Normal, "HandleUnits"),
             Extrapolated::Subscribe(&OnExtrapolated, platform::hooks::Priority::Normal, "HandleUnits"),
             platform::game::PresentCall::Subscribe(&OnHandleTestPresent, platform::hooks::Priority::Normal, "Handle test", "tests.handle"),
             true);

    }  // namespace

}  // namespace CB::feature
