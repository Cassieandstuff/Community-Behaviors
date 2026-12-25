#include "PCH.h"

#include "Scenes.h"

#include "features/Doors/HingedMesh.h"
#include "features/Doors/PhysicsDoor.h"
#include "features/Sequence/SequenceModifier.h"

#include <hky/locomotion/DoorHinge.h>
#include <platform/game/Door.h>
#include <platform/shared/SharedBehaviors.h>
#include <platform/thread/Thread.h>

#include <array>
#include <cmath>
#include <optional>
#include <string>
#include <vector>

/// @file
/// @brief The door sequence: an actor opening a door whose behavior project takes part in a shared behavior that routes
///        "door" plays a Sequencer scene with it (the door the lead, role "door"; the actor role "actor").
/// @note  The engine's own activation runs first and in full: locks, keys, scripts, the open state. A Sequencer door's
///        mesh has no NiControllerManager, so the engine's toggle (0x1401d3ed0) flips the state at once and calls
///        HandleOpen / HandleClose (re-paired-doors.md B1); pathing, scripts and saves see the door open before its
///        animation ends. The graph only shows it.
/// @note  The door's project graph is the content's (DoorTemplate01's pattern): it handles "Open" and "Close", which this
///        sends when no scene plays: a close, an opener that takes no part (a creature, the player in first person), or a
///        scene that could not start.
/// @note  A hinged door (features/Doors, physics_doors) has no graph: it leads the scene as a placed member, on the grip
///        whose face the opener stands before, and its motor follows the opener's clip (doors::TakeForScene). An opener whose graph does not listen for "door"
///        leaves it to the motor alone. The graph door goes with SD-D7.

namespace CB::feature::sequencer {

    namespace {

        namespace game  = platform::game;
        namespace hooks = platform::hooks;
        namespace loc   = hky::locomotion;

        constexpr std::string_view kCategory  = "door";
        constexpr std::string_view kDoorRole  = "door";
        constexpr std::string_view kActorRole = "actor";
        /// @brief How far out from the face the opener stands, in units, while its clip has no `actor` mark track of its own:
        ///        the stand-in (Sequencer.hky, made from vanilla's mt_activatedoor) has none, so the door's mark carries the
        ///        reach to the handle.
        /// @warning Set it to 0 once the door clip carries its own mark, or the opener stands twice as far out.
        constexpr float kStandInReach = 40.0f;
        /// @brief The listener field the grip's place goes in; CB keeps its variable current while the panel turns.
        constexpr std::string_view kHandleField = "handle";

        /// @return the project name of `ref`'s active graph (BShkbAnimationGraph::projectName), empty for none.
        std::string ProjectOf(RE::TESObjectREFR* ref)
        {
            RE::BSTSmartPointer<RE::BSAnimationGraphManager> manager;
            if (!ref || !ref->GetAnimationGraphManager(manager) || !manager || manager->graphs.empty()) return {};
            const std::uint32_t active = manager->GetRuntimeData().activeGraph;
            const auto&         graph  = manager->graphs[active < manager->graphs.size() ? active : 0];
            return graph && graph->projectName.c_str() ? std::string(graph->projectName.c_str()) : std::string();
        }

        /// @return the hinged mesh of `door`'s base; null when it is not one.
        std::shared_ptr<const doors::HingedMesh> HingedOf(const RE::TESObjectREFR* door)
        {
            const auto* base = door ? door->GetBaseObject() : nullptr;
            const auto* form = base ? base->As<RE::TESObjectDOOR>() : nullptr;
            return form ? doors::FindHingedMesh(form->GetModel()) : nullptr;
        }

        /// @brief Where a hinged door leads its scene from: the mark on the grip `opener` stands before, upright, and the
        ///        opener's fields: `side`, that grip's index, and `handle`, its place (world, w 0).
        struct DoorMark {
            loc::Bone                                                      mark;
            std::vector<std::pair<std::string, loc::SeqValue>>             fields;
            std::size_t                                                    face = 0;   ///< the grip's index
        };

