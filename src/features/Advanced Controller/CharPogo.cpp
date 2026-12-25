#include "PCH.h"

#include "CharGround.h"
#include "CharShape.h"
#include "CharSweep.h"

#include <platform/hooks/Override.h>

#include <Common/Base/hkBase.h>
#include <Behavior/Behavior/Character/hkbCharacter.h>
#include <Physics/Collide/Shape/Compound/Collection/List/hkpListShape.h>
#include <Physics/Collide/Shape/Convex/Capsule/hkpCapsuleShape.h>
#include <BSHavok/bhkCharProxyController.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdint>

/// @file
/// @brief The floating hull (Box3D's dynamic mover, ported onto the proxy): the managed controller's
///        collision shape rides Lift above its feet, so it clears what lies within step height under it and the ground
///        states' pogo spring carries the feet over it.
/// @note  The player's hull is a list shape (FUN_140ea4020 builds it when the actor's 3D has a collision object): the
///        controller's capsule, enabled, then a clone of the skeleton's collision capsule, which it disables at once
///        (hkpListShape::disableChild, 0x140b235c0). So the capsule edited is the list's one enabled child, and the
///        list's cached box (m_aabbCenter / m_aabbHalfExtents, which its getAabb returns) is recomputed after it.
/// @note  A capsule hull is edited IN PLACE: its bottom moves up to feet + the ride height (m_stepHeight), its top and
///        radius come from the character file (hkbCharacterData::characterControllerInfo, authored by the regen rule
///        capsulefrombound), else they stay the capsule's own. Why in place: the controller builds its capsule per
///        controller (bhkCharacterControllerCinfo, 0x140e9cdf0) and vanilla's own radius resizer (0x140ea0170) already
///        edits it in place; a new shape would need the exe's unpinned bhkCapsuleShape constructor.
/// @note  Any other hull (the horse's list of capsules) floats whole through the position seam instead:
///        GetPositionImpl / SetPositionImpl with the center offset are shifted by the lift, so its top rises with it.
/// @note  Either way the float lasts while the ground states run the controller: an integrate (Unk_0B) of a step whose
///        Simulate did not claim it puts the hull back first, so vanilla's states (Swimming, Climbing, a synced clip,
///        ragdoll) never move a floating hull.

namespace CB::feature {

    namespace {

        namespace ch = CB::feature::controller;
        platform::physics::QueryTag kSweepTag{ "char.pogo.sweep" };

        using GetPosition = platform::hooks::Override<&::bhkCharProxyController::GetPositionImpl>;
        using SetPosition = platform::hooks::Override<&::bhkCharProxyController::SetPositionImpl>;
        using Integrate   = platform::hooks::Override<&::bhkCharProxyController::Unk_0B>;

        constexpr float         kSkin       = 0.002f;   ///< kept back from a ceiling a raise meets
        constexpr float         kMinRaise   = 0.002f;   ///< a raise shorter than this is skipped
        constexpr float         kMinChange  = 0.001f;   ///< a capsule edit smaller than this is skipped (Havok units)
        constexpr float         kMinCore    = 0.01f;    ///< the capsule's segment is never shorter than this
        constexpr double        kProfileAge = 2.0;      ///< seconds before the character's capsule is read again
        constexpr std::uint64_t kCharacters = 1ull << ch::kCharControllerLayer;
        /// @brief Havok's default characterControllerInfo capsule (1.7, 0.4): the character file does not author one.
        constexpr std::uint32_t kDefaultHeightBits = 0x3fd9999a, kDefaultRadiusBits = 0x3ecccccd;

        enum class Mode : std::uint8_t { None, Capsule, Offset };

