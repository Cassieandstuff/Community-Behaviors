#include "PCH.h"

#include "CharCareful.h"
#include "CharRail.h"
#include "CharTravel.h"
#include "CharSpots.h"
#include "CharAffordance.h"
#include "CharHands.h"
#include "CharShape.h"
#include "CharHang.h"
#include "CharStride.h"
#include "CharThrough.h"
#include "CharDebugHud.h"
#include "CharFeet.h"
#include "CharGraph.h"
#include "CharNodes.h"
#include "CharLaunch.h"
#include "CharMotionMatching.h"
#include "CharMeshEdges.h"
#include "CharFacing.h"
#include "CharItemReach.h"
#include "CharMoveRules.h"
#include "CharMovementTuning.h"
#include "CharSpeedProfile.h"

#include <features/Advanced Dodge/Dodge.h>
#include <features/Advanced Input/Input.h>
#include <features/Advanced Input/Timeline.h>
#include "features/Hand IK/HandIk.h"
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

            static const char* const kTriggers[] = { "Tap Sprint (hold to sprint)", "Dodge key", "Double tap a direction", "Left trigger + Sprint (Sprint alone is a toggle)" };
            int                      trigger     = static_cast<int>(s.trigger);
            if (ImGuiMCP::Combo("Input", &trigger, kTriggers, 4)) {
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
            case loco::DodgeTrigger::Careful:
                ImGuiMCP::TextDisabled("On a beam or hanging the two together go down: off it, or let go.");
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
            ImGuiMCP::TextDisabled("Jumps at a fence or low wall leave where their arc clears it; the stick held straight at one a moment goes over with no press, at any gait.");
            ImGuiMCP::TextDisabled("Needs Ground States. Saved to settings.ini [Character] bSolvedLaunch.");
            bool parkour = rail::On();
            if (ImGuiMCP::Checkbox("Parkour (beams and ledges)", &parkour)) rail::SetOn(parkour);
            ImGuiMCP::TextDisabled("On a ledge: the stick goes along it, or by hand to another in reach; at the wall it climbs, away from it goes down. Jump goes up to what is over her, or leaps on; Sneak, or the left trigger with the stick away from the wall, lets go.");
            bool over = stride::On();
            if (ImGuiMCP::Checkbox("Runs over low things", &over)) stride::SetOn(over);
            ImGuiMCP::TextDisabled("The stick held at what is about knee high in her way a moment, at any gait: on to it, from one to the next and off again, without losing her speed. What a step walks up is walked. Saved to [Character] bRunOver.");
            bool foot = controller::motion::FreeFoot();
            if (ImGuiMCP::Checkbox("Lands on the free foot", &foot)) controller::motion::SetFreeFoot(foot);
            ImGuiMCP::TextDisabled("A jump comes down on the other foot than it pushed off with, as a stride does. Off: whichever clip is nearest. Saved to [Character] bFreeFoot.");
            bool thru = through::On();
            if (ImGuiMCP::Checkbox("Goes through stalls and windows", &thru)) through::SetOn(thru);
            ImGuiMCP::TextDisabled("Running straight at an opening over a waist high edge, the stick held at it a moment, she rolls through it. Saved to [Character] bThrough.");
            bool leapOn = hang::LeapOn();
            if (ImGuiMCP::Checkbox("Leaps on by herself while the stick is held", &leapOn)) hang::SetLeapOn(leapOn);
            ImGuiMCP::TextDisabled("On a ledge, where her hands get no further. Off: each leap takes Jump. Saved to [Character] bLeapOn.");
            ImGuiMCP::TextDisabled("On a fence's top or a beam she walks along it and stops at its ends. Jump goes up onto a fence, or off to the next place; the stick held at the next foothold a moment steps to it. The left trigger held, pushing off a side or an end, takes her down.");
            ImGuiMCP::TextDisabled("Needs Ground States. Saved to settings.ini [Character] bParkour.");
            float flow = rail::FlowSet();
            if (ImGuiMCP::SliderFloat("Flow", &flow, 0.0f, 1.0f, "%.2f")) rail::SetFlow(flow);
            ImGuiMCP::TextDisabled("What Jump goes for off a top or a ledge. 1: what takes her on fastest the way the stick points. 0: the next thing there is.");
            bool trigger = careful::On();
            if (ImGuiMCP::Checkbox("Left trigger: careful", &trigger)) careful::SetOn(trigger);
            ImGuiMCP::TextDisabled("Left Attack held with weapons away: she walks, Jump takes the next thing there is, and pushing into an edge takes her down it. It no longer draws them. Saved to [Character] bCarefulTrigger.");
            bool chase = travel::Chase() == travel::Chasers::Everyone;
            if (ImGuiMCP::Checkbox("Everyone near comes after her (test)", &chase)) travel::SetChase(chase ? travel::Chasers::Everyone : travel::Chasers::Nobody);
            if (ImGuiMCP::Button("Everyone near to where she stands now")) travel::CallHere();
            static int nazeems = 20;
            ImGuiMCP::SliderInt("Nazeems", &nazeems, 1, 20);
            if (ImGuiMCP::Button("Do you get to the Cloud District very often?")) travel::SendNazeems(nazeems);
            ImGuiMCP::SameLine();
            if (ImGuiMCP::Button("Send the Nazeems home")) travel::RemoveNazeems();
            ImGuiMCP::TextDisabled("Puts them round her and has them come after her. Send them home before saving: a save keeps them.");
            ImGuiMCP::TextDisabled("%s", travel::Words().c_str());
            ImGuiMCP::TextDisabled("By the same nodes as hers, up and over things. Needs Parkour and [Character] bNpcController. Off again with every launch.");
            bool ring = affordance::OwnOn();
            if (ImGuiMCP::Checkbox("Affordance ring", &ring)) affordance::SetOn(ring);
            ImGuiMCP::TextDisabled(launches ? "Runs anyway while solved launches are on. Saved to [Character] bAffordances."
                                            : "Finds fences and tops along the predicted path. Saved to [Character] bAffordances.");
            bool paint = affordance::PaintOn();
            if (ImGuiMCP::Checkbox("Paint affordances", &paint)) affordance::SetPaint(paint);
            ImGuiMCP::TextDisabled("Draws the ring's edges in orange on the debug HUD. Saved to [Character] bDebugAffordances.");

            bool meshEdges = mesh::On();
            if (ImGuiMCP::Checkbox("Show the mesh's own edges (test)", &meshEdges)) mesh::SetOn(meshEdges);
            ImGuiMCP::TextDisabled("Magenta: edges read out of the collision's triangles, beside the orange ones rays find. It changes nothing she does.");
            ImGuiMCP::TextDisabled("Needs the debug HUD, with the affordances painted. Off again at the next launch.");

            bool bodies = spots::On();
            if (ImGuiMCP::Checkbox("Show her body wherever she could stand (test)", &bodies)) spots::SetOn(bodies);
            ImGuiMCP::TextDisabled("Green: she can go there now, the thick one is what she would do. Blue: she fits, but not from here. Red: she does not fit, and what is in the way.");
            ImGuiMCP::TextDisabled("It changes nothing she does. Needs the debug HUD. Off again at the next launch.");

            bool graph = nodes::On();
            if (ImGuiMCP::Checkbox("Show the nodes and her way through them (test)", &graph)) nodes::SetOn(graph);
            ImGuiMCP::TextDisabled("White: the way the stick asks for, a few links on. Dim: every other link, and what else there is at the next crossing. Arcs: leaps, green with plenty to spare, orange with little.");
            ImGuiMCP::TextDisabled("Violet: ledges her hands could hold, pale where her feet would have no wall, ticks on the side she would hang. A square marked hands: she would catch it, not land on it. Jump: hands is the one Jump goes for now.");
            ImGuiMCP::TextDisabled("Grey dots: tops the height field knows. Thin grey lines: the blocks' borders. It changes nothing she does. Needs the debug HUD. Off again at the next launch.");

            bool prints = feet::On();
            if (ImGuiMCP::Checkbox("Show where her feet will land (test)", &prints)) feet::SetOn(prints);
            ImGuiMCP::TextDisabled("Yellow footprints: each foot's next landing, on the nearest place it fits. Grey: where the clip alone would put it. Red: no place there.");
            ImGuiMCP::TextDisabled("It changes nothing she does. Needs the debug HUD. Off again at the next launch.");

            bool item = itemreach::On();
            if (ImGuiMCP::Checkbox("Item reach", &item)) itemreach::SetOn(item);
            ImGuiMCP::TextDisabled("Shows on the debug HUD where a hand would take the selected item; nothing moves yet. Saved to [Character] bItemReach.");
            bool take = itemreach::TakeOn();
            if (ImGuiMCP::Checkbox("Reach to take items", &take)) itemreach::SetTakeOn(take);
            ImGuiMCP::TextDisabled("A short press on an item she can reach waits for her hand before it is taken. Her hand does not move yet. Saved to [Character] bItemReachTake.");

            ImGuiMCP::Separator();
            float reach = rail::LeapReach();
            if (ImGuiMCP::SliderFloat("How far she can leap to a place (times now)", &reach, 1.0f, 2.0f, "%.2f")) rail::SetLeapReach(reach);
            ImGuiMCP::TextDisabled("1: her own speed and jump, as before. Above it Jump reaches further, with as much more push as the place needs. Not higher up. For this session.");

            /// @note The graph's own variables (0_master's two CBRootOffsetControlsModifiers, and the pose search node's), written for the session.
            ImGuiMCP::Separator();
            ImGuiMCP::TextColored(ImGuiMCP::ImVec4{ 1.0f, 0.47f, 0.0f, 1.0f }, "Root offset");
            if (auto* player = RE::PlayerCharacter::GetSingleton()) {
                const auto slider = [&](const char* label, const char* variable, float least, float most, const char* format) {
                    float value = 0.0f;
                    if (!GetGraphFloat(player, variable, value)) return false;
                    if (ImGuiMCP::SliderFloat(label, &value, least, most, format)) SetGraphFloat(player, variable, value);
                    return true;
                };
                bool have = slider("Her body may be off its place by (units)", "RO_MaxDistance", 0.0f, 40.0f, "%.0f");
                have &= slider("Her body may be turned off her facing by (deg)", "RO_MaxTurn", 0.0f, 90.0f, "%.0f");
                have &= slider("Motion matching brings it back in (s)", "MM_RootCatchUp", 0.1f, 2.0f, "%.2f");
                if (!have) ImGuiMCP::TextDisabled("Some are missing: Advanced Locomotion is older than this plugin.");
            }
            ImGuiMCP::TextDisabled("0 and 0: she is drawn as physics has her. Place and turn are each their own. With the debug HUD on, how far her feet slide goes to the log by itself.");

            ImGuiMCP::Separator();
            ImGuiMCP::TextColored(ImGuiMCP::ImVec4{ 1.0f, 0.47f, 0.0f, 1.0f }, "Which clips may play");
            if (auto* player = RE::PlayerCharacter::GetSingleton()) {
                bool  free = false;
                float cost = 0.0f;
                if (GetGraphBool(player, "MM_FreePivots", free) && GetGraphFloat(player, "MM_PivotCost", cost)) {
                    if (ImGuiMCP::Checkbox("Turning clips may play whenever they fit", &free)) SetGraphBool(player, "MM_FreePivots", free);
                    if (ImGuiMCP::SliderFloat("... at a cost, while she is not turning back", &cost, 0.0f, 20.0f, "%.1f")) SetGraphFloat(player, "MM_PivotCost", cost);
                } else {
                    ImGuiMCP::TextDisabled("Some are missing: Advanced Locomotion is older than this plugin.");
                }
                if (float roll = 0.0f; GetGraphFloat(player, "MM_RollSpeed", roll) && ImGuiMCP::SliderFloat("On the run she rolls out of a landing from (units/s down)", &roll, 490.0f, 1500.0f, "%.0f"))
                    SetGraphFloat(player, "MM_RollSpeed", roll);
            }
            if (auto* player = RE::PlayerCharacter::GetSingleton()) {
                float least = 0.0f, most = 0.0f;
                if (GetGraphFloat(player, "MM_IdleBreakLeast", least) && GetGraphFloat(player, "MM_IdleBreakMost", most)) {
                    if (ImGuiMCP::SliderFloat("Standing still she does something after at least (s)", &least, 0.0f, 60.0f, "%.0f")) SetGraphFloat(player, "MM_IdleBreakLeast", least);
                    if (ImGuiMCP::SliderFloat("... and at most (s; 0: never)", &most, 0.0f, 120.0f, "%.0f")) SetGraphFloat(player, "MM_IdleBreakMost", most);
                }
            }
            ImGuiMCP::TextDisabled("Off: only in a reversal, as the chooser says. On: the search finds them by her path, as it does strafes. For this session.");

            ImGuiMCP::Separator();
            ImGuiMCP::TextColored(ImGuiMCP::ImVec4{ 1.0f, 0.47f, 0.0f, 1.0f }, "Feet and body");
            if (auto* player = RE::PlayerCharacter::GetSingleton()) {
                const auto slider = [&](const char* label, const char* variable, float most) {
                    float value = 0.0f;
                    if (!GetGraphFloat(player, variable, value)) return false;
                    if (ImGuiMCP::SliderFloat(label, &value, 0.0f, most, "%.0f")) SetGraphFloat(player, variable, value);
                    return true;
                };
                bool have = slider("A standing foot stays where it came down, reaching up to (units)", "LH_MaxReach", 40.0f);
                have &= slider("Her body may come down for it by (units)", "LH_MaxDrop", 12.0f);
                {
                    float value = 0.0f;
                    if (GetGraphFloat(player, "MM_BlendTimeTrunk", value)) {
                        if (ImGuiMCP::SliderFloat("Her trunk takes this long into another clip (s)", &value, 0.0f, 1.5f, "%.2f")) SetGraphFloat(player, "MM_BlendTimeTrunk", value);
                    } else {
                        have = false;
                    }
                }
                have &= slider("Her legs may turn toward the way she goes by (deg)", "BT_MaxLegs", 90.0f);
                have &= slider("Her chest may go ahead into a turn by (deg)", "BT_MaxTwist", 45.0f);
                have &= slider("She may lean into it by (deg)", "BT_MaxLean", 30.0f);
                {
                    float value = 0.0f;
                    if (GetGraphFloat(player, "SL_Share", value)) {
                        if (ImGuiMCP::SliderFloat("Up and down slopes she moves as the slope clips do (times)", &value, 0.0f, 1.5f, "%.2f")) SetGraphFloat(player, "SL_Share", value);
                    } else {
                        have = false;
                    }
                }
                {
                    float value = 0.0f;
                    if (GetGraphFloat(player, "WP_Share", value)) {
                        if (ImGuiMCP::SliderFloat("With a weapon out her arms move as the weapon's clips do (times)", &value, 0.0f, 1.0f, "%.2f")) SetGraphFloat(player, "WP_Share", value);
                    } else {
                        have = false;
                    }
                }
                if (!have) ImGuiMCP::TextDisabled("Some are missing: Advanced Locomotion is older than this plugin.");
            }
            ImGuiMCP::TextDisabled("0: her feet are the clips'. The log says what it makes of their sliding. For this session.");

            /// @note Her hands' knobs (hands::Tuning): live, for this session; Log writes them for baking in.
            ImGuiMCP::Separator();
            ImGuiMCP::TextColored(ImGuiMCP::ImVec4{ 1.0f, 0.47f, 0.0f, 1.0f }, "Hands");
            hands::Tuning t  = hands::Get();
            bool          ch = false;
            ch |= ImGuiMCP::Checkbox("Hands take hold of what is round her", &t.on);
            ch |= ImGuiMCP::SliderFloat("Reach ahead, from the shoulder", &t.solver.grab, 10.0f, 60.0f, "%.0f");
            ch |= ImGuiMCP::SliderFloat("... and out to the side", &t.solver.grabSide, 0.0f, 60.0f, "%.0f");
            ch |= ImGuiMCP::SliderFloat("Let go past", &t.solver.keep, 12.0f, 62.0f, "%.0f");
            ch |= ImGuiMCP::SliderFloat("No new hold faster than (units/s)", &t.solver.walk, 0.0f, 600.0f, "%.0f");
            ch |= ImGuiMCP::SliderFloat("Keep a hold at least (s)", &t.solver.least, 0.0f, 2.0f, "%.2f");
            ch |= ImGuiMCP::SliderFloat("Swing to the next in (s)", &t.solver.swing, 0.05f, 1.0f, "%.2f");
            ch |= ImGuiMCP::SliderFloat("Turn the palm to a wall", &t.faceOn, 0.0f, 1.0f, "%.2f");
            ch |= ImGuiMCP::SliderFloat("... and to a top", &t.topOn, 0.0f, 1.0f, "%.2f");
            ch |= ImGuiMCP::SliderFloat("Hold back from the lip", &t.inset, -10.0f, 20.0f, "%.1f");
            if (ch) hands::Set(t);
            handik::ArmTuning a  = handik::Arms();
            bool              ac = false;
            ac |= ImGuiMCP::Checkbox("Arms go round her body", &a.on);
            ac |= ImGuiMCP::SliderFloat("Her body's size (more for heavy armour)", &a.body, 0.5f, 1.6f, "%.2f");
            ac |= ImGuiMCP::SliderFloat("Room for the arm's own thickness", &a.arm.thick, 0.0f, 10.0f, "%.1f");
            ac |= ImGuiMCP::SliderFloat("The elbow swings no faster than (rad/s)", &a.arm.fast, 1.0f, 30.0f, "%.1f");
            ac |= ImGuiMCP::SliderAngle("The collarbone gives up to", &a.arm.collar, 0.0f, 40.0f, "%.0f deg");
            if (ac) handik::SetArms(a);
            if (ImGuiMCP::Button("Reset hands")) hands::Set(hands::Tuning{}), handik::SetArms({});
            if (ImGuiMCP::Button("Log the hands' values")) {
                LOG_INFO("hands tuning: reach {:.0f} ahead, {:.0f} aside, keep {:.0f}, walk {:.0f}, least {:.2f}, swing {:.2f}, palm to a wall {:.2f}, "
                         "to a top {:.2f}, inset {:.1f}",
                         t.solver.grab, t.solver.grabSide, t.solver.keep, t.solver.walk, t.solver.least, t.solver.swing, t.faceOn, t.topOn, t.inset);
                LOG_INFO("arms tuning: {}, body {:.2f}, thick {:.1f}, fast {:.1f}, collarbone {:.2f}", a.on ? "on" : "off", a.body, a.arm.thick, a.arm.fast,
                         a.arm.collar);
            }
            ImGuiMCP::TextDisabled("Tops come from the affordance ring, walls from a few rays out of each shoulder. Needs Advanced Locomotion.");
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
