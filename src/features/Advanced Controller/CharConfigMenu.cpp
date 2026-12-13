#include "PCH.h"

#include "CharRail.h"
#include "CharAffordance.h"
#include "CharDebugHud.h"
#include "CharLaunch.h"
#include "CharFacing.h"
#include "CharMoveRules.h"
#include "CharMovementTuning.h"
#include "CharSpeedProfile.h"

#include <features/Advanced Dodge/Dodge.h>
#include <features/Advanced Input/Input.h>
#include <features/Advanced Input/Timeline.h>
#include <features/Camera/CameraLock.h>
#include <features/Camera/CameraRules.h>
#include <features/Camera/CameraTracks.h>
#include <features/Camera/CameraZoom.h>
#include <platform/startup/Startup.h>

#include <SKSEMenuFramework.h>

#include <format>
#include <string>

/// @file
/// @brief The in-game config prototype: SKSE Menu Framework > Community Behaviors > Movement Speeds, editing the speed
///        profile (CharSpeedProfile) live for the session; also Movement Tuning and Advanced Dodge.
/// @warning The only translation unit that includes SKSEMenuFramework.h: the header's module handle is a per-TU static,
///          and every ImGui wrapper and registration call reads this TU's copy.

namespace CB::feature::controller::config {

    namespace {

        namespace loco = hky::locomotion;

        /// @note Changes are live from the next frame; only Save writes the ini.
        bool EditGait(const char* label, loco::DirectionSpeeds& d, const loco::DirectionSpeeds& stated, bool record)
        {
            ImGuiMCP::SeparatorText(label);
            bool changed = false;
            changed |= ImGuiMCP::DragFloat("Forward", &d.forward, 1.0f, 0.0f, 2000.0f, "%.0f");
            changed |= ImGuiMCP::DragFloat("Side", &d.side, 1.0f, 0.0f, 2000.0f, "%.0f");
            changed |= ImGuiMCP::DragFloat("Back", &d.back, 1.0f, 0.0f, 2000.0f, "%.0f");
            if (record) ImGuiMCP::TextDisabled("record: %.0f / %.0f / %.0f", stated.forward, stated.side, stated.back);
            return changed;
        }

        void __stdcall RenderSpeeds()
        {
            ImGuiMCP::TextWrapped("The speeds CB's controller moves the player and managed NPCs at, per movement type (the graph's "
                                  "iState). 0 keeps the movement type record's speed. Changes apply at once, for this session; the "
                                  "behavior graph's CBMotionModifier scales them (walk, run, side and back speed scales).");

            auto*             player  = RE::PlayerCharacter::GetSingleton();
            const std::string current = player ? speed::CurrentType(player) : std::string();
            FrameSpeed        fs;
            if (!current.empty()) {
                if (CurrentSpeed(fs))
                    ImGuiMCP::Text("Player: %s, asked %.0f, moving %.0f", current.c_str(), fs.full, fs.speed);
                else
                    ImGuiMCP::Text("Player: %s", current.c_str());
            }
            ImGuiMCP::Separator();

            for (auto& t : speed::Types()) {
                const std::string header = t.name + (t.name == current ? "  (player)" : "") + (t.builtIn ? "" : "  (custom)");
                ImGuiMCP::PushID(t.name.c_str());
                if (ImGuiMCP::CollapsingHeader(header.c_str())) {
                    if (!t.record) ImGuiMCP::TextDisabled("No movement type record of this name: the engine never switches to it.");
                    loco::SpeedProfile p       = t.profile.value_or(loco::SpeedProfile{});
                    bool               changed = false;
                    changed |= EditGait(t.name.find("Sprinting") != std::string::npos ? "Walk (unused while sprinting)" : "Walk", p.walk,
                                        t.stated.walk, t.record);
                    changed |= EditGait(t.name.find("Sprinting") != std::string::npos ? "Sprint" : "Run", p.run, t.stated.run, t.record);
                    if (changed) speed::Set(t.name, p);
                    if (ImGuiMCP::Button(t.builtIn ? "Reset to CB's defaults" : "Reset to the record")) speed::Reset(t.name);
                }
                ImGuiMCP::PopID();
            }
        }