        /// @brief One floating controller.
        /// @note  Two slots: the player's and the ridden horse's. A free slot has a null `ctrl`. Only the thread stepping
        ///        that controller writes a slot's non-atomic members.
        struct Slot {
            std::atomic<const void*> ctrl{ nullptr };
            std::atomic<float>       lift{ 0.0f };
            std::atomic<bool>        claimed{ false };   ///< this step's Simulate was the pogo's
            std::atomic<Mode>        mode{ Mode::None };
            const ::hkpShape*      hullShape = nullptr;   ///< Mode::Capsule: the collidable's shape when taken
            ::hkpCapsuleShape*     capsule = nullptr;  ///< Mode::Capsule: the hull's capsule, as the controller built it
            ::hkpListShape*        list    = nullptr;  ///< the list it is the enabled child of, or null
            ::hkVector4            origA, origB;       ///< its vertices before CB's edit
            float                    origRadius = 0;
            ::hkVector4            origListCenter, origListHalf;   ///< the list's cached box before CB's edit
            float                    feet = 0;           ///< the feet's height in the capsule's frame (its original bottom)
            float                    height = 0, radius = 0;   ///< the capsule CB holds it at (Havok units, scaled)
            float                    ownHeight = 0, ownRadius = 0;   ///< the character's own (the file's or the controller's), held at when nothing is asked
            float                    scale = 1;          ///< the actor's scale: what the graph asks is at scale 1
            double                   profileAt = -1.0e9;
            double                   stepAt    = -1.0e9;   ///< when the capsule was last eased
            bool                     onCapsule = false;    ///< the game was asked to put her on her capsule (CharShape)
        };
        std::array<Slot, 2> g_slots;

        std::atomic<std::uint32_t> g_logs{ 0 };
        bool LogBudget() { return g_logs.fetch_add(1, std::memory_order_relaxed) < 400; }

        double Now() { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); }

        Slot* Find(const void* ctrl)
        {
            for (Slot& s : g_slots)
                if (s.ctrl.load(std::memory_order_acquire) == ctrl) return &s;
            return nullptr;
        }

        Slot* Acquire(const void* ctrl)
        {
            if (Slot* s = Find(ctrl)) return s;
            for (Slot& s : g_slots) {
                const void* expected = nullptr;
                if (s.ctrl.compare_exchange_strong(expected, ctrl, std::memory_order_acq_rel)) return &s;
            }
            return nullptr;
        }

        /// @brief Puts the proxy where it is, so the phantom's broadphase box follows a capsule edited in place.
        /// @note  bhkCharacterProxy::SetPosition clears the proxy's manifold, as a teleport does: only after an edit.
        void RefreshBroadphase(::bhkCharacterController& ctrl)
        {
            ::hkVector4 pos;
            ctrl.GetPositionImpl(pos, false);
            ctrl.SetPositionImpl(pos, false, false);
        }

        float Low(const ::hkVector4& a, const ::hkVector4& b) { return (std::min)(a(2), b(2)); }
        float High(const ::hkVector4& a, const ::hkVector4& b) { return (std::max)(a(2), b(2)); }

        void WriteCapsule(::hkpCapsuleShape& c, float lowZ, float highZ, float radius, const Slot& s)
        {
            const bool aLow = s.origA(2) <= s.origB(2);
            ::hkVector4 a   = s.origA;
            ::hkVector4 b   = s.origB;
            a(2)            = aLow ? lowZ : highZ;
            b(2)            = aLow ? highZ : lowZ;
            a(3)            = radius;
            b(3)            = radius;
            c.setVertex(0, a);
            c.setVertex(1, b);
            c.setRadius(radius);
        }

        bool ChildEnabled(const ::hkpListShape& list, int i)
        {
            return (list.m_enabledChildren[(i >> 5) & 7] & (1u << (i & 31))) != 0;
        }

