#include "PCH.h"

#include "CharGround.h"

#include <core/debug/Settings.h>
#include <hky/locomotion/Planes.h>
#include <Physics/Utilities/CharacterControl/StateMachine/hkpCharacterContextAccess.h>
#include <platform/hooks/hookslib.h>
#include <platform/hooks/Live.h>
#include <platform/hooks/Override.h>

#include <Common/Base/hkBase.h>
#include <Physics/Collide/Shape/Compound/Collection/List/hkpListShape.h>
#include <Physics/Collide/Shape/Convex/Capsule/hkpCapsuleShape.h>
#include <Physics/ConstraintSolver/Simplex/hkpSimplexSolver.h>
#include <Physics/Dynamics/Entity/hkpRigidBody.h>
#include <Physics/Dynamics/Phantom/hkpShapePhantom.h>
#include <BSHavok/bhkCharProxyController.h>
#include <BSHavok/bhkCharacterCollisionHandler.h>
#include <BSHavok/bhkCollisionFilter.h>
#include <BSMain/Setting.h>
#include <Physics/Utilities/CharacterControl/CharacterProxy/hkpCharacterProxy.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <mutex>

/// @file
/// @brief Step 4 of the character controller spec: the proxy's constraint planes, replacing Bethesda's
///        processConstraintsCallback for the managed controller (the player's proxy).
/// @note Ported from the matched bhkCharProxyController::processConstraintsCallback (CB-SDK's Bethesda tree), with
///       the spec's rules in place of its per-contact walkability, TryStep and wall planes: HKY's JudgePlanes
///       (locomotion/Planes.h) says what becomes of each contact, walkability from one floor query a step (published at
///       the support check, before the integrate, and read by every callback in it).
///       Its gameplay side effects (hurtful
///       bodies, character pushes and collision handler, footstep material, support body, orientation controller, the
///       animated-static and stuck-quad flags) are kept.
/// @warning The callback also runs inside the proxy's checkSupport, which is the call whose bit 9 / m_onlyWallContacts
///          UpdatePhysics reads; the integrate calls only shape the motion.

namespace CB::feature {

    namespace {

        namespace ch  = CB::feature::controller;
        namespace lc  = hky::locomotion;
        platform::physics::QueryTag kFloorTag{ "char.planes.floor" };

        using Process = platform::hooks::Override<&::bhkCharProxyController::processConstraintsCallback>;

        constexpr ::hkUint32 kTryStep          = 1u << 2;
        constexpr ::hkUint32 kStuckQuad        = 1u << 5;
        constexpr ::hkUint32 kAnimStaticContact = 0x20000000u;
        constexpr ::hkUint32 kOtherSneakPass   = 0x08000000u;
        constexpr int          kMaxPoints        = 64;

        /// @brief Bethesda's flatten, as the matched callback does it: z = 0, then normalize3IfNotZero.
        void Flatten(::hkVector4& plane)
        {
            plane(2) = 0.0f;
            plane.normalize3IfNotZero();
        }

        void Zero(::hkpSurfaceConstraintInfo& c)
        {
            c.m_plane.set(0.0f, 0.0f, 0.0f, 0.0f);
            c.m_velocity.set(0.0f, 0.0f, 0.0f, 0.0f);
        }

        std::atomic<std::uint32_t> g_logged{ 0 };
        constexpr std::uint32_t    kMaxLogged = 4000;

        /// @brief One line per change of (contacts, zeroed, planes added, support contacts, verdict, bits).
        /// @note The player runs on one thread, so the last signature is plain.
        void Log(int contacts, int zeroed, int characters, int penetration, int support, const ch::FloorVerdict& v, ::hkUint32 flags)
        {
            static std::uint64_t last = ~0ull;
            const std::uint64_t  sig  = static_cast<std::uint64_t>(contacts) | (static_cast<std::uint64_t>(zeroed) << 8)
                                    | (static_cast<std::uint64_t>(characters) << 16)
                                    | (static_cast<std::uint64_t>(penetration) << 32) | (static_cast<std::uint64_t>(support) << 40)
                                    | (static_cast<std::uint64_t>(v.ground) << 48) | (static_cast<std::uint64_t>((flags >> 9) & 3) << 56);
            if (sig == last) return;
            last = sig;
            const std::uint32_t n = g_logged.fetch_add(1, std::memory_order_relaxed);
            if (n > kMaxLogged) return;
            if (n == kMaxLogged) {
                LOG_INFO("planes: {} lines logged, stopping", kMaxLogged);
                return;
            }
            LOG_INFO("planes: contacts {} (zeroed {}, characters {}, penetration-dropped {}) support contacts {} "
                     "-> {} (support hits {}, walkable {}) n=({:.2f},{:.2f},{:.2f}) bit9 {} canJump {}",
                     contacts, zeroed, characters, penetration, support, ch::Name(v.ground), v.supportHits, v.walkableHits,
                     v.groundNx, v.groundNy, v.groundNz, (flags >> 9) & 1, (flags >> 10) & 1);
        }

