#include "PCH.h"

#include "DoorOverlay.h"
#include "HingedMesh.h"
#include "PhysicsDoor.h"

#include "features/Sequencer/Scenes.h"

#include <BSHavok/bhkRigidBody.h>
#include <BSHavok/bhkWorld.h>
#include <Common/Base/Memory/Router/hkMemoryRouter.h>
#include <Physics/Dynamics/Constraint/hkpConstraintInstance.h>
#include <Physics/Dynamics/Entity/hkpRigidBody.h>

#include <core/debug/Settings.h>
#include <platform/game/Door.h>
#include <platform/hooks/registry/Registry.h>
#include <platform/startup/Startup.h>
#include <platform/thread/Thread.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

/// @file
/// @brief The physics door test (the experiment doors.physics): a hinged mesh's door (HingedMesh.h) is a keyframed body while it is latched,
///        as vanilla's is, and a simulated one on a limited hinge from the moment it opens until it closes again. A motor
///        swings it along the mesh's own curve; left open it is free, and whoever walks into it pushes it.
/// @note  Everything here runs on the game thread: activation is handed to it, and the doors advance from the player's update.
/// @note  Nothing is saved but the engine's own open state: a door that loads open stands at its open angle.
/// @note  A door in a Sequencer scene (TakeForScene) follows the opener's clip from its grip to its release instead.

namespace CB::feature::doors {

    namespace {

        namespace game   = platform::game;
        namespace hooks  = platform::hooks;
        namespace engine = platform::hooks::engine;
        namespace loc    = hky::locomotion;

        using Hinge = RE::hkpLimitedHingeConstraintData;
        static_assert(offsetof(Hinge, atoms) == 0x20);

        constexpr std::string_view kFlag = "doors.physics";

        constexpr float kMotorTorque    = 150.0f;   ///< N m: swings 25 kg at once, and stalls against someone in the way
        constexpr float kFrictionTorque = 1.5f;     ///< N m: a pushed door coasts to rest
        constexpr float kLimitSlack     = 0.02f;    ///< radians past the animation's own peak
        constexpr float kDegrees        = 57.2957795f;

        /// @brief A door held by a scene: whose clip it follows, and the grip whose place goes into the opener's graph.
        struct SceneHold {
            RE::ActorHandle opener;
            std::size_t     grip = 0;
            RE::BSFixedString handleVariable;
            bool            finishing = false;   ///< released, or never gripped: the motor finishes the opening
        };

        struct Door {
            RE::ObjectRefHandle               ref;
            RE::NiPointer<RE::NiNode>         panel;
            std::shared_ptr<const HingedMesh> mesh;
            loc::DoorDrive                    drive;
            ::hkpConstraintInstance*          constraint = nullptr;   ///< one reference; null while the panel is keyframed
            Hinge*                            hinge      = nullptr;   ///< the constraint's own data
            bool                              motorOn    = false;
            std::optional<SceneHold>          scene;
        };
        std::unordered_map<RE::FormID, Door> g_doors;

        template <class R, class... A>
        R Engine(const engine::Symbol& symbol, A... args)
        {
            return reinterpret_cast<R (*)(A...)>(engine::Resolve(symbol))(args...);
        }

        ::hkVector4 Vec(const RE::NiPoint3& v, float scale = 1.0f) { return ::hkVector4(v.x * scale, v.y * scale, v.z * scale, 0.0f); }

        ::hkpRigidBody* BodyOf(const Door& door)
        {
            auto* const collision = door.panel ? door.panel->GetCollisionObject() : nullptr;
            auto* const wrapper   = collision ? reinterpret_cast<::bhkRigidBody*>(collision->GetRigidBody()) : nullptr;
            return wrapper ? static_cast<::hkpRigidBody*>(wrapper->m_referencedObject) : nullptr;
        }

        float AngleOf(const Door& door)
        {
            const RE::NiQuaternion q(door.panel->local.rotate);
            return door.mesh->hinge.AngleOf({ q.x, q.y, q.z, q.w });
        }

        RE::NiMatrix3 ClosedRotation(const loc::DoorHinge& h) { return RE::NiQuaternion(h.closed.w, h.closed.x, h.closed.y, h.closed.z).ToRotation(); }

        /// @brief Stand a keyframed panel at `angle`: its body follows the node.
        void Pose(Door& door, float angle)
        {
            const auto&            h = door.mesh->hinge;
            const float            s = std::sin(angle * 0.5f);
            const RE::NiQuaternion turn(std::cos(angle * 0.5f), h.axis[0] * s, h.axis[1] * s, h.axis[2] * s);
            door.panel->local.rotate = turn.ToRotation() * ClosedRotation(h);
            RE::NiUpdateData update{};
            door.panel->Update(update);
        }

