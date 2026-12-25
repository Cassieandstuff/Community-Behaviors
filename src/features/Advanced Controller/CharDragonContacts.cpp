#include "PCH.h"

#include "CharDragon.h"

#include <platform/hooks/hookslib.h>
#include <platform/hooks/Override.h>

#include <Common/Base/hkBase.h>
#include <BSHavok/bhkCharProxyController.h>

#include <Physics/ConstraintSolver/Simplex/hkpSimplexSolver.h>
#include <Physics/Collide/Agent/Collidable/hkpCollidable.h>

#include <algorithm>

/// @file
/// @brief While the player is on a dragon, or flying or catching to it, her controller doesn't touch that dragon: every contact whose body
///        is in the dragon's collision group (its controller's capsule and its 31 bone bodies, decomp/dragon-bodies.md) is zeroed after the
///        constraint callback has made its planes. Everyone else, other dragons and the world stay solid to her.
/// @note  The callback reads one atomic (dragon::DropGroup), no lock and no form lookup: it runs in the physics step.
/// @note  Outermost (Priority::First): CharPlanes (Last) and the probe have made and seen the planes first. A zeroed plane holds nothing, as
///        CharPlanes' own ignored contacts are.
/// @note  What the proxy pushes goes with the planes: the dragon's bodies are keyframed and its controller isn't pushable, so nothing of
///        hers reaches them either way. The dragon's own proxy meeting her capsule is not dropped here (its callback, not hers).

namespace CB::feature {

    namespace {

        namespace dragon = CB::feature::controller::dragon;

        using Process = platform::hooks::Override<&::bhkCharProxyController::processConstraintsCallback>;

        bool IsPlayer(const ::bhkCharProxyController* self)
        {
            auto*       player = RE::PlayerCharacter::GetSingleton();
            const auto* ctrl   = player ? player->GetCharController() : nullptr;
            return ctrl && static_cast<const void*>(static_cast<const ::bhkCharacterController*>(self)) == static_cast<const void*>(ctrl);
        }

        void OnProcess(Process::Next next, ::bhkCharProxyController* self, const ::hkpCharacterProxy* proxy, const ::hkArray<::hkpRootCdPoint>& manifold,
                       ::hkpSimplexSolverInput& input)
        {
            next(self, proxy, manifold, input);
            const std::uint32_t group = dragon::DropGroup();
            if (group == 0 || !IsPlayer(self)) return;
            int       dropped = 0;
            const int count   = (std::min)(input.m_numConstraints, manifold.getSize());
            for (int i = 0; i < count; ++i) {
                const ::hkpCollidable* body = manifold[i].m_rootCollidableB;
                if (!body || (body->getCollisionFilterInfo() >> 16) != group) continue;
                ::hkpSurfaceConstraintInfo& c = input.m_constraints[i];
                c.m_plane.set(0.0f, 0.0f, 0.0f, 0.0f);
                c.m_velocity.set(0.0f, 0.0f, 0.0f, 0.0f);
                ++dropped;
            }
            dragon::Dropped(dropped);
        }

        [[maybe_unused]] const bool s_subscribed = Process::Subscribe(&OnProcess, platform::hooks::Priority::First, "CharDragonContacts");

    }  // namespace

}  // namespace CB::feature
