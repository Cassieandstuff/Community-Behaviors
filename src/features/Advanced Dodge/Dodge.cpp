#include "PCH.h"

#include "Dodge.h"

#include <platform/game/Player.h>
#include <platform/hooks/VirtualSlot.h>
#include <core/debug/Settings.h>
#include <features/Advanced Controller/CharMovementModel.h>
#include <features/Advanced Controller/CharRail.h>
#include <features/Advanced Input/Actions.h>
#include <hky/locomotion/ActionBuffer.h>
#include <hky/locomotion/Movement.h>
#include <core/ui/UiInput.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <format>
#include <mutex>

/// @file
/// @brief The dodge input behind Dodge.h, run after each input dispatch (core/ui/UiInput.h): after Advanced Input
///        recorded the frame and the game's sinks (PlayerControls) rebuilt the move input from it.

namespace CB::feature::dodge {

    namespace {

        namespace loco  = hky::locomotion;
        namespace dbg   = CB::core::debug;

        constexpr std::string_view kSection = "Dodge";
        /// @brief SKSE's key code convention for settings.ini: scan codes below it, mouse buttons from it.
        constexpr std::uint32_t    kMouseBase = 256;
        constexpr float            kRadToDeg  = 57.2957795f;

        double Now() { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); }

        float ReadFloat(std::string_view key, float def)
        {
            const std::string v = dbg::Value(kSection, key);
            if (v.empty()) return def;
            char*       end = nullptr;
            const float f   = std::strtof(v.c_str(), &end);
            return end != v.c_str() && std::isfinite(f) ? f : def;
        }

        long ReadInt(std::string_view key, long def)
        {
            const std::string v = dbg::Value(kSection, key);
            if (v.empty()) return def;
            char*      end = nullptr;
            const long i   = std::strtol(v.c_str(), &end, 0);
            return end != v.c_str() ? i : def;
        }

        bool ReadBool(std::string_view key, bool def)
        {
            const std::string v = dbg::Value(kSection, key);
            if (v == "1" || v == "true" || v == "True") return true;
            if (v == "0" || v == "false" || v == "False") return false;
            return def;
        }

        Settings Load()
        {
            Settings s;
            s.trigger         = static_cast<loco::DodgeTrigger>(std::clamp<long>(ReadInt("iTrigger", static_cast<long>(s.trigger)), 0, 3));
            s.tapMaxHold      = std::clamp(ReadFloat("fTapMaxHold", s.tapMaxHold), 0.05f, 1.0f);
            s.doubleTapWindow = std::clamp(ReadFloat("fDoubleTapWindow", s.doubleTapWindow), 0.05f, 1.0f);
            const long key    = (std::max)(0L, ReadInt("iKeyboardKey", 0));
            s.keyboardKey     = static_cast<std::uint32_t>(key) >= kMouseBase
                                    ? input::Key{ input::Device::Mouse, static_cast<std::uint32_t>(key) - kMouseBase }
                                    : input::Key{ input::Device::Keyboard, static_cast<std::uint32_t>(key) };
            s.gamepadKey      = { input::Device::Gamepad, static_cast<std::uint32_t>((std::max)(0L, ReadInt("iGamepadKey", 0))) };
            s.stamina.mode    = static_cast<loco::DodgeCostMode>(std::clamp<long>(ReadInt("iStaminaMode", 0), 0, 1));
            s.stamina.base    = (std::max)(0.0f, ReadFloat("fStaminaCost", s.stamina.base));
            s.stamina.requireFull = ReadBool("bRequireFullStamina", s.stamina.requireFull);
            s.bufferWindow    = std::clamp(ReadFloat("fBufferWindow", s.bufferWindow), 0.0f, 1.0f);
            s.holdBuffer      = ReadBool("bHoldBuffer", s.holdBuffer);
            s.stickMemory     = std::clamp(ReadFloat("fStickMemory", s.stickMemory), 0.0f, 0.5f);
            s.graphBuffer     = ReadBool("bGraphBuffer", s.graphBuffer);
            return s;
        }

        std::mutex  g_lock;
        Settings    g_settings;
        bool        g_loaded = false;

        Settings Snapshot()
        {
            std::scoped_lock lock(g_lock);
            if (!g_loaded) {
                g_settings = Load();
                g_loaded   = true;
            }
            return g_settings;
        }

        std::atomic<bool> g_sprintMode{ false };
        std::atomic<bool> g_sprintHeld{ false };

        /// @note Touched only from the dispatch (the main thread).
        loco::TapHold   g_tap;
        loco::DoubleTap g_double;