        /// @brief Recomputes a list's cached box from its children's capsules (every child, enabled or not, as vanilla's
        ///        box holds them); false when a child is no capsule, the box left as it was.
        bool RecalcListBox(::hkpListShape& list)
        {
            float lo[3] = { 1.0e30f, 1.0e30f, 1.0e30f }, hi[3] = { -1.0e30f, -1.0e30f, -1.0e30f };
            for (int i = 0; i < list.m_childInfo.getSize(); i++) {
                const ::hkpShape* child = list.m_childInfo[i].m_shape;
                if (!child || child->getType() != ::HK_SHAPE_CAPSULE) return false;
                const auto* c = static_cast<const ::hkpCapsuleShape*>(child);
                const float r = c->getRadius();
                for (int k = 0; k < 3; k++) {
                    lo[k] = (std::min)(lo[k], (std::min)(c->getVertex(0)(k), c->getVertex(1)(k)) - r);
                    hi[k] = (std::max)(hi[k], (std::max)(c->getVertex(0)(k), c->getVertex(1)(k)) + r);
                }
            }
            list.m_aabbCenter.set(0.5f * (lo[0] + hi[0]), 0.5f * (lo[1] + hi[1]), 0.5f * (lo[2] + hi[2]), 0.0f);
            list.m_aabbHalfExtents.set(0.5f * (hi[0] - lo[0]), 0.5f * (hi[1] - lo[1]), 0.5f * (hi[2] - lo[2]), 0.0f);
            return true;
        }

        /// @brief Restores the capsule (and its list's box) as the controller built it.
        void RestoreCapsule(Slot& s)
        {
            if (!s.capsule) return;
            s.capsule->setVertex(0, s.origA);
            s.capsule->setVertex(1, s.origB);
            s.capsule->setRadius(s.origRadius);
            if (s.list) {
                s.list->m_aabbCenter      = s.origListCenter;
                s.list->m_aabbHalfExtents = s.origListHalf;
            }
        }

        /// @brief Asks the game for the shape it gave her back: its radius change puts her back on it once the radius is her own again.
        /// @note  Through Actor::SetSize, which goes by the game's task queue off the main thread.
        void OffCapsule(Slot& slot)
        {
            slot.onCapsule = false;
            if (auto* player = RE::PlayerCharacter::GetSingleton()) player->SetSize(0.0f);
            if (LogBudget()) LOG_INFO("shape: back on the shape the game gave her");
        }

        /// @brief She has her own size again: grown back as far as there was room, and no further. Under something low she stays small until she is
        ///        out from under it; the game's own shape, put in at once, would have her stuck in it.
        bool Regrown(const Slot& slot)
        {
            if (slot.mode.load(std::memory_order_relaxed) != Mode::Capsule || !slot.capsule || slot.ownHeight <= 0.0f) return true;
            constexpr float kNear = 0.01f;
            const float     top   = High(slot.capsule->getVertex(0), slot.capsule->getVertex(1)) + slot.capsule->getRadius();
            return top >= slot.feet + slot.ownHeight - kNear && std::fabs(slot.radius - slot.ownRadius) < kNear;
        }

        /// @brief Puts the hull back as vanilla holds it and frees the slot.
        void Drop(::bhkCharacterController& ctrl, Slot& slot)
        {
            const float lift = slot.lift.load(std::memory_order_relaxed);
            const Mode  mode = slot.mode.load(std::memory_order_relaxed);
            if (mode == Mode::Capsule) {
                RestoreCapsule(slot);
                slot.lift.store(0.0f, std::memory_order_release);
                RefreshBroadphase(ctrl);
                if (LogBudget()) LOG_INFO("pogo: capsule restored (the ground states let go)");
            } else if (mode == Mode::Offset && lift > 0.0f) {
                ::hkVector4 pos;
                ctrl.GetPositionImpl(pos, false);
                pos(2) -= lift;
                slot.lift.store(0.0f, std::memory_order_release);
                ctrl.SetPositionImpl(pos, false, false);
                if (LogBudget()) LOG_INFO("pogo: hull lowered {:.3f} onto the feet (the ground states let go)", lift);
            }
            slot.capsule   = nullptr;
            slot.list      = nullptr;
            slot.hullShape = nullptr;
            slot.mode.store(Mode::None, std::memory_order_release);
            slot.profileAt = -1.0e9;
            slot.height = slot.radius = 0.0f;
            if (slot.onCapsule) OffCapsule(slot);
            slot.ctrl.store(nullptr, std::memory_order_release);
        }