        /// @brief The movement model's numbers, live: a session override over what the graph's CBMotionModifier publishes.
        void __stdcall RenderTuning()
        {
            ImGuiMCP::TextWrapped("How the player accelerates, brakes, turns and grips (GASP's character movement numbers), as the "
                                  "behavior graph's CBMotionModifier sets them. Changes here apply at once for this session only; "
                                  "to keep them, set the modifier's members in the graph (BK).");
            ImGuiMCP::Separator();
            loco::Profile        p        = tuning::Current();
            const loco::Profile  defaults = loco::kPlayer;
            bool                 changed  = false;
            for (const tuning::Field& f : tuning::Fields()) {
                float shown = p.*f.member * f.shown;
                const std::string label(f.label);
                if (ImGuiMCP::DragFloat(label.c_str(), &shown, f.max / 500.0f, 0.0f, f.max, "%.3g")) {
                    p.*f.member = (std::max)(0.0f, shown) / f.shown;
                    changed     = true;
                }
                ImGuiMCP::SameLine();
                ImGuiMCP::TextDisabled("%.*s, GASP %.3g", static_cast<int>(f.unit.size()), f.unit.data(), defaults.*f.member * f.shown);
            }
            if (changed) tuning::Set(p);
            if (ImGuiMCP::Button("Back to the graph's")) tuning::Reset();
            if (tuning::Overriding()) {
                ImGuiMCP::SameLine();
                ImGuiMCP::TextDisabled("(overriding the graph for this session)");
            }
        }

        /// @brief Which dodge key the Advanced Dodge page is waiting for, and the input frame the wait began on.
        /// @note  Render thread only.
        enum class Capture { None, KeyboardOrMouse, Gamepad };
        Capture       g_capture      = Capture::None;
        std::uint64_t g_captureFrame = 0;

        std::string KeyName(input::Key k)
        {
            if (k.device == input::Device::Mouse) return std::format("mouse button {}", k.code + 1);
            if (k.code == 0) return "none";
            return k.device == input::Device::Gamepad ? std::format("gamepad 0x{:X}", k.code) : std::format("scan code 0x{:02X}", k.code);
        }

        /// @brief A key row: its binding, a button that waits for the next press on its kind of device, and a clear.
        bool EditKey(const char* label, input::Key& key, Capture kind)
        {
            ImGuiMCP::PushID(label);
            bool changed = false;
            if (g_capture == kind) {
                input::Key    pressed;
                std::uint64_t frame = 0;
                const bool    pad   = kind == Capture::Gamepad;
                if (input::LastPress(pressed, frame) && frame > g_captureFrame &&
                    (pressed.device == input::Device::Gamepad) == pad && pressed.device != input::Device::VirtualKeyboard) {
                    key       = pressed;
                    changed   = true;
                    g_capture = Capture::None;
                }
                ImGuiMCP::Text("%s: press a %s...", label, pad ? "gamepad button" : "key or mouse button");
                ImGuiMCP::SameLine();
                if (ImGuiMCP::Button("Cancel")) g_capture = Capture::None;
            } else {
                ImGuiMCP::Text("%s: %s", label, KeyName(key).c_str());
                ImGuiMCP::SameLine();
                if (ImGuiMCP::Button("Bind")) {
                    g_capture      = kind;
                    g_captureFrame = input::Frame();
                }
                ImGuiMCP::SameLine();
                if (ImGuiMCP::Button("Clear")) {
                    key     = { kind == Capture::Gamepad ? input::Device::Gamepad : input::Device::Keyboard, 0 };
                    changed = true;
                }
            }
            ImGuiMCP::PopID();
            return changed;
        }