        bool Bound(input::Key k) { return k.code != 0 || k.device == input::Device::Mouse; }

        bool InAir(RE::PlayerCharacter* player)
        {
            const RE::bhkCharacterController* ctrl = player->GetCharController();
            return ctrl && ctrl->context.currentState == RE::hkpCharacterStateTypes::kInAir;
        }

        /// @brief Why the player cannot dodge at all now (a buffered dodge waits; no clip overrides it), or "".
        const char* Refusal(RE::PlayerCharacter* player, const input::Request&)
        {
            auto* ui  = RE::UI::GetSingleton();
            auto* map = RE::ControlMap::GetSingleton();
            if (!player->Is3DLoaded()) return "no 3D";
            if (ui && ui->GameIsPaused()) return "a menu is open";
            if (map && !map->IsMovementControlsEnabled()) return "movement controls are disabled";
            if (player->IsOnMount()) return "mounted";
            const RE::ActorState* state = player->AsActorState();
            if (state->IsSwimming()) return "swimming";
            if (state->GetSitSleepState() != RE::SIT_SLEEP_STATE::kNormal) return "sitting or sleeping";
            if (state->GetKnockState() != RE::KNOCK_STATE_ENUM::kNormal) return "knocked down";
            if (state->GetFlyState() != RE::FLY_STATE::kNone) return "flying";
            if (state->IsBleedingOut()) return "bleeding out";
            /// @note On a rail or hanging a dodge would throw her off.
            if (controller::rail::Keeps()) return "on a rail or hanging";
            if (InAir(player)) return "airborne";
            const Settings s    = Snapshot();
            const float    cost = loco::DodgeStaminaCost(s.stamina, player->GetActorValueMax(RE::ActorValue::kStamina), 1.0f);
            if (!loco::DodgeAffordable(s.stamina, player->AsActorValueOwner()->GetActorValue(RE::ActorValue::kStamina), cost))
                return "stamina below the cost";
            return "";
        }

        /// @brief Why the player is not ready to dodge yet, or "": a clip's `Cancel:Dodge` track above 0.5 overrides it.
        /// @note  `AD_IsDodging` makes a buffered dodge wait for the current one to end, so the buffer chains dodges.
        const char* Busy(RE::PlayerCharacter* player, const input::Request&)
        {
            static const RE::BSFixedString isDodging("AD_IsDodging");
            /// @note Vanilla's attacks lay the swing over a locomotion lower body that AL routes to PoseSearch, so the
            ///       dodge's TR_Root wildcard would play in the legs under a swing (seen 2026-12-07, with the engine's
            ///       attack state stuck after). An attack clip's `Cancel:Dodge` window needs a graph transition out of the
            ///       attack state before it can open this.
            if (player->AsActorState()->GetAttackState() != RE::ATTACK_STATE_ENUM::kNone) return "attacking";
            bool dodging = false;
            if (player->GetGraphVariableBool(isDodging, dodging) && dodging) return "already dodging (AD_IsDodging)";
            return "";
        }

        /// @note What the payload chose, kept until the answer; main thread only.
        bool  g_turn    = false;
        float g_heading = 0.0f;

        /// @brief The direction the player meant at the press (the input history within fStickMemory, read with the camera of
        ///        each instant), else the stick now.
        std::string Payload(RE::PlayerCharacter* player, const input::Request& r)
        {
            static const RE::BSFixedString direction("AD_Direction");
            static const RE::BSFixedString angle("AD_Angle");

            const float body    = player->GetAngleZ();
            float       heading = 0.0f;
            const bool  have    = loco::RequestedHeading(r.hasIntent, r.intent, r.send.hasHeading, r.send.heading, heading);
            auto        pick    = loco::PickDodgeDirection(have, heading, body);
            /// @note Out of strafing (no lock-on, block, aim, cast or attack: the movement model's Orient mode) the body
            ///       turns to the stick and dodges forward, so a dodge goes where the stick points; the directional dodges
            ///       are for strafing, where the body keeps facing its target. Without the model the pick stays relative.
            controller::move::Snapshot model;
            g_turn    = have && controller::move::Current(model) && model.input.mode == controller::move::Mode::Orient;
            g_heading = heading;
            if (g_turn) pick = { loco::DodgeDirection::F, 0.0f };

            static constexpr const char* kNames[] = { "N", "F", "FR", "R", "BR", "B", "BL", "L", "FL" };
            const float                  degrees  = pick.angle * kRadToDeg;
            player->SetGraphVariableInt(direction, static_cast<std::int32_t>(pick.direction));
            player->SetGraphVariableFloat(angle, degrees);
            const std::string from = !have ? "" : r.hasIntent ? std::format(", stick from {:.0f} ms before the press", r.intentAge * 1000.0f) : ", stick at the send";
            return std::format("dodge {}{} ({:.0f} deg{})", kNames[static_cast<int>(pick.direction)], g_turn ? " turned to the stick" : "", degrees, from);
        }