        /// @brief The capsule `ctrl`'s character file authors (Havok units, unscaled); false when it holds the default.
        /// @note  Through the actor's active graph: BShkbAnimationGraph::characterInstance -> hkbCharacter::m_setup ->
        ///        m_data, the loaded (merged) character file.
        bool CharacterCapsule(const ::bhkCharacterController& ctrl, float& height, float& radius, float& scale)
        {
            const auto actor = ch::ManagedActor(ctrl);
            if (!actor) return false;
            scale = actor->GetScale();
            RE::BSTSmartPointer<RE::BSAnimationGraphManager> manager;
            if (!actor->GetAnimationGraphManager(manager) || !manager || manager->graphs.empty()) return false;
            const std::uint32_t active = manager->GetRuntimeData().activeGraph;
            const auto&         graph  = manager->graphs[active < manager->graphs.size() ? active : 0];
            if (!graph) return false;
            const auto* character = reinterpret_cast<const ::hkbCharacter*>(&graph->characterInstance);
            const ::hkbCharacterSetup* setup = character->m_setup;
            const ::hkbCharacterData*  data  = setup ? setup->m_data.val() : nullptr;
            if (!data) return false;
            const auto& info = data->m_characterControllerInfo;
            if (std::bit_cast<std::uint32_t>(info.m_capsuleHeight) == kDefaultHeightBits &&
                std::bit_cast<std::uint32_t>(info.m_capsuleRadius) == kDefaultRadiusBits)
                return false;
            if (!(info.m_capsuleHeight > 0.0f) || !(info.m_capsuleRadius > 0.0f)) return false;
            height = info.m_capsuleHeight;
            radius = info.m_capsuleRadius;
            return true;
        }

        /// @brief Takes the hull's capsule for Mode::Capsule: the shape itself, or a list's one enabled child (whose other
        ///        children are capsules too, so its box can be recomputed); false otherwise, with why.
        bool TakeCapsule(Slot& s, const ch::Hull& hull, const char*& why)
        {
            const ::hkpShape* shape = hull.collidable ? hull.collidable->getShape() : nullptr;
            ::hkpListShape*   list  = nullptr;
            if (!shape) return why = "no shape", false;
            if (hull.longBody) return why = "a long body", false;
            if (shape->getType() == ::HK_SHAPE_LIST) {
                list                      = const_cast<::hkpListShape*>(static_cast<const ::hkpListShape*>(shape));
                const ::hkpShape* found = nullptr;
                for (int i = 0; i < list->m_childInfo.getSize(); i++) {
                    const ::hkpShape* child = list->m_childInfo[i].m_shape;
                    if (!child || child->getType() != ::HK_SHAPE_CAPSULE) return why = "a list with a child that is no capsule", false;
                    if (!ChildEnabled(*list, i)) continue;
                    if (found) return why = "a list with more than one enabled child", false;
                    found = child;
                }
                if (!found) return why = "a list with no enabled child", false;
                shape = found;
            } else if (shape->getType() != ::HK_SHAPE_CAPSULE) {
                return why = "neither a capsule nor a list of capsules", false;
            }
            auto* capsule = const_cast<::hkpCapsuleShape*>(static_cast<const ::hkpCapsuleShape*>(shape));
            const float dx = capsule->getVertex(0)(0) - capsule->getVertex(1)(0), dy = capsule->getVertex(0)(1) - capsule->getVertex(1)(1);
            if (dx * dx + dy * dy > 1.0e-6f) return why = "a capsule that is not upright", false;
            s.hullShape  = hull.collidable->getShape();
            s.list       = list;
            if (list) s.origListCenter = list->m_aabbCenter, s.origListHalf = list->m_aabbHalfExtents;
            s.capsule    = capsule;
            s.origA      = capsule->getVertex(0);
            s.origB      = capsule->getVertex(1);
            s.origRadius = capsule->getRadius();
            s.feet       = Low(s.origA, s.origB) - s.origRadius;
            s.height     = High(s.origA, s.origB) + s.origRadius - s.feet;
            s.radius     = s.origRadius;
            s.profileAt  = -1.0e9;
            return true;
        }