        /// @brief Advanced Dodge's settings, live; Save writes settings.ini [Dodge].
        void __stdcall RenderDodge()
        {
            ImGuiMCP::TextWrapped("How the player asks to dodge and what it costs. The dodge goes where the move input points, "
                                  "relative to the camera, as one of 8 ways around the body (no input: a backstep). Changes apply "
                                  "at once; Save writes settings.ini [Dodge]. Needs bAdvancedDodge and bAdvancedInput.");
            ImGuiMCP::Text("Last: %s", dodge::Status().c_str());
            ImGuiMCP::Text("Timeline: %s", input::TimelineStatus().c_str());
            ImGuiMCP::Separator();

            dodge::Settings s       = dodge::Current();
            bool            changed = false;

            static const char* const kTriggers[] = { "Tap Sprint (hold to sprint)", "Dodge key", "Double tap a direction" };
            int                      trigger     = static_cast<int>(s.trigger);
            if (ImGuiMCP::Combo("Input", &trigger, kTriggers, 3)) {
                s.trigger = static_cast<loco::DodgeTrigger>(trigger);
                changed   = true;
            }
            switch (s.trigger) {
            case loco::DodgeTrigger::SprintTap:
                changed |= ImGuiMCP::SliderFloat("Longest tap (s)", &s.tapMaxHold, 0.05f, 1.0f, "%.2f");
                ImGuiMCP::TextDisabled("Sprint held longer than this sprints; needs bMovementModel (CB's sprint rules).");
                break;
            case loco::DodgeTrigger::DedicatedKey:
                changed |= EditKey("Keyboard / mouse", s.keyboardKey, Capture::KeyboardOrMouse);
                changed |= EditKey("Gamepad", s.gamepadKey, Capture::Gamepad);
                break;
            case loco::DodgeTrigger::DoubleTap:
                changed |= ImGuiMCP::SliderFloat("Double tap window (s)", &s.doubleTapWindow, 0.05f, 1.0f, "%.2f");
                ImGuiMCP::TextDisabled("Two pushes the same way, each from rest (keys or stick).");
                break;
            }

            ImGuiMCP::SeparatorText("Buffer");
            changed |= ImGuiMCP::SliderFloat("Buffer window (s)", &s.bufferWindow, 0.0f, 0.5f, "%.2f");
            ImGuiMCP::TextDisabled("A press waits this long for the graph to take it: late in a dodge, it chains the next.");
            if (s.trigger == loco::DodgeTrigger::DedicatedKey)
                changed |= ImGuiMCP::Checkbox("Hold buffer (a held key waits until released)", &s.holdBuffer);
            changed |= ImGuiMCP::Checkbox("The graph decides when a press comes out", &s.graphBuffer);
            changed |= ImGuiMCP::SliderFloat("Stick memory (s)", &s.stickMemory, 0.0f, 0.5f, "%.2f");
            ImGuiMCP::TextDisabled("A press goes where the stick pointed this long before it: a flick springing back still counts.");

            ImGuiMCP::SeparatorText("Stamina");
            static const char* const kModes[] = { "Points", "Percent of maximum" };
            int                      mode     = static_cast<int>(s.stamina.mode);
            if (ImGuiMCP::Combo("Cost is", &mode, kModes, 2)) {
                s.stamina.mode = static_cast<loco::DodgeCostMode>(mode);
                changed        = true;
            }
            changed |= ImGuiMCP::DragFloat("Cost", &s.stamina.base, 0.5f, 0.0f, s.stamina.mode == loco::DodgeCostMode::Flat ? 500.0f : 100.0f, "%.1f");
            changed |= ImGuiMCP::Checkbox("Needs the full cost (off: any stamina left will do)", &s.stamina.requireFull);

            if (changed) dodge::Set(s);
            ImGuiMCP::Separator();
            if (ImGuiMCP::Button("Save")) dodge::Save();
        }