        void Answered(RE::PlayerCharacter* player, const input::Request&)
        {
            /// @note The engine moves the actor by the clip's animation-data motion along the heading it has when it
            ///       samples, from the next update on.
            if (g_turn) player->SetHeading(g_heading);
            const Settings s    = Snapshot();
            const float    cost = loco::DodgeStaminaCost(s.stamina, player->GetActorValueMax(RE::ActorValue::kStamina), 1.0f);
            if (cost > 0.0f) player->AsActorValueOwner()->DamageActorValue(RE::ActorValue::kStamina, cost);
        }

        /// @brief Above every other action for now: a dodge is the escape.
        const input::ActionId g_action = input::RegisterAction({ "Dodge", "AD_Dodge", 100, &Refusal, &Busy, &Payload, &Answered });

        void Press(const Settings& s)
        {
            input::PressAction(g_action, { s.bufferWindow, s.holdBuffer && s.trigger == loco::DodgeTrigger::DedicatedKey, s.stickMemory, true, s.graphBuffer });
        }

        /// @brief DodgeTrigger::Careful: Sprint is the dodge's while the trigger is held, and the game never hears of that press.
        std::atomic<bool> g_careful{ false };
        /// @note The main thread's.
        bool   g_meant  = false;       ///< Sprint was pressed with the trigger held
        bool   g_before = false;       ///< whether she was sprinting before the last press without it, and when that was
        double g_sprintAt = -1.0e9;

        /// @brief PlayerInputHandler::ProcessButton of Sprint's handler.
        struct SprintSlot {
            static constexpr const char* name = "SprintHandler::ProcessButton";
            static REL::VariantID        Table() { return RE::VTABLE_SprintHandler[0]; }
            static std::size_t           Index() { return platform::game::PlayerInputHandler_ProcessButtonSlot(); }
        };
        using Sprint = platform::hooks::VirtualSlot<SprintSlot, void(RE::SprintHandler*, RE::ButtonEvent*, RE::PlayerControlsData*)>;

        /// @note The whole press or none of it, as with the trigger itself (CharCareful).
        void OnSprint(Sprint::Next next, RE::SprintHandler* handler, RE::ButtonEvent* event, RE::PlayerControlsData* data)
        {
            static bool ours  = false;
            const auto* names = RE::UserEvents::GetSingleton();
            auto*       player = RE::PlayerCharacter::GetSingleton();
            if (!event || !names || !player || event->QUserEvent() != names->sprint || !g_careful.load(std::memory_order_relaxed)) return next(handler, event, data);
            if (event->IsDown()) {
                ours = input::ButtonDown(input::kAttackLeft);
                if (ours) g_meant = true;
                else g_before = platform::game::PlayerFlagsOf(player).isSprinting, g_sprintAt = Now();
            }
            if (!ours) return next(handler, event, data);
            if (event->IsUp()) ours = false;
        }
        [[maybe_unused]] const bool s_sprint = Sprint::Subscribe(&OnSprint, platform::hooks::Priority::Normal, "Advanced Dodge", "adv_dodge");

        /// @brief Whether Sprint was pressed with the trigger held, or the trigger just after it: two fingers are never down at once.
        bool CarefulSprint(RE::PlayerCharacter* player, double now)
        {
            constexpr double kLate = 0.12;
            static bool      was   = false;
            const bool       held  = input::ButtonDown(input::kAttackLeft), late = held && !was && now - g_sprintAt < kLate;
            was = held;
            if (late) platform::game::PlayerFlagsOf(player).isSprinting = g_before, g_sprintAt = -1.0e9;
            return std::exchange(g_meant, false) || late;
        }

