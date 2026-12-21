#include "PCH.h"

#include "Scenes.h"

#include <platform/game/Door.h>
#include <platform/shared/SharedBehaviors.h>
#include <platform/thread/Thread.h>

#include <string>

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

namespace CB::feature::sequencer {

    namespace {

        namespace game  = platform::game;
        namespace hooks = platform::hooks;

        constexpr std::string_view kCategory  = "door";
        constexpr std::string_view kDoorRole  = "door";
        constexpr std::string_view kActorRole = "actor";

        /// @return the project name of `ref`'s active graph (BShkbAnimationGraph::projectName), empty for none.
        std::string ProjectOf(RE::TESObjectREFR* ref)
        {
            RE::BSTSmartPointer<RE::BSAnimationGraphManager> manager;
            if (!ref || !ref->GetAnimationGraphManager(manager) || !manager || manager->graphs.empty()) return {};
            const std::uint32_t active = manager->GetRuntimeData().activeGraph;
            const auto&         graph  = manager->graphs[active < manager->graphs.size() ? active : 0];
            return graph && graph->projectName.c_str() ? std::string(graph->projectName.c_str()) : std::string();
        }

        /// @pre The game thread.
        void Play(RE::ObjectRefHandle doorHandle, RE::ObjectRefHandle openerHandle, bool open)
        {
            const RE::NiPointer<RE::TESObjectREFR> door = doorHandle.get();
            if (!door) return;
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
                           *part.shared, *part.shared->RouteOf(kCategory)))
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
            if (!platform::shared::Find(ProjectOf(target), kCategory)) return done;
            /// @note Next frame, on the game thread: an NPC's activation may run inside its AI update.
            platform::thread::OnGameThread([door = target->GetHandle(), opener = activator ? activator->GetHandle() : RE::ObjectRefHandle(),
                                            open] { Play(door, opener, open); });
            return done;
        }

        [[maybe_unused]] const bool s_doorActivate = game::DoorActivate::Subscribe(&OnActivate, hooks::Priority::Normal, "Sequencer");

    }  // namespace

}  // namespace CB::feature::sequencer