        /// @brief The Debug category's character controller page: the debug HUD's switch.
        void __stdcall RenderDebugController()
        {
            bool on = hud::On();
            if (ImGuiMCP::Checkbox("Character controller debug HUD", &on)) hud::SetOn(on);
            ImGuiMCP::TextDisabled("Draws the player's capsule, floor rays, velocities, predicted path and motion matching state.");
            ImGuiMCP::TextDisabled("Saved to settings.ini [Character] bDebugHud.");

            /// @note Parkour's heading in the HUD's parkour orange (CharDebugHud's kParkour).
            ImGuiMCP::Separator();
            ImGuiMCP::TextColored(ImGuiMCP::ImVec4{ 1.0f, 0.47f, 0.0f, 1.0f }, "Parkour");
            bool launches = launch::On();
            if (ImGuiMCP::Checkbox("Solved launches", &launches)) launch::SetOn(launches);
            ImGuiMCP::TextDisabled("Jumps at a fence or low wall leave where their arc clears it; a sprint goes over with no press.");
            ImGuiMCP::TextDisabled("Needs Ground States. Saved to settings.ini [Character] bSolvedLaunch.");
            bool parkour = rail::On();
            if (ImGuiMCP::Checkbox("Parkour (beams)", &parkour)) rail::SetOn(parkour);
            ImGuiMCP::TextDisabled("On a fence's top or a beam she walks along it and stops at its ends. Jump goes up onto a fence, or off to the next place.");
            ImGuiMCP::TextDisabled("Needs Ground States. Saved to settings.ini [Character] bParkour.");
            bool ring = affordance::OwnOn();
            if (ImGuiMCP::Checkbox("Affordance ring", &ring)) affordance::SetOn(ring);
            ImGuiMCP::TextDisabled(launches ? "Runs anyway while solved launches are on. Saved to [Character] bAffordances."
                                            : "Finds fences and tops along the predicted path. Saved to [Character] bAffordances.");
            bool paint = affordance::PaintOn();
            if (ImGuiMCP::Checkbox("Paint affordances", &paint)) affordance::SetPaint(paint);
            ImGuiMCP::TextDisabled("Draws the ring's edges in orange on the debug HUD. Saved to [Character] bDebugAffordances.");

            /// @note Hand IK's knobs (affordance::HandTuning): live, for this session; Log writes them for baking into AL.
            ImGuiMCP::Separator();
            ImGuiMCP::TextColored(ImGuiMCP::ImVec4{ 1.0f, 0.47f, 0.0f, 1.0f }, "Hand IK (vanilla hkbHandIkModifier)");
            affordance::HandTuning t  = affordance::GetHandTuning();
            bool                   ch = false;
            static const char* const kSpaces[] = { "Model (the 3D root's frame)", "World (game units)", "World (Havok units)" };
            ch |= ImGuiMCP::Combo("Target space", &t.space, kSpaces, 3);
            ch |= ImGuiMCP::DragFloat3("Palm offset (hand bone frame)", t.palm, 0.05f, -20.0f, 20.0f, "%.2f");
            ch |= ImGuiMCP::Checkbox("Mirror the palm's x for the right hand", &t.mirrorPalm);
            ch |= ImGuiMCP::DragFloat3("Back of hand normal (hand bone frame)", t.back, 0.01f, -1.0f, 1.0f, "%.2f");
            ch |= ImGuiMCP::Checkbox("Mirror the normal's x for the right hand", &t.mirrorBack);
            ch |= ImGuiMCP::SliderFloat("Turn the back of the hand toward the target", &t.normalOn, 0.0f, 1.0f, "%.2f");
            ch |= ImGuiMCP::DragFloat3("Target back-of-hand direction (world)", t.normal, 0.01f, -1.0f, 1.0f, "%.2f");
            ch |= ImGuiMCP::DragFloat3("Elbow hinge axis (forearm frame)", t.elbow, 0.01f, -1.0f, 1.0f, "%.2f");
            ch |= ImGuiMCP::Checkbox("Mirror the hinge's x for the right hand", &t.mirrorElbow);
            ch |= ImGuiMCP::SliderFloat("Elbow angle min", &t.elbowMin, 0.0f, 180.0f, "%.0f deg");
            ch |= ImGuiMCP::SliderFloat("Elbow angle max", &t.elbowMax, 0.0f, 180.0f, "%.0f deg");
            ch |= ImGuiMCP::SliderFloat("Hands apart (each way along the edge)", &t.spread, 0.0f, 40.0f, "%.1f");
            ch |= ImGuiMCP::SliderFloat("Hold back from the lip", &t.inset, -10.0f, 20.0f, "%.1f");
            ch |= ImGuiMCP::SliderFloat("Hold fully when the edge is closer than", &t.rest, 0.0f, affordance::kReach, "%.0f");
            ch |= ImGuiMCP::SliderFloat("Stop reaching when the edge is farther than", &t.reach, 1.0f, affordance::kReach, "%.0f");
            if (ch) affordance::SetHandTuning(t);
            if (ImGuiMCP::Button("Reset hand IK")) affordance::SetHandTuning(affordance::HandTuning{});
            if (ImGuiMCP::Button("Log the hand IK values")) {
                LOG_INFO("hand IK tuning: palm ({:.2f} {:.2f} {:.2f}) mirror {}, back ({:.2f} {:.2f} {:.2f}) mirror {}, normal ({:.2f} {:.2f} {:.2f}) "
                         "on {:.2f}, hinge ({:.2f} {:.2f} {:.2f}) mirror {}, elbow {:.0f}-{:.0f}, spread {:.1f}, inset {:.1f}, rest {:.0f}, reach {:.0f}, space {}",
                         t.palm[0], t.palm[1], t.palm[2], t.mirrorPalm, t.back[0], t.back[1], t.back[2], t.mirrorBack, t.normal[0], t.normal[1],
                         t.normal[2], t.normalOn, t.elbow[0], t.elbow[1], t.elbow[2], t.mirrorElbow, t.elbowMin, t.elbowMax, t.spread, t.inset,
                         t.rest, t.reach, t.space);
            }
            ImGuiMCP::TextDisabled("AL's vanilla hand IK nodes run whatever [HandIk] bEnable says; the holds come from the affordance ring.");
        }