        /// @brief Mode::Capsule's step: the capsule's bottom at feet + ride height, its top and radius the character's.
        float HoldCapsule(::bhkCharacterController& ctrl, Slot& s, const ch::Hull& hull)
        {
            ::hkpCapsuleShape& c = *s.capsule;
            if (Now() - s.profileAt > kProfileAge) {
                s.profileAt = Now();
                float h = 0, r = 0, scale = 1;
                const bool authored = CharacterCapsule(ctrl, h, r, scale);
                const float oldH = s.ownHeight, oldR = s.ownRadius;
                s.scale = scale > 0.0f ? scale : 1.0f;
                if (authored) s.ownHeight = h * scale, s.ownRadius = r * scale;
                else          s.ownHeight = High(s.origA, s.origB) + s.origRadius - s.feet, s.ownRadius = s.origRadius;
                if ((std::fabs(oldH - s.ownHeight) > kMinChange || std::fabs(oldR - s.ownRadius) > kMinChange) && LogBudget())
                    LOG_INFO("pogo: capsule {:.3f} tall, radius {:.3f} ({}), the controller's own {:.3f} x {:.3f}", s.ownHeight, s.ownRadius,
                             authored ? "the character file's" : "the controller's own", High(s.origA, s.origB) + s.origRadius - s.feet,
                             s.origRadius);
            }
            /// @note What the graph asks for, eased to at its rate: shrinking at once in a step, growing swept below.
            ch::shape::Want want;
            const bool      asked = ch::IsPlayer(&ctrl) && ch::shape::Asked(want);
            {
                constexpr float kToHavok = 1.0f / 69.99125f, kGameRate = 5.0f;   ///< the game's own UpdateSlopeTilt, Havok units/s
                const float     wantH = asked && want.height > 0.0f ? want.height * s.scale * kToHavok : s.ownHeight;
                const float     wantR = asked && want.radius > 0.0f ? want.radius * s.scale * kToHavok : s.ownRadius;
                const double    now   = Now();
                const float     dt    = static_cast<float>(std::clamp(now - s.stepAt, 0.0, 0.1));
                s.stepAt              = now;
                const float     most  = (asked && want.rate > 0.0f ? want.rate * kToHavok : kGameRate) * dt;
                const auto      ease  = [&](float& at, float to) { at = at <= 0.0f ? to : at + std::clamp(to - at, -most, most); };
                ease(s.height, wantH);
                ease(s.radius, wantR);
            }
            const float radius = s.radius;
            float       top    = s.feet + s.height;
            /// @note Growing is swept: under a low ceiling the top grows only as far as it fits, and tries again each step.
            /// @note Asked for a shape, the sweep goes on to her own height whatever is asked, so the graph hears how much room there is: a
            ///       sneak can tell whether she could stand. One sweep a step, and only while asked.
            const float curTop  = High(c.getVertex(0), c.getVertex(1)) + c.getRadius();
            const float askedTop = top;
            float       roomTop = asked ? (std::max)(top, s.feet + s.ownHeight) : top;
            if (roomTop > curTop + kMinChange && hull.valid) {
                const float          up  = roomTop - curTop;
                const ::hkVector4& at  = hull.collidable->getTransform().getTranslation();
                const ch::SweepHit   hit = ch::Sweep(kSweepTag, hull.world, hull.collidable, ::hkVector4(at(0), at(1), at(2) + up, at(3)), 0.0f, 2.0f, kCharacters);
                if (hit.hit) roomTop = curTop + (std::max)(up * hit.fraction - kSkin, 0.0f);
                top = (std::min)(top, roomTop);
            } else {
                roomTop = (std::max)(roomTop, curTop);
            }
            if (asked) {
                constexpr float kToGame = 69.99125f;
                ch::shape::Grant(top >= askedTop - kMinChange && std::fabs(s.radius - (want.radius > 0.0f ? want.radius * s.scale / kToGame : s.ownRadius)) < kMinChange,
                                 (roomTop - s.feet) * kToGame / s.scale);
            }
            const float ride  = std::clamp(ctrl.m_stepHeight, 0.0f, (std::max)(0.0f, top - s.feet - 2.0f * radius - kMinCore));
            const float lowZ  = s.feet + ride + radius;
            const float highZ = (std::max)(lowZ + kMinCore, top - radius);
            if (std::fabs(Low(c.getVertex(0), c.getVertex(1)) - lowZ) > kMinChange || std::fabs(High(c.getVertex(0), c.getVertex(1)) - highZ) > kMinChange ||
                std::fabs(c.getRadius() - radius) > kMinChange) {
                const bool first = s.lift.load(std::memory_order_relaxed) == 0.0f;
                WriteCapsule(c, lowZ, highZ, radius, s);
                if (s.list) RecalcListBox(*s.list);
                s.lift.store(ride, std::memory_order_release);
                RefreshBroadphase(ctrl);
                if (first && LogBudget())
                    LOG_INFO("pogo: capsule floats {:.3f} above the feet, top {:.3f} above them (step height {:.3f})", ride, highZ + radius - s.feet,
                             ctrl.m_stepHeight);
            }
            return s.lift.load(std::memory_order_relaxed);
        }

