#pragma once

#include <PCH.h>

#include <cstdint>

/// @file
/// @brief Game functions of the player's sprint and jump, declared so features can call them and Override<&fn> them.
/// @note Free functions with the object first: the classes are CommonLib's (RE::), which this does not re-declare.
/// @note The sprint REQUEST is PlayerCharacter::GetPlayerFlags().isSprinting (+0xbe5 bit 0 on 1.6.1170, +0xbed on
///       1.7.104): SprintHandler::ProcessButton flips it on a press only (a toggle; it refuses a start at stamina <= 0),
///       nothing clears it on release. Whether the actor sprints is a separate thing: PlayerCharacter_IsSyncSprintState.

namespace CB::platform::game {

    /// @brief The default objects PlayerControls_DoAction runs (BGSDefaultObjectManager indices).
    constexpr std::int32_t kActionSprintStart = 0x41;
    constexpr std::int32_t kActionSprintStop  = 0x42;

    /// @brief The player's per-frame sprint evaluator: turns the request bit into SprintStart / SprintStop actions.
    /// @note Vanilla works on the controlling actor (Actor::GetControllingActor: the player, or the mount) and allows a
    ///       sprint iff the request bit && (sprinting || IsRunning || IsBlocking) && not falling hard (in air, vertical
    ///       speed past a threshold) && !IsOverEncumbered && (sync-sprinting || not attacking) && PlayerControls
    ///       prevMoveVec inside a ~30 deg forward cone && stamina > 0. Any failure CLEARS the request bit. When the
    ///       verdict differs from PlayerCharacter_IsSyncSprintState it calls PlayerControls_DoAction(start/stop, 2).
    void PlayerCharacter_UpdateSprintRequest(RE::PlayerCharacter* player);

    /// @brief Whether `actor` sprints as its graph has it: graph int iSyncSprintState > 0.
    bool PlayerCharacter_IsSyncSprintState(RE::Actor* actor);

    /// @brief Runs the default-object action `defaultObject` (kActionSprintStart, ...) on the player.
    /// @return whether the action was taken.
    bool PlayerControls_DoAction(RE::PlayerControls* controls, std::int32_t defaultObject, std::int32_t priority);

    /// @brief The jump key's handler (vtable slot 4).
    /// @note Off a flying mount, on a press (value != 0, held 0): needs the character controller's kCanJump flag or a
    ///       mount, then calls Actor_Jump ONLY if !PlayerCharacter_IsSyncSprintState && !ActorState sprinting — the
    ///       one "no jump while sprinting" rule. A flying mount takes other branches.
    void JumpHandler_ProcessButton(RE::JumpHandler* handler, RE::ButtonEvent* event, RE::PlayerControlsData* data);

    /// @brief Makes `actor` jump: for the player, PlayerControls_DoAction(0x38, 2), then the controller's jump impulse.
    /// @note On a mount the controlling actor is the mount: its graph gets the jump action (the horse's JumpStart clip)
    ///       and no controller impulse is given; the clip's jump event gives it (JumpAnimEventHandler_Execute).
    void Actor_Jump(RE::Actor* actor);

    /// @brief The anim-event handler a jump clip's event runs (IHandlerFunctor<Actor, BSFixedStringCI>, slot 2): for an
    ///        actor not on a mount, the controller's jump request (wanted state Jumping, height fJumpHeightMin x scale,
    ///        times the swimming mult while swimming). Always true.
    /// @note The horse graph's JumpStart clips raise "jumpBegin" 0.467 s in (0.333 s from a sprint); that this event
    ///       reaches this handler is inferred (actorresponse.txt unread).
    bool JumpAnimEventHandler_Execute(void* handler, RE::Actor* actor, const void* parameter);

    /// @brief Per actor, from Actor::Update: while sprinting (not mounted; NPCs only as player teammates) damages
    ///        Stamina by Actor_SprintStaminaDrain; its tail syncs ActorState sprinting from a graph bool.
    /// @warning The tail must keep running: an override that skips `next` leaves the sprint flag out of sync.
    void Actor_UpdateSprint(RE::Actor* actor);

    /// @brief Stamina a sprint costs over `deltaTime` seconds:
    ///        (fSprintStaminaWeightMult * equippedWeight + fSprintStaminaWeightBase) * deltaTime * fSprintStaminaDrainMult.
    /// @note Its only caller is Actor_UpdateSprint.
    float Actor_SprintStaminaDrain(float equippedWeight, float deltaTime);

    /// @brief Activates what the player has selected: the short press of Activate, run on its release
    ///        (ActivateHandler::ProcessButton, its only caller; held 0.2 s or longer, the game carries the object instead).
    /// @note Reads CrosshairPickData's target when it runs (with none, what is grabbed or ridden), so a delayed call takes
    ///       whatever is selected by then. Then the perk entry point that may offer a choice menu (harvest, steal), else
    ///       TESObjectREFR::ActivateRef(player, 0, nullptr, its count, false); a menu sound when nothing was activated.
    void PlayerCharacter_ActivatePickRef(RE::PlayerCharacter* player);

    /// @brief What the crosshair is on: clears `pick`, casts from `from` along `along`, and writes its target, grabPickRef and collisionPoint.
    /// @note  Once a frame in the player's update; PickCrosshairReference is its only caller. Better Third Person Selection patches the place where it
    ///        writes the target and does its own scan there, so both are inside this call.
    /// @note  It does not look at a reference's activation block; ActivateRef does.
    void CrosshairPickData_Pick(RE::CrosshairPickData* pick, RE::bhkWorld* world, const RE::NiPoint3* from, const RE::NiPoint3* along);

    /// @brief Whether what the pick hit can be the target: it has a name, and is not one of the base types that never are.
    /// @note  Asked only by CrosshairPickData_Pick, of the best its rays and its cast each found; a no leaves the other one, or nothing.
    bool CrosshairPickData_CanTarget(RE::CrosshairPickData* pick, RE::TESObjectREFR* ref);

}  // namespace CB::platform::game