        /// @brief Take the hinge off and keyframe the panel where it stands.
        void Disengage(Door& door)
        {
            if (!door.constraint) return;
            if (::hkpRigidBody* const body = BodyOf(door); door.constraint->getOwner() && body && body->getWorld()) {
                ::bhkWorldLock lock(body->getWorld(), 1);
                body->getWorld()->removeConstraint(door.constraint);
            }
            door.constraint->removeReference();
            door.constraint = nullptr;
            door.hinge      = nullptr;
            door.motorOn    = false;
            door.panel->SetMotionType(RE::hkpMotion::MotionType::kKeyframed, false, true, true);
        }

        /// @return a limited hinge between `body` and the world at the panel's closed pose, with the motor fitted and off; one
        ///         reference, the caller's.
        /// @note   Its angle is the body's right-handed turn about the axis from the closed pose: the sign vanilla's own hinges
        ///         rest by (their rest poses lie inside their limits under this sign and not the other).
        Hinge* MakeHinge(const Door& door)
        {
            auto& heap  = ::hkMemoryRouter::getInstance().heap();
            auto* motor = Engine<RE::hkpPositionConstraintMotor*>(engine::PositionMotor_Ctor, heap.blockAlloc(static_cast<int>(sizeof(RE::hkpPositionConstraintMotor))));
            motor->minForce = -kMotorTorque;
            motor->maxForce = kMotorTorque;

            auto* hinge = Engine<Hinge*>(engine::LimitedHinge_Ctor, heap.blockAlloc(static_cast<int>(sizeof(Hinge))));
            Engine<void>(engine::LimitedHinge_SetMotor, hinge, static_cast<RE::hkpConstraintMotor*>(motor));
            reinterpret_cast<::hkReferencedObject*>(motor)->removeReference();

            const auto&         h      = door.mesh->hinge;
            const RE::NiMatrix3 closed = ClosedRotation(h);
            const RE::NiMatrix3 parent = door.panel->parent ? door.panel->parent->world.rotate : RE::NiMatrix3();
            const RE::NiPoint3  axis{ h.axis[0], h.axis[1], h.axis[2] };
            /// @note Any direction across the axis does, as long as both bodies get the same one at the closed pose.
            const RE::NiPoint3 other = std::fabs(axis.z) < 0.9f ? RE::NiPoint3{ 0, 0, 1 } : RE::NiPoint3{ 1, 0, 0 };
            RE::NiPoint3       across = axis.Cross(other);
            across.Unitize();

            alignas(16) const ::hkVector4 pivotA(0.0f, 0.0f, 0.0f, 0.0f);
            alignas(16) const ::hkVector4 pivotB = Vec(door.panel->world.translate, RE::bhkWorld::GetWorldScale());
            alignas(16) const ::hkVector4 axisA  = Vec(closed.Transpose() * axis);
            alignas(16) const ::hkVector4 axisB  = Vec(parent * axis);
            alignas(16) const ::hkVector4 perpA  = Vec(closed.Transpose() * across);
            alignas(16) const ::hkVector4 perpB  = Vec(parent * across);
            Engine<void>(engine::LimitedHinge_SetInBodySpace, hinge, &pivotA, &pivotB, &axisA, &axisB, &perpA, &perpB);

            hinge->atoms.angLimit.minAngle             = 0.0f;
            hinge->atoms.angLimit.maxAngle             = h.maxAngle + kLimitSlack;
            hinge->atoms.angFriction.maxFrictionTorque = kFrictionTorque;
            return hinge;
        }