        /// @return `door`'s mark for `opener`; empty when its panel is not loaded or it has no grip.
        std::optional<DoorMark> MarkOf(RE::TESObjectREFR& door, const doors::HingedMesh& mesh, const RE::TESObjectREFR& opener)
        {
            RE::NiAVObject* const root  = door.Get3D();
            RE::NiAVObject* const panel = root ? root->GetObjectByName(RE::BSFixedString(mesh.panel)) : nullptr;
            if (!panel || mesh.grips.empty()) return std::nullopt;
            const RE::NiTransform&     world = panel->world;
            std::vector<loc::DoorGrip> grips;
            grips.reserve(mesh.grips.size());
            for (const loc::DoorGrip& g : mesh.grips) {
                const RE::NiPoint3 at  = world * RE::NiPoint3(g.at[0], g.at[1], g.at[2]);
                const RE::NiPoint3 out = world.rotate * RE::NiPoint3(g.out[0], g.out[1], g.out[2]);
                grips.push_back({ { at.x, at.y, at.z }, { out.x, out.y, out.z } });
            }
            const RE::NiPoint3 o    = opener.GetPosition();
            const std::size_t  face = loc::FaceOf(grips, { o.x, o.y, o.z });
            auto               mark = loc::GripMark(grips[face], { 0.0f, 0.0f, 1.0f });
            if (!mark) return std::nullopt;
            if (const float flat = std::hypot(grips[face].out[0], grips[face].out[1]); flat > 1e-4f) {
                mark->t[0] += grips[face].out[0] / flat * kStandInReach;
                mark->t[1] += grips[face].out[1] / flat * kStandInReach;
            }
            const auto& at = grips[face].at;
            return DoorMark{ *mark,
                             { { "side", static_cast<std::int32_t>(face) }, { std::string(kHandleField), std::array<float, 4>{ at[0], at[1], at[2], 0.0f } } },
                             face };
        }

        /// @brief A hinged door opened by `opener`: a scene when the opener listens for "door", else the motor alone.
        void PlayHinged(RE::TESObjectREFR& door, const doors::HingedMesh& mesh, RE::TESObjectREFR* opener)
        {
            auto* const actor = opener ? opener->As<RE::Actor>() : nullptr;
            if (!actor) return;
            const platform::shared::Participation part = platform::shared::Find(ProjectOf(actor), kCategory);
            if (!part || !part.shared->listener || !sequence::Listening(actor, part.shared->listener->channel, kCategory)) return;
            auto mark = MarkOf(door, mesh, *actor);
            if (!mark) {
                LOG_INFO("[sequencer] door {:08X}: no grip to lead from; its motor opens it alone", door.GetFormID());
                return;
            }
            const std::size_t face = mark->face;
            SceneMember       lead{ &door, std::string(kDoorRole), true, mark->mark };
            SceneMember       who{ actor, std::string(kActorRole), false };
            who.fields = std::move(mark->fields);
            if (!StartScene({ std::move(lead), std::move(who) }, *part.shared, kCategory)) {
                LOG_INFO("[sequencer] door {:08X}: no scene with {:08X}; its motor opens it alone", door.GetFormID(), actor->GetFormID());
                return;
            }
            std::string handleVariable;
            for (const auto& [field, variable] : part.shared->listener->fields)
                if (field == kHandleField) handleVariable = variable;
            if (!doors::TakeForScene(&door, actor, face, std::move(handleVariable)))
                LOG_WARN("[sequencer] door {:08X}: in a scene, but the physics door does not follow it", door.GetFormID());
        }

        /// @pre The game thread.
        void Play(RE::ObjectRefHandle doorHandle, RE::ObjectRefHandle openerHandle, bool open)
        {
            const RE::NiPointer<RE::TESObjectREFR> door = doorHandle.get();
            if (!door) return;
            if (const auto mesh = HingedOf(door.get())) {
                if (open) PlayHinged(*door, *mesh, openerHandle.get().get());
                return;
            }
            const platform::shared::Participation part = platform::shared::Find(ProjectOf(door.get()), kCategory);
            if (!part) return;
            if (!open) {
                door->NotifyAnimationGraph("Close");
                return;
            }
            const RE::NiPointer<RE::TESObjectREFR> opener = openerHandle.get();
            if (opener && opener->Is(RE::FormType::ActorCharacter) &&
                platform::shared::Find(ProjectOf(opener.get()), kCategory).shared == part.shared &&
                StartScene({ { door.get(), std::string(kDoorRole), true }, { opener.get(), std::string(kActorRole), false } },
                           *part.shared, kCategory))
                return;
            door->NotifyAnimationGraph("Open");
        }

        bool OnActivate(game::DoorActivate::Next next, RE::TESObjectDOOR* base, RE::TESObjectREFR* target, RE::TESObjectREFR* activator,
                        std::uint8_t arg3, RE::TESBoundObject* object, std::int32_t count)
        {
            const bool wasOpen = target && game::DoorIsOpen(target);
            const bool done    = next(base, target, activator, arg3, object, count);
            if (!done || !target || target->extraList.HasType(RE::ExtraDataType::kTeleport)) return done;
            const bool open = game::DoorIsOpen(target);
            if (open == wasOpen) return done;
            if (!HingedOf(target) && !platform::shared::Find(ProjectOf(target), kCategory)) return done;
            /// @note Next frame, on the game thread: an NPC's activation may run inside its AI update.
            platform::thread::OnGameThread([door = target->GetHandle(), opener = activator ? activator->GetHandle() : RE::ObjectRefHandle(),
                                            open] { Play(door, opener, open); });
            return done;
        }

        [[maybe_unused]] const bool s_doorActivate = game::DoorActivate::Subscribe(&OnActivate, hooks::Priority::Normal, "Sequencer");

    }  // namespace

}  // namespace CB::feature::sequencer
