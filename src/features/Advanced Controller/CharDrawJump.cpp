#include "PCH.h"

#include "CharGround.h"

#include <platform/game/Player.h>
#include <platform/hooks/Override.h>

#include <atomic>

/// @file
/// @brief The player jumps while her weapon is being drawn or put away, as she already draws one in the air.
/// @note  What refuses it (AE 1.6.1170): not the jump key's handler (0x14079f380), which checks no weapon state, but
///        Actor::Jump (0x1406626f0). For the player it asks for the controller's jump only when PlayerControls' jump
///        action (0x38) is accepted, and while a weapon goes out or away that action is refused. Advanced Locomotion's
///        graph hears no jump event at all (its 0_master patch deletes the root's jump wildcards; the pose search plays
///        the jump from the chooser's airborne mode), so the refusal is in the action's own checks, not in the graph.
/// @note  So the jump is asked of the controller directly, as the action would have, only while the draw or sheathe runs
///        and only where CB's ground states run her: every other refusal (a mount, a synced scene, no kCanJump) stands.

namespace CB::feature::controller {

    namespace {

        namespace hooks = platform::hooks;
        namespace game  = platform::game;
        using Jump      = hooks::Override<&game::Actor_Jump>;

        std::atomic<int> g_logs{ 0 };

        float GmstFloat(const char* name, float def)
        {
            auto*        gmst = RE::GameSettingCollection::GetSingleton();
            RE::Setting* s    = gmst ? gmst->GetSetting(name) : nullptr;
            return s ? s->GetFloat() : def;
        }

        bool DrawsOrSheathes(const RE::Actor& actor)
        {
            using W = RE::WEAPON_STATE;
            const W w = actor.AsActorState()->GetWeaponState();
            return w == W::kWantToDraw || w == W::kDrawing || w == W::kWantToSheathe || w == W::kSheathing;
        }

        void OnJump(Jump::Next next, RE::Actor* actor)
        {
            next(actor);
            auto* player = RE::PlayerCharacter::GetSingleton();
            if (!actor || actor != player || player->IsOnMount() || !DrawsOrSheathes(*player)) return;
            auto* ctrl = reinterpret_cast<::bhkCharacterController*>(player->GetCharController());
            if (!ctrl || !IsManaged(*ctrl) || !(ctrl->m_flags & kCanJump) || ctrl->m_wantState == ::HK_CHARACTER_JUMPING) return;
            static const float height = GmstFloat("fJumpHeightMin", 76.0f);
            constexpr float    kHavokPerGame = 1.0f / 69.99125f;
            ctrl->m_jumpHeight = height * player->GetScale() * kHavokPerGame;
            ctrl->m_wantState  = ::HK_CHARACTER_JUMPING;
            if (g_logs.fetch_add(1, std::memory_order_relaxed) < 10)
                LOG_INFO("jump: the game refused it while her weapon {} (state {}); asked of the controller",
                         static_cast<int>(player->AsActorState()->GetWeaponState()) <= 2 ? "comes out" : "goes away",
                         static_cast<int>(player->AsActorState()->GetWeaponState()));
        }

        [[maybe_unused]] const bool s_jump = Jump::Subscribe(&OnJump, hooks::Priority::Normal, "CharDrawJump", "char_movement_model");

    }  // namespace

}  // namespace CB::feature::controller