        /// @brief Make the panel a simulated body on its hinge.
        /// @return false, the panel keyframed as it was, when the body is in no world or will not switch.
        bool Engage(Door& door)
        {
            if (door.constraint) return true;
            ::hkpRigidBody* const body  = BodyOf(door);
            ::hkpWorld* const     world = body ? body->getWorld() : nullptr;
            if (!world) {
                LOG_WARN("[doors] {:08X}: its panel is in no physics world", door.ref.get() ? door.ref.get()->GetFormID() : 0);
                return false;
            }
            /// @note The quality the switch restores, before it looks for contacts. Havok makes no contact between a keyframed
            ///       quality and a fixed or keyframed one, so the panel never jams on its frame or its other leaf; characters
            ///       and clutter still meet it.
            body->getRigidMotion()->m_savedQualityTypeIndex = HK_COLLIDABLE_QUALITY_KEYFRAMED;
            door.panel->SetMotionType(RE::hkpMotion::MotionType::kDynamic, false, true, true);
            if (body->getMotionType() == ::hkpMotion::MOTION_KEYFRAMED || body->getMotionType() == ::hkpMotion::MOTION_FIXED) {
                LOG_ERROR("[doors] {:08X}: its panel would not switch to a simulated body", door.ref.get() ? door.ref.get()->GetFormID() : 0);
                return false;
            }
            door.hinge      = MakeHinge(door);
            door.constraint = new ::hkpConstraintInstance(body, HK_NULL, reinterpret_cast<::hkpConstraintData*>(door.hinge));
            reinterpret_cast<::hkReferencedObject*>(door.hinge)->removeReference();
            /// @note Not bhkWorld::AddConstraint, which may put it off to a later frame: until then the panel would fall.
            ::bhkWorldLock lock(world, 1);
            world->addConstraint(door.constraint);
            return true;
        }

        void LogHandles(const Door& door, const char* when)
        {
            for (const auto& child : door.panel->GetChildren()) {
                if (!child || !std::string_view(child->name.c_str()).starts_with(kHandlePrefix)) continue;
                const RE::NiPoint3& p = child->world.translate;
                LOG_INFO("[doors]   {}: '{}' at ({:.1f}, {:.1f}, {:.1f}), panel {:.1f} deg", when, child->name.c_str(), p.x, p.y, p.z, AngleOf(door) * kDegrees);
            }
        }

        /// @return the door's record, made or made again for new 3D; null for a reference that is no hinged door.
        Door* Track(RE::TESObjectREFR* ref)
        {
            auto* const base = ref ? ref->GetBaseObject() : nullptr;
            auto* const form = base ? base->As<RE::TESObjectDOOR>() : nullptr;
            auto        mesh = form ? FindHingedMesh(form->GetModel()) : nullptr;
            auto* const root = mesh ? ref->Get3D() : nullptr;
            auto* const node = root ? root->GetObjectByName(RE::BSFixedString(mesh->panel)) : nullptr;
            if (!node || !node->AsNode()) return nullptr;
            Door& door = g_doors[ref->GetFormID()];
            if (door.panel.get() != node->AsNode()) {
                Disengage(door);
                door       = {};
                door.ref   = ref->GetHandle();
                door.panel = RE::NiPointer<RE::NiNode>(node->AsNode());
                door.mesh  = std::move(mesh);
            }
            return &door;
        }

        void Toggle(RE::ObjectRefHandle handle, bool open)
        {
            const RE::NiPointer<RE::TESObjectREFR> ref  = handle.get();
            Door* const                            door = Track(ref.get());
            if (!door) return;
            /// @note A scene's door opens with the clip (FollowScene); a close ends the hold.
            if (door->scene && open) return;
            door->scene.reset();
            const auto& hinge = door->mesh->hinge;
            if (!Engage(*door)) {
                Pose(*door, open ? hinge.openAngle : 0.0f);
                return;
            }
            const float angle = AngleOf(*door);
            if (open) door->drive.Open(hinge, angle);
            else door->drive.Close(hinge, angle);
            LOG_INFO("[doors] {:08X}: {} from {:.1f} deg", ref->GetFormID(), open ? "opening" : "closing", angle * kDegrees);
        }

        bool OnActivate(game::DoorActivate::Next next, RE::TESObjectDOOR* base, RE::TESObjectREFR* target, RE::TESObjectREFR* activator,
                        std::uint8_t arg3, RE::TESBoundObject* object, std::int32_t count)
        {
            const bool wasOpen = target && game::DoorIsOpen(target);
            const bool done    = next(base, target, activator, arg3, object, count);
            if (!done || !target || !base || !FindHingedMesh(base->GetModel())) return done;
            if (const bool open = game::DoorIsOpen(target); open != wasOpen)
                platform::thread::OnGameThread([door = target->GetHandle(), open] { Toggle(door, open); });
            return done;
        }