        /// @brief Mode::Offset's step: the whole hull raised through the position seam.
        float HoldOffset(::bhkCharacterController& ctrl, Slot& s, const ch::Hull& hull)
        {
            const float lift = s.lift.load(std::memory_order_relaxed);
            const float up   = ctrl.m_stepHeight - lift;
            if (!(up > kMinRaise) || !hull.valid) return lift;
            /// @note The raise is swept: under a low ceiling the shape floats what fits, and tries for the rest each step.
            const ::hkVector4& at  = hull.collidable->getTransform().getTranslation();
            const ch::SweepHit   hit = ch::Sweep(kSweepTag, hull.world, hull.collidable, ::hkVector4(at(0), at(1), at(2) + up, at(3)), 0.0f, 2.0f, kCharacters);
            const float          rise = hit.hit ? (std::max)(up * hit.fraction - kSkin, 0.0f) : up;
            if (rise < kMinRaise) return lift;
            ::hkVector4 pos;
            ctrl.GetPositionImpl(pos, false);
            pos(2) += rise;
            s.lift.store(lift + rise, std::memory_order_release);
            ctrl.SetPositionImpl(pos, false, false);
            if (LogBudget())
                LOG_INFO("pogo: hull floated {:.3f} above the feet (step height {:.3f}{}; not a single capsule, so it floats whole)", lift + rise,
                         ctrl.m_stepHeight, hit.hit ? ", a ceiling stopped it" : "");
            return lift + rise;
        }

        bool OffsetMode(const Slot* s) { return s && s->mode.load(std::memory_order_acquire) == Mode::Offset; }

        void OnGetPosition(GetPosition::Next next, const ::bhkCharacterController* self, ::hkVector4& pos, bool applyCenterOffset)
        {
            next(self, pos, applyCenterOffset);
            if (!applyCenterOffset) return;
            if (const Slot* s = Find(self); OffsetMode(s)) pos(2) -= s->lift.load(std::memory_order_acquire);
        }

        void OnSetPosition(SetPosition::Next next, ::bhkCharacterController* self, const ::hkVector4& pos, bool applyCenterOffset,
                           bool moveByVelocity)
        {
            const Slot* s    = applyCenterOffset ? Find(self) : nullptr;
            const float lift = OffsetMode(s) ? s->lift.load(std::memory_order_acquire) : 0.0f;
            if (lift == 0.0f) return next(self, pos, applyCenterOffset, moveByVelocity);
            ::hkVector4 raised = pos;
            raised(2) += lift;
            next(self, raised, applyCenterOffset, moveByVelocity);
        }

        bool OnIntegrate(Integrate::Next next, ::bhkCharacterController* self)
        {
            if (Slot* s = self ? Find(self) : nullptr)
                if (!s->claimed.exchange(false, std::memory_order_acq_rel)) Drop(*self, *s);
            return next(self);
        }