        void Tick()
        {
            /// @note Without Advanced Input's buffer no key ever reads down.
            static const bool haveInput = [] {
                const bool on = dbg::FlagOn("adv_input");
                if (!on) LOG_WARN("dodge: bAdvancedDodge needs bAdvancedInput (its key buffer) - no dodge input");
                return on;
            }();
            auto* player = RE::PlayerCharacter::GetSingleton();
            if (!haveInput || !player) return;
            const Settings     s        = Snapshot();
            const double       now      = Now();
            auto*              controls = RE::PlayerControls::GetSingleton();
            const RE::NiPoint2 move     = controls ? controls->data.moveInputVec : RE::NiPoint2();
            /// @note The graph's own dodge rule reads it (AL's `AD_Dodge if (fCBPressedDodge < AD_BufferWindow ...)`).
            static const RE::BSFixedString bufferWindow("AD_BufferWindow");
            if (player->Is3DLoaded()) player->SetGraphVariableFloat(bufferWindow, s.bufferWindow);

            g_sprintMode.store(s.trigger == loco::DodgeTrigger::SprintTap, std::memory_order_relaxed);
            g_careful.store(s.trigger == loco::DodgeTrigger::Careful, std::memory_order_relaxed);
            switch (s.trigger) {
            case loco::DodgeTrigger::SprintTap: {
                const auto r = g_tap.Step(input::ButtonDown(input::kSprint), now, s.tapMaxHold);
                g_sprintHeld.store(r.holding, std::memory_order_relaxed);
                /// @note Not buffered where it is refused: a tap on a beam would dodge as she stepped off it.
                if (r.tapped && !controller::rail::Keeps()) Press(s);
                break;
            }
            case loco::DodgeTrigger::DedicatedKey: {
                const bool kb = Bound(s.keyboardKey), pad = Bound(s.gamepadKey);
                if ((kb && input::Pressed(s.keyboardKey)) || (pad && input::Pressed(s.gamepadKey))) Press(s);
                if ((kb && input::Released(s.keyboardKey)) || (pad && input::Released(s.gamepadKey))) input::ReleaseAction(g_action);
                break;
            }
            case loco::DodgeTrigger::DoubleTap:
                if (g_double.Step(move.x, move.y, now, s.doubleTapWindow)) Press(s);
                break;
            case loco::DodgeTrigger::Careful:
                if (CarefulSprint(player, now) && !controller::rail::Keeps()) Press(s);
                return;
            }
        }

        /// @note After the dispatch: PlayerControls rebuilds moveInputVec from zero inside it, so this frame's move
        ///       input (keys and stick alike) is only there afterwards.
        [[maybe_unused]] const bool s_dispatch = core::ui::AfterInputDispatch(&Tick, "Advanced Dodge", "adv_dodge");

    }  // namespace

    Settings Current() { return Snapshot(); }

    void Set(const Settings& s)
    {
        std::scoped_lock lock(g_lock);
        g_settings = s;
        g_loaded   = true;
    }

    bool Save()
    {
        const Settings      s   = Snapshot();
        const std::uint32_t key = s.keyboardKey.device == input::Device::Mouse ? kMouseBase + s.keyboardKey.code : s.keyboardKey.code;
        bool                ok  = true;
        ok &= dbg::SetValue(kSection, "iTrigger", std::to_string(static_cast<int>(s.trigger)));
        ok &= dbg::SetValue(kSection, "fTapMaxHold", std::format("{:.3f}", s.tapMaxHold));
        ok &= dbg::SetValue(kSection, "fDoubleTapWindow", std::format("{:.3f}", s.doubleTapWindow));
        ok &= dbg::SetValue(kSection, "iKeyboardKey", std::to_string(key));
        ok &= dbg::SetValue(kSection, "iGamepadKey", std::format("0x{:X}", s.gamepadKey.code));
        ok &= dbg::SetValue(kSection, "iStaminaMode", std::to_string(static_cast<int>(s.stamina.mode)));
        ok &= dbg::SetValue(kSection, "fStaminaCost", std::format("{:.2f}", s.stamina.base));
        ok &= dbg::SetValue(kSection, "bRequireFullStamina", s.stamina.requireFull ? "true" : "false");
        ok &= dbg::SetValue(kSection, "fBufferWindow", std::format("{:.3f}", s.bufferWindow));
        ok &= dbg::SetValue(kSection, "bHoldBuffer", s.holdBuffer ? "true" : "false");
        ok &= dbg::SetValue(kSection, "fStickMemory", std::format("{:.3f}", s.stickMemory));
        ok &= dbg::SetValue(kSection, "bGraphBuffer", s.graphBuffer ? "true" : "false");
        return ok;
    }

    bool SprintHoldIntent(bool& held)
    {
        if (!g_sprintMode.load(std::memory_order_relaxed)) return false;
        held = g_sprintHeld.load(std::memory_order_relaxed);
        return true;
    }

    std::string Status() { return input::ActionStatus(g_action); }

}  // namespace CB::feature::dodge
