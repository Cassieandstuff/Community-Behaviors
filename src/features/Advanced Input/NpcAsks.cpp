#include "PCH.h"

#include "History.h"

#include <core/debug/Settings.h>
#include <platform/game/Combat.h>
#include <platform/game/DefaultObjects.h>
#include <platform/hooks/Override.h>

#include <atomic>
#include <cmath>
#include <iterator>

/// @file
/// @brief What an NPC asks for in a fight, in its history like the player's presses (IB-8): its AI's attacks, power attacks
///        and blocks as Asked, then Taken or Refused, under the names the player's have. A question on a clip (`was a power
///        attack asked just now?`) then reads the same for both.
/// @note  Every actor but the player, creatures too: they attack by the same actions. The player's come from the keys
///        (VanillaActions.cpp).
/// @note  The heading is where its target is, as the player's is where the stick points.

namespace CB::feature::input {

    namespace {

        namespace game  = platform::game;
        namespace hooks = platform::hooks;
        using Phase     = hky::locomotion::HistoryPhase;
        using RunAction = hooks::Override<&game::ActorMediator_RunAction>;

        struct Ask {
            const char*   name;
            std::uint16_t slot;   ///< the action's default object (RE::DEFAULT_OBJECT), the same in every build
            MomentId      moment;
        };
        /// @note The names VanillaActions.cpp registers for the player: the same name gives the same id.
        const Ask kAsks[] = {
            { "RightAttack", 49, RegisterMoment("RightAttack") },           { "LeftAttack", 45, RegisterMoment("LeftAttack") },
            { "DualAttack", 53, RegisterMoment("DualAttack") },             { "RightPowerAttack", 70, RegisterMoment("RightPowerAttack") },
            { "LeftPowerAttack", 69, RegisterMoment("LeftPowerAttack") },   { "DualPowerAttack", 71, RegisterMoment("DualPowerAttack") },
        };
        const Ask     kBlockAsk{ "Block", 45, RegisterMoment("Block") };
        constexpr int kLeftAttack = 1;   ///< kAsks'

        /// @brief Game seconds in which an ask of the same kind, refused, is the same one still: an AI tries again each update.
        constexpr float kSameAsk = 0.2f;
        constexpr int   kMaxLogs = 400;
        std::atomic<int> g_logs{ 0 };

        /// @brief Whether this thread is inside an action already: the engine may run the same one a second time within itself.
        thread_local bool t_inside = false;

        const RE::TESObjectWEAP* WeaponIn(const RE::Actor& actor, bool left)
        {
            const RE::TESForm* form = actor.GetEquippedObject(left);
            return form ? form->As<RE::TESObjectWEAP>() : nullptr;
        }
        bool MeleeHand(const RE::Actor& actor, bool left)
        {
            const RE::TESForm* form = actor.GetEquippedObject(left);
            if (!form) return true;
            const auto* weapon = form->As<RE::TESObjectWEAP>();
            return weapon && weapon->IsMelee();
        }

        /// @brief The left hand's action is a block unless that hand has a weapon of its own, or neither has one (fists).
        bool LeftBlocks(const RE::Actor& actor)
        {
            const RE::TESObjectWEAP* const right = WeaponIn(actor, false);
            if (right && (right->IsTwoHandedSword() || right->IsTwoHandedAxe())) return true;
            const RE::TESForm* const left = actor.GetEquippedObject(true);
            if (!left) return right != nullptr;
            return left->IsArmor() || left->Is(RE::FormType::Light);
        }

        /// @brief What `action` asks `actor` for, or null for anything not recorded: idles, spells, bows.
        const Ask* AskOf(const RE::Actor& actor, const RE::BGSAction* action)
        {
            if (!action) return nullptr;
            for (int i = 0; i < static_cast<int>(std::size(kAsks)); ++i) {
                if (game::DefaultObjectOf<RE::BGSAction>({ kAsks[i].slot, kAsks[i].slot, static_cast<RE::DefaultObjectID>(kAsks[i].slot) }) != action) continue;
                if (i == kLeftAttack && LeftBlocks(actor)) return &kBlockAsk;
                const std::string_view name = kAsks[i].name;
                const bool left = name.starts_with("Left"), both = name.starts_with("Dual");
                return (both ? MeleeHand(actor, true) && MeleeHand(actor, false) : MeleeHand(actor, left)) ? &kAsks[i] : nullptr;
            }
            return nullptr;
        }

        float HeadingToTarget(const RE::Actor& actor)
        {
            const auto target = actor.GetActorRuntimeData().currentCombatTarget.get();
            if (!target) return actor.GetHeading(false);
            const RE::NiPoint3 to = target->GetPosition() - actor.GetPosition();
            return std::atan2(to.x, to.y);
        }

        bool OnRunAction(RunAction::Next next, void* mediator, RE::TESActionData* action)
        {
            const auto* actor = !t_inside && action && action->source ? action->source->As<RE::Actor>() : nullptr;
            const bool  test  = action && (action->flags & 1) != 0;
            const Ask*  ask   = actor && !test && actor != RE::PlayerCharacter::GetSingleton() ? AskOf(*actor, action->action) : nullptr;
            if (!ask) return next(mediator, action);

            /// @note Asked goes in before the graph is sent anything: whoever answers there finds it.
            bool again = false;
            ReadHistory(actor, [&](const hky::locomotion::ActionHistory& h, double now) { again = h.Within(ask->moment, Phase::Refused, now, kSameAsk); });
            if (!again) RecordFor(actor, ask->moment, Phase::Asked, 0, HeadingToTarget(*actor));
            t_inside         = true;
            const bool taken = next(mediator, action);
            t_inside         = false;
            if (taken || !again) RecordFor(actor, ask->moment, taken ? Phase::Taken : Phase::Refused);

            static const bool logs = core::debug::On("logs.npc-asks");
            if (logs && (taken || !again) && g_logs.fetch_add(1, std::memory_order_relaxed) < kMaxLogs)
                LOG_INFO("asks: {} ({:08X}) {} - {}", actor->GetName(), actor->GetFormID(), ask->name, taken ? "taken" : "refused");
            return taken;
        }

        [[maybe_unused]] const bool s_action = RunAction::Subscribe(&OnRunAction, hooks::Priority::Normal, "NPC asks", "adv_input");

    }  // namespace

}  // namespace CB::feature::input