        /// @brief Advance one simulated panel.
        void Drive(Door& door, RE::FormID id, float dt)
        {
            const auto& hinge   = door.mesh->hinge;
            const float angle   = AngleOf(door);
            const auto  before  = door.drive.Now();
            const auto  command = door.drive.Step(hinge, dt, angle);
            if (command.latch) {
                Disengage(door);
                Pose(door, 0.0f);
                LOG_INFO("[doors] {:08X}: latched from {:.2f} deg", id, angle * kDegrees);
                LogHandles(door, "latched");
                return;
            }
            if (command.motor || command.motor != door.motorOn) {
                ::hkpRigidBody* const body = BodyOf(door);
                ::bhkWorldLock        lock(body->getWorld(), 1);
                if (command.motor != door.motorOn) {
                    Engine<void>(engine::LimitedHinge_SetMotorEnabled, door.hinge, door.constraint, command.motor);
                    door.motorOn = command.motor;
                }
                if (command.motor) {
                    door.hinge->atoms.angMotor.targetAngle = std::clamp(command.target, 0.0f, hinge.maxAngle);
                    body->activate();
                }
            }
            if (before != door.drive.Now()) {
                if (command.blocked) LOG_WARN("[doors] {:08X}: blocked at {:.1f} deg; the motor let go", id, angle * kDegrees);
                else LOG_INFO("[doors] {:08X}: open at {:.1f} deg, swinging free", id, angle * kDegrees);
                LogHandles(door, "let go");
            }
        }

        /// @return when the first annotation `text` (byte-exact) at or after `from` is on the scene's clip; empty for none.
        std::optional<float> AnnotationAt(const sequencer::SceneClock& clock, std::string_view text, float from)
        {
            for (const auto& [time, t] : clock.annotations)
                if (time >= from && t == text) return time;
            return std::nullopt;
        }

        /// @brief The motor finishes the opening from where the panel stands: after the clip's release, or alone.
        void Finish(Door& door, RE::FormID id, const char* why)
        {
            const auto& hinge = door.mesh->hinge;
            if (door.scene) door.scene->finishing = true;
            if (!Engage(door)) {
                Pose(door, hinge.openAngle);
                return;
            }
            door.drive.Open(hinge, AngleOf(door));
            LOG_INFO("[doors] {:08X}: {}; the motor finishes the opening from {:.1f} deg", id, why, AngleOf(door) * kDegrees);
        }

        /// @brief One frame of a door a scene holds: the handle's place to the opener's graph, and the panel after the clip.
        void FollowScene(Door& door, RE::FormID id)
        {
            const auto& hinge = door.mesh->hinge;
            const auto  clock = sequencer::ClockOf(id);
            if (!clock) {
                const bool done = door.scene->finishing;
                door.scene.reset();
                if (!done) Finish(door, id, "its scene ended before the release");
                return;
            }
            if (const RE::NiPointer<RE::Actor> opener = door.scene->opener.get(); opener && door.scene->grip < door.mesh->grips.size()) {
                const auto& at = door.mesh->grips[door.scene->grip].at;
                RE::NiPoint3 handle = door.panel->world * RE::NiPoint3(at[0], at[1], at[2]);   ///< the setter takes a non-const reference
                opener->SetGraphVariableNiPoint3(door.scene->handleVariable, handle);
            }
            if (!clock->released || door.scene->finishing) return;
            const auto grip = AnnotationAt(*clock, kDoorGrip, 0.0f);
            if (!grip) {
                Finish(door, id, "its clip has no DoorGrip");
                return;
            }
            if (clock->time < *grip) return;
            if (!door.constraint && !Engage(door)) {
                door.scene->finishing = true;
                Pose(door, hinge.openAngle);
                return;
            }
            const auto release = AnnotationAt(*clock, kDoorRelease, *grip);
            if (!release || clock->time >= *release || *release <= *grip) {
                Finish(door, id, "the clip let go");
                return;
            }
            door.drive.Follow(hinge, (clock->time - *grip) / (*release - *grip));
        }

        DoorDrawing DrawingOf(const Door& door)
        {
            DoorDrawing d;
            for (const auto& child : door.panel->GetChildren())
                if (child && std::string_view(child->name.c_str()).starts_with(kHandlePrefix)) d.handles.push_back(child->world.translate);
            const auto& h = door.mesh->hinge;
            /// @note The hinge's axis is in the panel's parent space, as MakeHinge hands it to the constraint.
            const RE::NiPoint3 axis{ h.axis[0], h.axis[1], h.axis[2] };
            d.pivot    = door.panel->world.translate;
            d.axis     = door.panel->parent ? door.panel->parent->world.rotate * axis : axis;
            d.reach    = door.panel->worldBound.radius;
            d.angle    = AngleOf(door);
            d.maxAngle = h.maxAngle;
            return d;
        }