        /// @note Priority::First on the integrate: outermost, so the hull is back before the step query or anything else
        ///       sees the step.
        [[maybe_unused]] const bool s_get = GetPosition::Subscribe(&OnGetPosition, platform::hooks::Priority::Normal, "CharPogo");
        [[maybe_unused]] const bool s_set = SetPosition::Subscribe(&OnSetPosition, platform::hooks::Priority::Normal, "CharPogo");
        [[maybe_unused]] const bool s_integrate =
            Integrate::Subscribe(&OnIntegrate, platform::hooks::Priority::First, "CharPogo");

    }  // namespace

    namespace controller {

        float Lift(const ::bhkCharacterController& ctrl)
        {
            const Slot* s = Find(&ctrl);
            return s ? s->lift.load(std::memory_order_acquire) : 0.0f;
        }

        float RaiseLift(::bhkCharacterController& ctrl, const Hull& hull)
        {
            /// @note An NPC stays on the hull its race built: the slots are the player's and the ridden horse's.
            Slot* s = ch::IsManagedNpc(&ctrl) ? nullptr : Acquire(&ctrl);
            if (!s) return 0.0f;
            s->claimed.store(true, std::memory_order_release);
            /// @note The controller swapped its shape (its second slot, the console's ToggleCharControllerShape): the edit
            ///       goes back onto the capsule it was made on, and the new shape is taken afresh.
            if (s->mode.load(std::memory_order_relaxed) == Mode::Capsule && hull.collidable && hull.collidable->getShape() != s->hullShape) {
                RestoreCapsule(*s);
                s->capsule   = nullptr;
                s->list      = nullptr;
                s->hullShape = nullptr;
                s->height = s->radius = 0.0f;
                s->lift.store(0.0f, std::memory_order_release);
                s->mode.store(Mode::None, std::memory_order_release);
                if (LogBudget()) LOG_INFO("pogo: the controller changed its shape; the old capsule is restored");
            }
            /// @note The graph asks for a shape: the game's own radius change puts her on her capsule (its shape 0) and leaves the writing of it
            ///       to this; a radius that is not her own is what starts it. Asked no more, the radius goes back and so does the shape.
            {
                ch::shape::Want want;
                const bool      asked = ch::IsPlayer(&ctrl) && ch::shape::Asked(want);
                if (asked != s->onCapsule) {
                    if (asked) {
                        s->onCapsule = true;
                        if (auto* player = RE::PlayerCharacter::GetSingleton()) player->SetSize(ctrl.m_radius * 0.99f);
                        if (LogBudget()) LOG_INFO("shape: asked for radius {:.0f}, top {:.0f} (0: her own); onto her capsule", want.radius, want.height);
                    } else if (Regrown(*s)) {
                        OffCapsule(*s);
                    }
                }
            }
            /// @note Off the shape it floated whole: lowered onto the feet, and what she is on now is taken afresh.
            if (s->mode.load(std::memory_order_relaxed) == Mode::Offset && hull.collidable && hull.collidable->getShape() != s->hullShape) {
                if (const float lift = s->lift.load(std::memory_order_relaxed); lift > 0.0f) {
                    ::hkVector4 pos;
                    ctrl.GetPositionImpl(pos, false);
                    pos(2) -= lift;
                    ctrl.SetPositionImpl(pos, false, false);
                }
                s->lift.store(0.0f, std::memory_order_release);
                s->hullShape = nullptr;
                s->mode.store(Mode::None, std::memory_order_release);
                if (LogBudget()) LOG_INFO("pogo: the controller changed its shape; the hull it floated is lowered");
            }
            if (s->mode.load(std::memory_order_relaxed) == Mode::None) {
                const char* why   = "";
                const bool  taken = TakeCapsule(*s, hull, why);
                if (!taken) s->hullShape = hull.collidable ? hull.collidable->getShape() : nullptr;
                s->mode.store(taken ? Mode::Capsule : Mode::Offset, std::memory_order_release);
                if (LogBudget())
                    LOG_INFO("pogo: the hull is {}", taken ? (s->list ? std::string("a list shape; its enabled capsule is edited in place")
                                                                      : std::string("a capsule; edited in place"))
                                                           : std::string(why) + ", so it floats whole");
            }
            return s->mode.load(std::memory_order_relaxed) == Mode::Capsule ? HoldCapsule(ctrl, *s, hull) : HoldOffset(ctrl, *s, hull);
        }

    }  // namespace controller

}  // namespace CB::feature