        using CheckSupport = platform::hooks::Override<&::bhkCharProxyController::CheckSupportImpl>;

        /// @brief Publishes the raw floor verdict before the proxy's integrate (see ch::PublishVerdict); the ground
        ///        states, when on, publish their decided mode after it each step.
        void OnCheckSupport(CheckSupport::Next next, ::bhkCharacterController* self)
        {
            if (ch::IsManaged(*self)) {
                /// @note Samples the graph for the planes (ch::GraphMovesPublished), outside the integrate.
                if (const auto actor = ch::ManagedActor(*self)) ch::GraphMovesActor(actor.get());
                const ch::Hull hull = ch::GetHull(*self);
                if (hull.valid) ch::PublishVerdict(*self, ch::QueryFloor(kFloorTag, *self, hull, ch::FloorTunables{}));
            }
            next(self);
        }

        /// @brief The spec's constraint planes for the managed controller; any other controller runs Bethesda's.
        void OnProcess(Process::Next next, ::bhkCharProxyController* self, const ::hkpCharacterProxy* proxy,
                       const ::hkArray<::hkpRootCdPoint>& manifold, ::hkpSimplexSolverInput& input)
        {
            ::bhkCharacterController& ctrl = *self;
            const int numPoints = (std::min)(input.m_numConstraints, manifold.getSize());
            /// @note While the graph moves the player (a synced clip onto its mark), Bethesda's planes run, its character
            ///       contacts included.
            if (!ch::IsManaged(ctrl) || !proxy || numPoints > kMaxPoints || ch::GraphMovesPublished(ctrl))
                return next(self, proxy, manifold, input);
            const ch::Hull hull = ch::GetHull(ctrl);
            if (!hull.valid) return next(self, proxy, manifold, input);

            const ch::FloorTunables tun;
            ch::FloorVerdict        verdict;
            if (!ch::PublishedVerdict(ctrl, verdict)) return next(self, proxy, manifold, input);
            const bool supported = ch::Supported(verdict);

            ctrl.ResetContactState();
            ctrl.m_supportNorm.set(0.0f, 0.0f, 0.0f, 0.0f);
            ctrl.m_flags &= ~kTryStep;
            if (ctrl.IsFlagSet(16)) ctrl.SetSupportBody(nullptr);
            ctrl.m_supportCount = 0;

            /// @note Bethesda's stuck-quad test (kStuckQuad when a contact is near a 3-shape quadruped list's capsule tops),
            ///       kept as is.
            ::hkVector4 capsuleTopA, capsuleTopB;
            float         capsuleRadiusSq = 0.0f;
            bool          haveCapsules    = false;
            if ((ctrl.m_flags & 0x80020) == 0x80000) {
                ::bhkCachingShapePhantom* bp      = self->m_shapePhantom.get();
                const ::hkpShapePhantom*  phantom = bp ? bp->GetPhantom() : nullptr;
                ::bhkShape*               s0      = ctrl.m_shapes[0].get();
                const ::hkpShape*         shape   = s0 ? s0->GetShape() : nullptr;
                if (phantom && shape && shape->getType() == ::HK_SHAPE_LIST) {
                    const auto* list = static_cast<const ::hkpListShape*>(shape);
                    if (list->m_childInfo.getSize() == 3) {
                        const ::hkpShape* a = list->m_childInfo[1].m_shape;
                        const ::hkpShape* b = list->m_childInfo[2].m_shape;
                        if (a && a->getType() == ::HK_SHAPE_CAPSULE && b && b->getType() == ::HK_SHAPE_CAPSULE) {
                            const auto*   ca   = static_cast<const ::hkpCapsuleShape*>(a);
                            const auto*   cb   = static_cast<const ::hkpCapsuleShape*>(b);
                            ::hkVector4 topA = ca->getVertex(0);
                            topA(2) += ca->getRadius();
                            capsuleTopA._setTransformedPos(phantom->getTransform(), topA);
                            ::hkVector4 topB = cb->getVertex(0);
                            topB(2) += cb->getRadius();
                            capsuleTopB._setTransformedPos(phantom->getTransform(), topB);
                            haveCapsules    = true;
                            capsuleRadiusSq = cb->getRadius() * cb->getRadius() * 0.110889f;
                        }
                    }
                }
            }

            const ::bhkCollisionFilter* filter = ::bhkCollisionFilter::s_singleton;

            /// @note What becomes of each contact is HKY's (locomotion/Planes.h), Behavior Kit's proxy judging by the same rule;
            ///       what follows from it (the planes in Havok's own math, hurtful bodies, pushes, footsteps) is done here.
            std::array<lc::PlaneContact, kMaxPoints> contacts{};
            for (int i = 0; i < numPoints; i++) {
                ::hkpSurfaceConstraintInfo& c     = input.m_constraints[i];
                const ::hkpRootCdPoint&     point = manifold[i];
                ::hkpRigidBody* const      body  = ::hkpGetRigidBody(point.m_rootCollidableB);
                const ::hkUint32           layer = point.m_rootCollidableB->getCollisionFilterInfo() & 0x7f;
                if ((ctrl.m_flags & 0x210000) == 0x210000 && ::bhkCharacterController::IsHurtfulBody(body))
                    ctrl.ProcessHurtfulBody(body, &point.m_contact);
                /// @note M3: no static friction; the anti-creep extraDown goes to supporting contacts only (Bethesda's
                ///       0.577 on animated statics is dropped with the rest).
                c.m_staticFriction          = 0.0f;
                c.m_extraUpStaticFriction   = 0.0f;
                c.m_extraDownStaticFriction = 0.0f;

                lc::PlaneContact&  pc = contacts[i];
                const ::hkVector4& n  = point.m_contact.getSeparatingNormal();
                const ::hkVector4& at = point.m_contact.getPosition();
                pc.normal   = { n(0), n(1), n(2) };
                pc.distance = n(3);
                pc.position = { at(0), at(1), at(2) };
                pc.body     = reinterpret_cast<std::uintptr_t>(point.m_rootCollidableB);
                pc.layer    = layer;
                pc.rigid    = body != nullptr;
                if (body) {
                    pc.dynamic = ::bhkIsDynamicMotionType(body->getMotionType());
                    if (pc.dynamic) pc.mass = body->getMass();
                    if (layer == ch::kCharControllerLayer) {
                        ::bhkCharacterController* other = ::bhkCharacterController::GetControllerFromCollidable(body);
                        pc.controller                     = other != nullptr;
                        if (other) {
                            ctrl.PushCharacter(other, point.m_contact);
                            if (auto* handler = ::bhkCharacterCollisionHandler::s_singleton) handler->HandleCharacterCollision(&ctrl, other);
                        }
                    } else if (!pc.dynamic && layer != 2 && layer != 4 && layer != 5 && layer != 6 && haveCapsules && !ctrl.IsFlagSet(5)) {
                        ::hkVector4 toA, toB;
                        toA.setSub4(point.m_contact.getPosition(), capsuleTopA);
                        toB.setSub4(point.m_contact.getPosition(), capsuleTopB);
                        if (toA.lengthSquared3().getReal() < capsuleRadiusSq || toB.lengthSquared3().getReal() < capsuleRadiusSq)
                            ctrl.m_flags |= kStuckQuad;
                    }
                } else {
                    pc.sensor = filter && layer < 64 && (filter->m_sensorField & (1ull << layer));
                    if (!pc.sensor && layer == ch::kCharControllerLayer) {
                        const ::bhkCharacterController* other =
                            ::bhkCharacterController::GetControllerFromCollidable(static_cast<const ::hkpWorldObject*>(point.m_rootCollidableB->getOwner()));
                        pc.controller = other != nullptr;
                        pc.sneakPass  = other && (other->m_flags & kOtherSneakPass);
                    }
                }
            }

            lc::PlaneRules rules;
            rules.characterLayer = ch::kCharControllerLayer;
            rules.moveLimit      = ::g_fMoveLimitMass;
            rules.keepDistance   = proxy->m_keepDistance;
            rules.perchFraction  = tun.perchFraction;
            rules.footTolerance  = tun.footTolerance;
            rules.antiCreepOff   = ctrl.IsFlagSet(3);
            rules.stillPlatforms = ctrl.IsFlagSet(16);
            std::array<lc::PlaneVerdict, kMaxPoints> verdicts{};
            const auto count  = static_cast<std::size_t>(numPoints);
            const lc::PlanesJudged judged = lc::JudgePlanes({ contacts.data(), count }, ch::SdkBody(hull), supported, verdict.support, rules, { verdicts.data(), count });

            /// @note Support is the floor query's verdict; the contacts it is "on" carry the anti-creep friction, the
            ///       footstep material, the support body and the orientation controller's notice, as Bethesda's walkable
            ///       contacts did.
            int support = 0;
            for (int i = 0; i < numPoints; i++) {
                ::hkpSurfaceConstraintInfo& c = input.m_constraints[i];
                const lc::PlaneVerdict&     v = verdicts[i];
                if (v.kind == lc::PlaneKind::Zeroed) {
                    Zero(c);
                    continue;
                }
                if (v.flatten) Flatten(c.m_plane);
                if (v.still) c.m_velocity.set(0.0f, 0.0f, 0.0f, 0.0f);
                if (!v.support) continue;
                const ::hkpRootCdPoint& point = manifold[i];
                c.m_extraDownStaticFriction   = v.extraDown;
                ++support;
                if (!ctrl.IsFlagSet(16) && ctrl.m_orientationCtrl) ctrl.m_orientationCtrl->OnSupportContact(point);
                ctrl.UpdateContactMaterial(point);
                if (ctrl.IsFlagSet(16)) ctrl.SetSupportBody(::hkpGetRigidBody(point.m_rootCollidableB));
            }
            if (supported && !support && ctrl.IsFlagSet(16) && verdict.supportBody) ctrl.SetSupportBody(::hkpGetRigidBody(verdict.supportBody));

            if (judged.animStatic) ctrl.m_flags |= kAnimStaticContact;
            else            ctrl.m_flags &= ~kAnimStaticContact;
            /// @note UpdatePhysics' kSupport = (surface SUPPORTED && !m_onlyWallContacts) || bit 9: supported ground sets bit 9,
            ///       anything else (steep ground included) marks the contacts as walls so a SUPPORTED solve there cannot
            ///       ground.
            if (supported) {
                ctrl.m_flags |= ch::kHasPotentialSupportManifold;
                if (ctrl.m_context.getState() == ::hkExtensionAccess<::hkpCharacterContext>::previousState(ctrl.m_context)) ctrl.m_flags |= ch::kCanJump;
            }
            ctrl.m_onlyWallContacts = !supported;
            ctrl.m_supportCount     = support;
            ctrl.m_supportNorm.set(verdict.groundNx, verdict.groundNy, verdict.groundNz, 0.0f);

            Log(numPoints, judged.zeroed, judged.characters, judged.penetration, support, verdict, ctrl.m_flags);
        }

        /// @note Last = innermost: observers (the contact probe) still wrap it. It replaces Bethesda's callback, so
        ///       CharGroundModel's strict-support filter (char_support_strict) judges these planes, not Bethesda's.
        [[maybe_unused]] const bool s_subscribed =
            Process::Subscribe(&OnProcess, platform::hooks::Priority::Last, "CharPlanes", "char_planes");
        /// @note First = outermost, so the verdict is ready before vanilla's support query runs the callback.
        [[maybe_unused]] const bool s_cacheSubscribed =
            CheckSupport::Subscribe(&OnCheckSupport, platform::hooks::Priority::First, "CharPlanes", "char_planes");

    }  // namespace

}  // namespace CB::feature