        /// @brief CB's camera zoom and the rule files, live; Save writes settings.ini [Camera].
        void __stdcall RenderCamera()
        {
            ImGuiMCP::TextWrapped("CB's camera zoom (needs bCamera). The preferred distance is where the camera sits when no camera "
                                  "rule changes the zoom, and where it returns when one lets go. Changes apply at once; Save writes "
                                  "settings.ini [Camera].");
            ImGuiMCP::Separator();
            camera::zoom::Settings s       = camera::zoom::Current();
            bool                   changed = false;
            changed |= ImGuiMCP::SliderFloat("Preferred distance", &s.preferred, 50.0f, 1200.0f, "%.0f");
            ImGuiMCP::SameLine();
            if (ImGuiMCP::Button("Set current")) {
                if (const float shown = camera::zoom::Shown(); shown > 0.0f) s.preferred = shown, changed = true;
            }
            ImGuiMCP::TextDisabled("Showing %.0f now.", camera::zoom::Shown());
            changed |= ImGuiMCP::Checkbox("Manual zoom (the wheel moves the camera)", &s.manual);
            changed |= ImGuiMCP::Checkbox("First person (zooming all the way in, and the POV key)", &s.firstPerson);
            changed |= ImGuiMCP::SliderFloat("Zoom halflife (s)", &s.halflife, 0.0f, 1.0f, "%.2f");
            if (changed) camera::zoom::Set(s);

            ImGuiMCP::Separator();
            ImGuiMCP::Text("Animation camera tracks");
            ImGuiMCP::TextDisabled("Animations may move the camera while they play. Off, that part of the camera stays yours.");
            camera::tracks::Settings ts        = camera::tracks::Current();
            bool                     trackEdit = false;
            trackEdit |= ImGuiMCP::Checkbox("Distance", &ts.boom);
            ImGuiMCP::SameLine();
            trackEdit |= ImGuiMCP::Checkbox("Field of view", &ts.fov);
            ImGuiMCP::SameLine();
            trackEdit |= ImGuiMCP::Checkbox("Shoulder offset", &ts.shoulder);
            trackEdit |= ImGuiMCP::SliderFloat("Ease (s)", &ts.settle, 0.0f, 1.0f, "%.2f");
            if (trackEdit) camera::tracks::Set(ts);

            ImGuiMCP::Separator();
            ImGuiMCP::Text("Combat target lock");
            ImGuiMCP::TextDisabled("Locked: the hostiles fighting you are framed with you, the camera faces the fight and you strafe "
                                   "toward the nearest. Hold the look stick away to break it; a hit re-arms it.");
            camera::lock::Settings ls       = camera::lock::Current();
            bool                   lockEdit = false;
            int                    mode     = static_cast<int>(ls.mode);
            lockEdit |= ImGuiMCP::RadioButton("Off", &mode, 0);
            ImGuiMCP::SameLine();
            lockEdit |= ImGuiMCP::RadioButton("POV key (tap: lock, hold: first person)", &mode, 1);
            lockEdit |= ImGuiMCP::RadioButton("Custom key", &mode, 2);
            ImGuiMCP::SameLine();
            lockEdit |= ImGuiMCP::RadioButton("Automatic (weapon drawn, not sprinting)", &mode, 3);
            ls.mode = static_cast<camera::lock::Mode>(mode);
            if (ls.mode == camera::lock::Mode::CustomKey) {
                lockEdit |= EditKey("Lock key", ls.keyboardKey, Capture::KeyboardOrMouse);
                lockEdit |= EditKey("Lock gamepad button", ls.gamepadKey, Capture::Gamepad);
                ImGuiMCP::TextDisabled("Needs Advanced Input (settings.ini [Input] bAdvancedInput).");
            }
            lockEdit |= ImGuiMCP::SliderInt("Max targets to blend", &ls.maxTargets, 0, 8);
            lockEdit |= ImGuiMCP::SliderFloat("Break time (s)", &ls.breakTime, 0.1f, 3.0f, "%.2f");
            if (ls.mode == camera::lock::Mode::PovKey)
                lockEdit |= ImGuiMCP::SliderFloat("First person hold (s)", &ls.firstPersonHold, 0.1f, 2.0f, "%.2f");
            lockEdit |= ImGuiMCP::SliderFloat("Framing max distance", &ls.maxDistance, 300.0f, 2500.0f, "%.0f");
            lockEdit |= ImGuiMCP::SliderFloat("Lock range", &ls.range, 500.0f, 6000.0f, "%.0f");
            lockEdit |= ImGuiMCP::SliderFloat("Full framing weight within", &ls.fullWeightAt, 0.0f, 3000.0f, "%.0f");
            lockEdit |= ImGuiMCP::SliderFloat("No framing weight beyond", &ls.zeroWeightAt, ls.fullWeightAt + 1.0f, 6000.0f, "%.0f");
            ImGuiMCP::TextDisabled("A flick of the look stick switches the target the body faces and attacks go at.");
            if (lockEdit) camera::lock::Set(ls);
            ImGuiMCP::TextDisabled("Engaged now: %s", camera::lock::Engaged() ? "yes" : "no");

            if (ImGuiMCP::Button("Save")) {
                camera::zoom::Save();
                camera::tracks::Save();
                camera::lock::Save();
            }
            ImGuiMCP::Separator();
            ImGuiMCP::TextDisabled("Rule files: SKSE/Plugins/Community Behaviors/Movement and Camera.");
            if (ImGuiMCP::Button("Reload rule files")) {
                rules::Reload();
                camera::rules::Reload();
            }
        }