        void Tick(float dt)
        {
            std::vector<DoorDrawing> drawings;
            for (auto it = g_doors.begin(); it != g_doors.end();) {
                Door&                                  door = it->second;
                const RE::NiPointer<RE::TESObjectREFR> ref  = door.ref.get();
                RE::NiAVObject* const                  root = ref ? ref->Get3D() : nullptr;
                if (!root || root->GetObjectByName(RE::BSFixedString(door.mesh->panel)) != door.panel.get()) {
                    Disengage(door);
                    it = g_doors.erase(it);
                    continue;
                }
                /// @note Havok drops a constraint with its body. A body that comes back without its hinge would fall.
                if (door.constraint && !door.constraint->getOwner()) {
                    LOG_INFO("[doors] {:08X}: its panel left the physics world; held at {:.1f} deg", it->first, AngleOf(door) * kDegrees);
                    Disengage(door);
                    door.drive = {};
                }
                if (door.scene) FollowScene(door, it->first);
                if (door.constraint) Drive(door, it->first, dt);
                if (DrawingOn()) drawings.push_back(DrawingOf(door));
                ++it;
            }
            if (DrawingOn()) PublishDoors(std::move(drawings));
        }

        /// @brief Actor::Update in PlayerCharacter's own vtable: the game thread, once a frame, not while paused.
        struct PlayerUpdateSlot {
            static constexpr const char* name = "PlayerCharacter::Update";
            static REL::VariantID        Table() { return RE::VTABLE_PlayerCharacter[0]; }
            static std::size_t           Index() { return REL::Relocate<std::size_t>(0xAD, 0xAD, 0xAF); }
        };
        using PlayerUpdate = hooks::VirtualSlot<PlayerUpdateSlot, void(RE::PlayerCharacter*, float)>;

        void OnPlayerUpdate(PlayerUpdate::Next next, RE::PlayerCharacter* player, float dt)
        {
            next(player, dt);
            if (!g_doors.empty()) Tick(dt);
        }

        /// @brief A hinged door's 3D came in: it has no animation to pose it, so an open one is stood open here.
        class LoadedSink final : public RE::BSTEventSink<RE::TESObjectLoadedEvent> {
        public:
            RE::BSEventNotifyControl ProcessEvent(const RE::TESObjectLoadedEvent* event, RE::BSTEventSource<RE::TESObjectLoadedEvent>*) override
            {
                auto* const loaded = event && event->loaded ? RE::TESForm::LookupByID<RE::TESObjectREFR>(event->formID) : nullptr;
                if (auto* const base = loaded ? loaded->GetBaseObject() : nullptr; base && base->Is(RE::FormType::Door))
                    platform::thread::OnGameThread([id = event->formID] {
                        auto* const ref  = RE::TESForm::LookupByID<RE::TESObjectREFR>(id);
                        Door* const door = Track(ref);
                        if (!door || door->constraint) return;
                        const bool open = game::DoorIsOpen(ref);
                        if (open) Pose(*door, door->mesh->hinge.openAngle);
                        LOG_INFO("[doors] {:08X}: loaded {}", id, open ? "open" : "closed");
                        LogHandles(*door, "loaded");
                    });
                return RE::BSEventNotifyControl::kContinue;
            }
        };

        void Start()
        {
            if (!core::debug::On(kFlag)) return;
            static LoadedSink sink;
            RE::ScriptEventSourceHolder::GetSingleton()->AddEventSink<RE::TESObjectLoadedEvent>(&sink);
            LOG_INFO("[doors] physics door test on; handles {}", DrawingOn() ? "drawn on the overlay" : "only logged ([Doors] bDrawHandles is off)");
        }

        [[maybe_unused]] const bool s_start    = platform::startup::OnDataLoaded(&Start, "physics doors");
        [[maybe_unused]] const bool s_activate = game::DoorActivate::Subscribe(&OnActivate, hooks::Priority::Normal, "Doors", kFlag);
        [[maybe_unused]] const bool s_update   = PlayerUpdate::Subscribe(&OnPlayerUpdate, hooks::Priority::Late, "Doors", kFlag);

    }  // namespace

    bool TakeForScene(RE::TESObjectREFR* ref, RE::Actor* opener, std::size_t grip, std::string handleVariable)
    {
        if (!core::debug::On(kFlag) || !ref || !opener) return false;
        Door* const door = Track(ref);
        if (!door) return false;
        /// @note The activation may have set the motor going already (Toggle): the panel is keyframed where it stands.
        Disengage(*door);
        door->drive = {};
        door->scene = SceneHold{ opener->GetHandle(), grip, RE::BSFixedString(handleVariable) };
        LOG_INFO("[doors] {:08X}: held by a scene with {:08X}; it opens with the clip", ref->GetFormID(), opener->GetFormID());
        return true;
    }

}  // namespace CB::feature::doors
