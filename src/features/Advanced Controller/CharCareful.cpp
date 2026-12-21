#include "PCH.h"

#include "CharCareful.h"

#include "features/Advanced Input/Actions.h"

#include <core/debug/DebugFlags.h>
#include <core/debug/Settings.h>
#include <core/ui/UiInput.h>
#include <platform/game/Player.h>
#include <platform/hooks/VirtualSlot.h>

#include <atomic>

namespace CB::feature::controller::careful {

    namespace {
        namespace hooks = platform::hooks;

        std::atomic<bool>& OnFlag()
        {
            static std::atomic<bool> on{ core::debug::FlagOn("char_careful") };
            return on;
        }
        std::atomic<bool> g_held{ false };

        bool Away(const RE::PlayerCharacter* player) { return player && player->Is3DLoaded() && !player->AsActorState()->IsWeaponDrawn(); }

        void Tick()
        {
            const bool held = On() && Away(RE::PlayerCharacter::GetSingleton()) && input::ButtonDown(input::kAttackLeft);
            if (g_held.exchange(held, std::memory_order_relaxed) == held) return;
            static int lines = 0;
            if (lines++ < 40) LOG_INFO("careful: {}", held ? "the trigger is held: she walks, and takes the next thing there is" : "let go: by flow again");
        }
        [[maybe_unused]] const bool s_dispatch = core::ui::AfterInputDispatch(&Tick, "Careful", "char_careful");

        /// @brief PlayerInputHandler::ProcessButton of the attack keys' handler.
        struct AttackSlot {
            static constexpr const char* name = "AttackBlockHandler::ProcessButton";
            static REL::VariantID        Table() { return RE::VTABLE_AttackBlockHandler[0]; }
            static std::size_t           Index() { return platform::game::PlayerInputHandler_ProcessButtonSlot(); }
        };
        using Attack = hooks::VirtualSlot<AttackSlot, void(RE::AttackBlockHandler*, RE::ButtonEvent*, RE::PlayerControlsData*)>;

        /// @note The whole press or none of it: one begun with the weapons away is not the game's at its release either.
        void OnAttack(Attack::Next next, RE::AttackBlockHandler* handler, RE::ButtonEvent* event, RE::PlayerControlsData* data)
        {
            static bool ours  = false;   ///< the main thread's
            const auto* names = RE::UserEvents::GetSingleton();
            if (!event || !names || event->QUserEvent() != names->leftAttack) return next(handler, event, data);
            if (event->IsDown()) ours = On() && Away(RE::PlayerCharacter::GetSingleton());
            if (!ours) return next(handler, event, data);
            if (event->IsUp()) ours = false;
        }
        [[maybe_unused]] const bool s_attack = Attack::Subscribe(&OnAttack, hooks::Priority::Normal, "Careful", "char_careful");
    }

    bool On() { return OnFlag().load(std::memory_order_relaxed); }
    void SetOn(bool on)
    {
        if (OnFlag().exchange(on, std::memory_order_relaxed) == on) return;
        core::debug::SetValue("Character", "bCarefulTrigger", on ? "true" : "false");
        LOG_INFO("config: the careful trigger is {}", on ? "on" : "off");
    }
    bool Held() { return g_held.load(std::memory_order_relaxed); }

}  // namespace CB::feature::controller::careful
