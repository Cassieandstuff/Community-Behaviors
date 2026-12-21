#include "PCH.h"

#include "Actions.h"
#include "Timeline.h"

#include <core/debug/Settings.h>
#include <platform/game/Player.h>
#include <platform/hooks/Override.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <string>

/// @file
/// @brief Vanilla's melee attacks on the actions list. The attack keys' handler (AttackBlockHandler) asks for an attack
///        through PlayerControls_DoAction, which runs the action's TESActionData (the idle tree picks the attack, sends
///        its event, sets the attack data) and drops the press when that is refused: a press a few frames before an
///        attack's chain window opens is lost. Here a refused attack becomes a request instead, sent again through the
///        same call each input dispatch until the engine takes it or its window runs out.
/// @note  Only melee hands (a melee weapon or fists): a bow or crossbow draws on the press and fires on the release, and
///        a draw sent after its release would hold the arrow forever. A shield's block and spells take other paths.
/// @note  Settings in settings.ini [Actions]: bBufferAttacks (default true), fAttackBufferWindow (0.3 s),
///        fAttackStickMemory (0.1 s).

namespace CB::feature::input {

    namespace {

        namespace game  = platform::game;
        namespace hooks = platform::hooks;
        namespace dbg   = CB::core::debug;
        using DoAction  = hooks::Override<&game::PlayerControls_DoAction>;

        enum class Hand { Left, Right, Both };

        struct Vanilla {
            const char*  name;
            std::int32_t defaultObject;   ///< BGSDefaultObjectManager index (RE::DEFAULT_OBJECT)
            Hand         hand;
            int          priority;        ///< below the dodge's 100; a power attack replaces a waiting light one
        };

        constexpr Vanilla kVanilla[] = {
            { "RightAttack", 49, Hand::Right, 50 },      { "LeftAttack", 45, Hand::Left, 50 },
            { "DualAttack", 53, Hand::Both, 50 },        { "RightPowerAttack", 70, Hand::Right, 60 },
            { "LeftPowerAttack", 69, Hand::Left, 60 },   { "DualPowerAttack", 71, Hand::Both, 60 },
        };
        constexpr int kCount = static_cast<int>(std::size(kVanilla));

        /// @brief The priority vanilla's attack handler asks with.
        constexpr std::int32_t kHandlerPriority = 2;

        struct Settings {
            bool  buffer      = true;
            float window      = 0.3f;
            float stickMemory = 0.1f;
        };

        float ReadFloat(std::string_view key, float def, float lo, float hi)
        {
            const std::string v = dbg::Value("Actions", key);
            if (v.empty()) return def;
            char*       end = nullptr;
            const float f   = std::strtof(v.c_str(), &end);
            return end != v.c_str() && std::isfinite(f) ? std::clamp(f, lo, hi) : def;
        }

        const Settings& Current()
        {
            static const Settings s = [] {
                Settings r;
                const std::string b = dbg::Value("Actions", "bBufferAttacks");
                if (b == "0" || b == "false" || b == "False") r.buffer = false;
                r.window      = ReadFloat("fAttackBufferWindow", r.window, 0.0f, 1.0f);
                r.stickMemory = ReadFloat("fAttackStickMemory", r.stickMemory, 0.0f, 0.5f);
                return r;
            }();
            return s;
        }

        ActionId g_ids[kCount] = {};
        /// @brief Set while the actions list sends one of these, so its own call is not taken for a new press.
        bool     g_sending     = false;

        int IndexOf(ActionId id)
        {
            for (int i = 0; i < kCount; ++i)
                if (g_ids[i] == id) return i;
            return -1;
        }

        int IndexOfObject(std::int32_t defaultObject)
        {
            for (int i = 0; i < kCount; ++i)
                if (kVanilla[i].defaultObject == defaultObject) return i;
            return -1;
        }

        bool MeleeHand(RE::PlayerCharacter* player, bool left)
        {
            RE::TESForm* form = player->GetEquippedObject(left);
            if (!form) return true;
            auto* weapon = form->As<RE::TESObjectWEAP>();
            return weapon && weapon->IsMelee();
        }

        bool Melee(RE::PlayerCharacter* player, Hand hand)
        {
            switch (hand) {
            case Hand::Left:  return MeleeHand(player, true);
            case Hand::Right: return MeleeHand(player, false);
            case Hand::Both:  return MeleeHand(player, true) && MeleeHand(player, false);
            }
            return false;
        }

        /// @note Vanilla's refused action flashes the stamina meter when stamina is out: a request sent each dispatch
        ///       would flash it every frame, so it waits for stamina instead.
        const char* Refusal(RE::PlayerCharacter* player, const Request&)
        {
            auto* ui = RE::UI::GetSingleton();
            if (!player->Is3DLoaded()) return "no 3D";
            if (ui && ui->GameIsPaused()) return "a menu is open";
            if (player->AsActorValueOwner()->GetActorValue(RE::ActorValue::kStamina) <= 0.0f) return "out of stamina";
            return "";
        }

        std::string Payload(RE::PlayerCharacter*, const Request& r)
        {
            const int i = IndexOf(r.action);
            return i < 0 ? std::string() : std::string(kVanilla[i].name);
        }

        bool Send(RE::PlayerCharacter*, const Request& r)
        {
            const int i = IndexOf(r.action);
            if (i < 0) return false;
            g_sending        = true;
            const bool taken = game::PlayerControls_DoAction(RE::PlayerControls::GetSingleton(), kVanilla[i].defaultObject, kHandlerPriority);
            g_sending        = false;
            return taken;
        }

        [[maybe_unused]] const bool s_registered = [] {
            for (int i = 0; i < kCount; ++i) g_ids[i] = RegisterAction({ kVanilla[i].name, {}, kVanilla[i].priority, &Refusal, nullptr, &Payload, nullptr, &Send });
            return true;
        }();

        /// @brief A refused melee attack from the attack keys becomes a request; a taken one drops any of these still
        ///        waiting, so an older press does not follow it.
        bool OnDoAction(DoAction::Next next, RE::PlayerControls* controls, std::int32_t defaultObject, std::int32_t priority)
        {
            const bool taken = next(controls, defaultObject, priority);
            const int  i     = IndexOfObject(defaultObject);
            if (i < 0 || g_sending) return taken;
            auto* player = RE::PlayerCharacter::GetSingleton();
            if (taken) {
                for (const ActionId id : g_ids) CancelAction(id);
                RecordAction(ActionMoment(g_ids[i]), hky::locomotion::HistoryPhase::Taken);
                return taken;
            }
            const Settings& s = Current();
            if (s.buffer && player && Melee(player, kVanilla[i].hand)) PressAction(g_ids[i], { s.window, false, s.stickMemory, false });
            return taken;
        }

        [[maybe_unused]] const bool s_hook = DoAction::Subscribe(&OnDoAction, hooks::Priority::Normal, "Advanced Input attack buffer", "adv_input");

    }  // namespace

}  // namespace CB::feature::input