        void Register()
        {
            if (!SKSEMenuFramework::IsInstalled()) {
                LOG_INFO("config: SKSE Menu Framework is not installed - no in-game config.");
                return;
            }
            /// @note The header took the module handle at static init, before SKSE loaded SMF (it loads after CB).
            menuFramework = GetModuleHandleW(L"SKSEMenuFramework");
            if (!menuFramework) {
                LOG_WARN("config: SKSE Menu Framework's DLL is not loaded - no in-game config.");
                return;
            }
            SKSEMenuFramework::SetSection("Community Behaviors");
            SKSEMenuFramework::AddSectionItem("Movement Speeds", RenderSpeeds);
            SKSEMenuFramework::AddSectionItem("Movement Tuning", RenderTuning);
            SKSEMenuFramework::AddSectionItem("Advanced Dodge", RenderDodge);
            SKSEMenuFramework::AddSectionItem("Camera", RenderCamera);
            SKSEMenuFramework::AddSectionItem("Debug/Character Controller", RenderDebugController);
            LOG_INFO("config: registered (SKSE Menu Framework > Community Behaviors > Movement Speeds, Movement Tuning, Advanced Dodge, Camera, Debug/Character Controller).");
        }

        [[maybe_unused]] const bool s_registered = platform::startup::OnDataLoaded(&Register, "config menu");

    }  // namespace

}  // namespace CB::feature::controller::config
