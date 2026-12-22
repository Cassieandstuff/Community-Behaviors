#pragma once
// DebugFlags.h — the CANONICAL registry of Community Behaviors' runtime debug / diagnostic
// toggles. ONE place that enumerates every settings.ini flag and marker-file switch the plugin
// honors, so tooling (the Behavior Converter's Debug tab) renders them as toggles AUTOMATICALLY
// and nothing has to be listed twice.
//
// Dependency-free by design (plain data — no CommonLib, RE, or PCH), so the converter, which
// shares none of the plugin's engine bindings, can include this header directly.
//
// ADDING A FLAG: add ONE row to kFlags below, then wire its BEHAVIOR in the plugin (a flag
// inherently DOES something at runtime — that per-flag logic lives with the code it gates and
// can't be generated). The converter's Debug tab picks up the toggle with no further edits.

#include <array>
#include <string_view>

namespace CB::core::debug {

    enum class FlagKind {
        IniBool,     // a [section] key=true/false in Data/SKSE/Plugins/Community Behaviors/settings.ini
        MarkerFile,  // presence of a file under Data/community_behaviors/ (present == on)
    };

    struct Flag {
        std::string_view id;       // stable identifier (UI ##id + log key)
        FlagKind         kind;
        std::string_view section;  // ini section (IniBool); empty for MarkerFile
        std::string_view key;      // ini key (IniBool) OR marker filename (MarkerFile)
        bool             defOn;    // value when the key/marker is absent
        /// @brief defOn for a DEBUG (!NDEBUG) plugin build — differs from defOn only for a build-dependent default.
        /// @note The converter can't know which plugin build is installed, so it shows both.
        bool             defOnDebug;
        std::string_view label;    // UI label
        std::string_view help;     // one-line tooltip
    };

    // The registry. Array order == display order in the Debug tab.
    /// @note The plugin reads a flag only through FlagOn("<id>") (core/debug/Settings.h), which resolves the row's
    ///       section/key/kind/default — no reader carries its own copy of the strings.
    /// @note force_regenerate: the warm-up recompile is a pure optimization whose output persists on disk, so a
    ///       release build reuses it (fast start) while a debug build regenerates (the cache can't drift while
    ///       iterating on the converter/bundles). The shipped settings.ini leaves the key commented so the build
    ///       default applies until someone opts in.
    /// @note er_gate stays default-off in every build until the gate is verified in-engine (a fault blocks all
    ///       wildcards and T-poses every actor); unrelated to the watermark, which is always on.
    inline constexpr auto kFlags = std::to_array<Flag>({
        { "force_regenerate", FlagKind::IniBool, "Cache", "bForceRegenerate", false, true,
          "Force cache regenerate",
          "Recompile the whole behavior cache at launch instead of reusing the on-disk one. "
          "Build default differs (debug on / release off); an explicit key overrides either way." },
        { "er_gate", FlagKind::IniBool, "ERGate", "bEnable", false, false,
          "Engine Relay wildcard gate",
          "Inject BR_ERWildcardLock and gate every global wildcard on it (for Engine Relay to flip "
          "per-actor). Unproven — a broken gate blocks every wildcard and T-poses every actor." },
        { "conditions", FlagKind::IniBool, "Conditions", "bEnable", false, false,
          "OAR-parity conditions",
          "Install the conditional-setdata producer/matcher "
          "engine hooks. Unproven in a shipped build and inert until conditional replacements exist; "
          "off = no engine hooks installed." },
        { "relay_condition_trace", FlagKind::IniBool, "Debug", "bRelayConditionTrace", false, false,
          "Game condition trace (CBGameRelayCondition)",
          "Log each CBGameRelayCondition's first result for each character, then every change, with its expression and "
          "the actor's form ID. Off = no logging; the conditions work either way." },
        { "sequencer_disable", FlagKind::MarkerFile, "", "sequencer.disable", false, false,
          "Serial animation compile",
          "Compile native animations one at a time instead of across a worker pool — an escape hatch for "
          "a machine that shows trouble with the parallel compile (its output is byte-identical)." },
        { "havok_runtime", FlagKind::IniBool, "HavokRuntime", "bEnable", true, true,
          "Havok runtime takeover",
          "Run CB's reimplemented Havok behavior runtime in place of vanilla's (per class: [HavokRuntime] "
          "<Class>=off, or sOnly=<Class>,...): the CB SDK compiled into the plugin." },
        { "havok_type_registry", FlagKind::IniBool, "HavokRuntime", "bTypeRegistry", true, true,
          "Havok type registries",
          "Put CB's type-info, vtable-class and class-name registries in place of Havok's before the game starts it. "
          "They forward every call to vanilla's code, log each registration and count the loaded objects each class "
          "finishes (reported at kDataLoaded and after each game loads). Classes in sOwnTypes (default hkbClipGenerator) "
          "get CB's copy of their vtable on every loaded and cloned object. AE only." },
        { "animation64_readers", FlagKind::IniBool, "Animation64", "bReaders", false, false,
          "Animation 64 readers",
          "Run CB's own readers of the clip's binding index (clip activate/deactivate/isValid/rebind, the offset "
          "generator's sample, the synchronized clip's sync mark and activation) from the 64-bit slot instead of the "
          "16-bit field. Same behavior while every index fits 16 bits." },
        { "animation64_loader", FlagKind::IniBool, "Animation64", "bLoader", false, false,
          "Animation 64 loader + writer",
          "Run the clip loader (AnimationFileManagerSingleton's five slots, its resolver, triple lookup and binder) and "
          "LoadClips' index stamp from the clip's 64-bit slot, and the offset generator's loader calls with it. Same "
          "behavior while every index fits 16 bits. AE only." },
        { "animation64_watch", FlagKind::IniBool, "Animation64", "bReaderWatch", false, false,
          "Animation 64 reader watch",
          "Hardware watchpoints on the 16-bit binding index of the newest activated clips, logging each instruction that "
          "touches it (exe = not yet converted). A debug probe: it overwrites every thread's debug registers." },
        { "havok_activate_counter", FlagKind::IniBool, "Debug", "bHavokActivateCounter", true, true,
          "Clip activate counter",
          "Count hkbClipGenerator::activate calls through the Havok runtime's cell table, logging at every power "
          "of two — the proof that features can override reimplemented Havok functions. Observes only." },
        { "char_contact_probe", FlagKind::IniBool, "Debug", "bCharContactProbe", false, false,
          "Player contact probe",
          "Log the player's character-controller contacts (contact normal, hit triangle face normal, welding, and "
          "Bethesda's constraint decision) each time the contact set changes. Observes only." },
        { "char_support_strict", FlagKind::IniBool, "Character", "bStrictSupport", false, false,
          "Strict ground support",
          "Only a real supporting contact (a walkable one, or a step the controller accepted) marks a proxy character "
          "supported; a rejected step or a wall no longer does (Jolt's ground rule). Unproven in game." },
        { "char_stick_to_floor", FlagKind::IniBool, "Character", "bStickToFloorOnly", false, false,
          "Stick to floor only after walking off",
          "OnGround's unsupported down-cast (4x gravity toward a floor below) runs only right after the character "
          "walked off support (Jolt's StickToFloor); any other unsupported OnGround goes straight to InAir. Unproven "
          "in game." },
        { "char_state_wrapper", FlagKind::IniBool, "Character", "bStateWrapper", false, false,
          "Character state wrappers",
          "Step 1 of the character controller spec: OnGround, Jumping and InAir run through CB's wrapper states, which "
          "forward to vanilla and log that they ran for the player. Behaviour stays vanilla. Unproven in game." },
        { "char_floor_query", FlagKind::IniBool, "Character", "bFloorQueryObserve", false, false,
          "Floor query (observe)",
          "Step 2 of the character controller spec: run the ray-footprint floor query for the player after vanilla's "
          "support check and log its verdict against vanilla's. Observes only. Unproven in game." },
        { "char_ground_states", FlagKind::IniBool, "Character", "bGroundStates", false, false,
          "Ground states in charge",
          "Steps 3, 6 and 7 of the character controller spec: for the player, CB's wrapper states run Grounded / "
          "Airborne from the floor query (landing, stick-to-floor, gravity, jump launch, air control, velocity "
          "springs). Grounded means any ground under the feet: the player lands on it, and jumps from it while it is walkable. How "
          "much it holds them up is its support, easing from 1 at fSlidePullStart degrees (default 5) below the max "
          "slope to 0 at fSlidePullFull degrees (default 10) past it; as it drops, her legs push less against "
          "gravity, which carries her downhill once they cannot hold her, stick or no stick. Rising off the ground, landing and sticking to it are "
          "judged against the slope, not the world. A jump from the ground winds up for fJumpWindup seconds (default "
          "0.033) while the player keeps moving, then launches with the whole ground velocity (the run's slope "
          "momentum kept) plus a full-height push off the ground: straight up running uphill, along the ground's "
          "normal running downhill (as Sonic jumps); walking off meanwhile launches at once. Requires bStateWrapper. "
          "Unproven in game." },
        { "char_turn_solve", FlagKind::IniBool, "Character", "bTurnSolve", false, false,
          "Turn solve",
          "Moving, the velocity turns toward the stick by one unwrapped error (stick and camera together) instead of the "
          "carve's way-round latch and cone: a spin still circles, a camera turned against a held thumb turns the "
          "character the camera's way. It pivots when braking through beats arcing round by 0.05 s, once the "
          "stick has settled. Unproven in game." },
        { "char_solved_launch", FlagKind::IniBool, "Character", "bSolvedLaunch", false, false,
          "Solved launches",
          "For the player under bGroundStates: running at a fence or a low wall the jump can clear, the jump leaves at the "
          "spot and speed whose arc clears the top by fLaunchClearance (default 6 units): a press up to fJumpWindup early "
          "is held for that spot. With the stick held straight at one for a moment, at any gait, she vaults it with no press, up to "
          "100 units high (fLaunchAutoSpeed=0 = never); what her step height walks up is never vaulted. Nothing taller is touched. "
          "Unproven in game." },
        { "char_parkour", FlagKind::IniBool, "Character", "bParkour", true, true,
          "Parkour (beams)",
          "For the player under bGroundStates: on a top too thin to walk about on (a fence, a beam, a post) she moves along "
          "its middle and stops at its ends. Jump goes up onto a fence close in front, with no stick the one she faces, and off "
          "a beam to the next place that way; with the stick held at the next foothold a moment she steps to it by herself, at "
          "any gait, but never onto what her step height walks up. Holding Left Attack (bCarefulTrigger) and pushing off a side or "
          "an end takes her down it; on a ledge, with the stick away from the wall, it lets go. Runs the affordance ring. "
          "Unproven in game." },
        { "char_careful", FlagKind::IniBool, "Character", "bCarefulTrigger", true, false,
          "Left trigger: careful",
          "For the player with her weapons away: holding Left Attack she walks, and a press of Jump off a top or a ledge takes the next "
          "thing there is, not the leap that carries her on fastest. Pushing into an edge with it held takes her down it (to a hang "
          "where the fall is long); on a ledge, with the stick away from the wall, she lets go. Left Attack no longer draws the "
          "weapons then; Ready Weapon does." },
        { "char_free_foot", FlagKind::IniBool, "Character", "bFreeFoot", true, false,
          "Parkour: lands on the free foot",
          "A jump comes down on the other foot than it pushed off with, as a stride does: the pose search is told when a foot is to come down, and "
          "which. Needs an Advanced Locomotion with contact channels. Unproven in game." },
        { "char_run_over", FlagKind::IniBool, "Character", "bRunOver", true, false,
          "Parkour: runs over low things",
          "For the player under bParkour: with the stick held at a low top in her way for a moment, at any gait, she goes on to it by herself "
          "(a rock, a low fence, up to about knee high), on from one to the next, and off again with the speed she had. What her step height "
          "walks up (a kerb) is walked, never strided on to. Unproven in game." },
        { "char_through", FlagKind::IniBool, "Character", "bThrough", true, false,
          "Parkour: through openings",
          "For the player under bParkour: running straight at an opening she is too tall for, over an edge at her waist (a market stall, a "
          "window), with the stick held at it for a moment, she rolls through it and drops off the far side. Any gait from a run. "
          "Unproven in game." },
        { "char_npc_pursuit", FlagKind::IniBool, "Character", "bNpcPursuit", true, false,
          "NPCs follow their paths",
          "A managed NPC walking its path heads for a point ahead along it, further the faster it goes, and slows before a bend for what "
          "the bend lets its body take, rather than straight at the path's next point (which its acceleration carried it past: the drunken "
          "walk). Off: the engine's own aim. Unproven in game." },
        { "char_npc_roads", FlagKind::IniBool, "Character", "bNpcRoads", true, false,
          "NPCs keep to the roads",
          "Where Community Behaviors' router answers a human NPC's path, the game's roads (the navmesh it marks preferred) cost less than "
          "the ground off them, so a field is crossed only when it saves a third of the way. Off: the shortest way, roads or not. "
          "Unproven in game." },
        { "char_npc_walk_talk", FlagKind::IniBool, "Character", "bNpcWalkTalk", false, false,
          "NPCs face whom they talk to while walking",
          "A managed NPC talking while it walks turns to its listener, strafing or walking backwards, while the gap between them and its "
          "way is one those clips cover and it goes no faster than a walk; otherwise it faces its way. Off until NPC strafe and backpedal "
          "clips are in the databases NPCs search, and which of the game's dialogue fields name the listener is seen in game." },
        { "char_npc_talk_log", FlagKind::IniBool, "Debug", "bNpcTalkLog", true, false,
          "Log NPCs' talk while they walk",
          "Logs, when it changes, what the game says about a managed NPC's talk while it moves (the dialogue menu's speaker, the dialogue "
          "head-track target, the line's target, the voice timer) and whom that makes its listener. At most 400 lines a session." },
        { "char_hang_graph", FlagKind::IniBool, "Character", "bHangByGraph", true, false,
          "Parkour: her hang through the graph",
          "For the player under bParkour: her catch, her hang and going along a hold play through Advanced Locomotion's step states "
          "(TR_StepLeap, TR_OnCatch), as an NPC's do, her body still carried by the coded hang. Off: the coded hang's own clips (TR_Hang). "
          "Unproven in game." },
        { "char_leap_on", FlagKind::IniBool, "Character", "bLeapOn", true, false,
          "Parkour: leaps on by herself",
          "For the player under bParkour: hanging from a hold with the stick held on where no hand gets any further, she leaps to the "
          "next hold that way as if Jump were pressed. Off, each leap takes a press. Unproven in game." },
        { "char_affordances", FlagKind::IniBool, "Character", "bAffordances", false, false,
          "Affordance ring",
          "For the player: what the world offers near the predicted path (fences and tops, each a ledge's whole front "
          "edge), found by one traversal check a physics step along the path's legs in turn, kept while it is confirmed "
          "and near. On with bSolvedLaunch too, whose probe adds to it. Nothing reads it yet but the HUD." },
        { "char_debug_affordances", FlagKind::IniBool, "Character", "bDebugAffordances", false, false,
          "Paint affordances",
          "With bDebugHud: every record in the affordance ring painted orange (its front edge, rails back across its "
          "top, a fence's back edge), fading as it goes unconfirmed." },
        { "char_planes", FlagKind::IniBool, "Character", "bPlanes", false, false,
          "Constraint planes",
          "Step 4 of the character controller spec: for the player, the proxy's constraint planes follow the spec's "
          "edge rule and plane parameters instead of Bethesda's per-contact step and wall tests. Unproven in game." },
        { "char_step_query", FlagKind::IniBool, "Character", "bStepQuery", false, false,
          "Step query",
          "Step 5 of the character controller spec: for the player, an up-forward-down sweep steps over obstacles "
          "within step height when the slide falls short. Unproven in game." },
        { "char_pogo", FlagKind::IniBool, "Character", "bPogo", false, false,
          "Floating hull (pogo)",
          "For the player (and the ridden horse) under bGroundStates: the collision hull floats one step height above "
          "the feet, and a spring (3 Hz, damping 0.8, Box3D's dynamic mover) holds the feet on the floor the rays find "
          "under them, so stairs, kerbs and drops within step height are ridden smoothly instead of snapped; it replaces "
          "the step query and stick-to-floor. The floor is the one under the hull's axis while it is walkable, else the "
          "walkable ray nearest the feet (ledges, rails). A capsule hull keeps its top: its bottom moves up, and its "
          "height and radius come from the character file (characterControllerInfo) when it states them; any other hull "
          "(the horse's) floats whole, its top rising too. Unproven in game." },
        { "adv_input", FlagKind::IniBool, "Input", "bAdvancedInput", false, false,
          "Advanced Input",
          "CB reads every input event before the game does (the dispatch in PollInputDevices) into its own buffer: "
          "each button's press/release times and the sticks and mouse over the last frames, for CB's controller to "
          "query. Passes every event on to the game unchanged. AE only. Unproven in game." },
        { "adv_dodge", FlagKind::IniBool, "Dodge", "bAdvancedDodge", false, false,
          "Advanced Dodge",
          "The player dodges on CB's input: a tap of Sprint (hold to sprint), a key of its own, or a double tap of a "
          "direction ([Dodge] iTrigger 0/1/2, set in SKSE Menu Framework > Community Behaviors > Advanced Dodge). The "
          "direction is the move input's, relative to CB's camera, as one of 8 ways around the body (or none: N). CB "
          "charges the stamina ([Dodge] iStaminaMode, fStaminaCost, bRequireFullStamina) and raises the graph event "
          "AD_Dodge with AD_Direction (int, 0 = N, 1-8 = F, FR, R, BR, B, BL, L, FL) and AD_Angle (degrees clockwise "
          "from the facing); it waits while the graph's AD_IsDodging is true. Nothing plays until a graph answers "
          "AD_Dodge. Needs bAdvancedInput; the sprint tap needs bMovementModel. AE only. Unproven in game." },
        { "shout_movement", FlagKind::IniBool, "Shouts", "bShoutMovement", false, false,
          "Shouts in movement",
          "The switch for every shout use in CB's movement (the charge jump today); each use has its own switch too. "
          "Unproven in game." },
        { "shout_charge_jump", FlagKind::IniBool, "Shouts", "bChargeJump", false, false,
          "Whirlwind Sprint charge jump",
          "For the player under bGroundStates and bShoutMovement: landing with Jump held, and holding it "
          "fChargeJumpDelay seconds more (default 3), charges a launch straight up, "
          "if two or more of Whirlwind Sprint's words are unlocked (it need not be equipped, and no shout timer runs). "
          "Wuld comes as the charge starts, Nah at lock 1 (fChargeJumpLock1 of fChargeJumpTime), Kest at lock 2 "
          "(fChargeJumpTime seconds, with Kest unlocked); the launch fires the reached word's spell, sound and "
          "imagespace. Releasing before lock 2 gives the Nah launch, half of "
          "fChargeJumpHeight game units (fChargeJumpHoldMin of it released at once, all of it at the top of the hold); "
          "lock 2 gives all of it, times the graph's fJumpChargeScale. Falling back to the launch height does no fall "
          "damage. The graph sees fJumpChargeMeter, iJumpChargeWord, iJumpChargeWordMax, bJumpChargeApex, "
          "fJumpTimeToApex, fJumpVelocityZ and the events JumpChargeStart / Lock / Launch / Cancel / Apex; the charge "
          "plays on the shout layer (iCBShout 1, fShoutUpper and fShoutLegs eased over fShoutBlendTime). The player "
          "says vanilla's own lines: Wuld as the charge starts, Nah or Nah Kest at the launch. Unproven in game." },
        { "thuum_pool", FlagKind::IniBool, "Shouts", "bThuumPool", false, false,
          "Thu'um pool",
          "Under bShoutMovement: vanilla's shout cooldown becomes a pool. Each shout adds its cooldown to a debt "
          "instead of replacing the timer, and you may shout while the debt is under the pool's capacity: "
          "fThuumCapacityBase seconds plus fThuumCapacityPerSoul per dragon soul collected (the misc stat, so spending "
          "souls on words loses nothing), up to fThuumCapacityMax. The debt drains faster the longer no shout is used "
          "(fThuumRegenRamp per second); once the pool has emptied, that ramp grows fThuumDepletedPenalty times as fast "
          "until it is full; an emptied pool stays empty fThuumDepletedHold seconds first. The compass's shout meter "
          "shows what is left. A charge jump's launch adds the cooldown of the words it reached. The pool is full "
          "after a load. Unproven in game." },
        { "camera_rules", FlagKind::IniBool, "Camera", "bCameraRules", true, true,
          "Camera rules",
          "The rule files in SKSE/Plugins/Community Behaviors/Camera/*.json reshape CB's camera while their Animation Relay "
          "condition holds: CB's zoom (its range scaled, capped or remapped, a preferred distance to head for), the field of view, the "
          "shoulder offset and the anchor's lag, eased in and out. Inert with no rule "
          "files. Needs bCamera. Unproven in game." },
        { "camera_collide_thin", FlagKind::IniBool, "Camera", "bCollideThinObjects", false, false,
          "Camera: thin objects block",
          "Trees, poles and other thin objects pull the camera in like walls. Off, the camera passes them and only "
          "reacts when it would end up inside one. Needs bCamera. Unproven in game." },
        { "camera_no_probes", FlagKind::IniBool, "Camera", "bNoProbes", false, false,
          "Camera: no soft probes",
          "Turns off the four probes that push the camera away from nearby surfaces and slow the boom before contact, "
          "leaving only the hard sweep. Needs bCamera. Unproven in game." },
        { "camera", FlagKind::IniBool, "Camera", "bEnable", false, false,
          "CB camera",
          "CB drives the third-person camera: it keeps its own world yaw and pitch, so the body never snaps to the "
          "camera and turning the body never swings the camera; it follows a damped anchor (the player plus the "
          "Camera3rd bone's height) with vanilla's shoulder offsets, zoom and pitch zoom, then its own collision. "
          "Off while True Directional Movement or SmoothCam is loaded (they drive the same camera). Mounts, first person, killcams "
          "and furniture stay vanilla. SE and AE. Unproven in game." },
        { "physics_doors", FlagKind::IniBool, "Doors", "bPhysicsTest", false, false,
          "Physics door test",
          "Test: the farmhouse door (Sleeping Giant Inn, most Jarls' longhouses) is a simulated body on a hinge instead "
          "of an animation. Opening it swings it by a motor, walking into it pushes it, closing it latches it shut. It "
          "makes no sound: vanilla's door sounds play from the animation. Needs a full restart. AE only. Unproven in game." },
        { "char_movement_model", FlagKind::IniBool, "Character", "bMovementModel", false, false,
          "Movement model (GASP)",
          "The player moves like Unreal's Game Animation Sample character: the velocity accelerates toward the stick "
          "(560 units/s2, easing to 210 while sprinting fast), friction 5 swings it into turns and braking (1400 units/s2, "
          "350 when slowing from a faster gait) stops it, capped at the gait's own speed (every multiplier kept) times the "
          "slope factor: downhill x(1 + fSlopeSpeedDown x sin) up to 1.5 (default 1.0), uphill x(1 - fSlopeSpeedUp x sin) "
          "down to 0.7 (default 0.5), smoothed (it reads the ground states' floor, so needs bGroundStates or bPlanes). "
          "The stick is relative to CB's camera and the body turns toward where it is moving (halflife 0.1 s, at most "
          "200 deg/s in the air); while attacking, aiming, blocking or casting it faces the camera and strafes, its speed "
          "blending to MOVT's side and back speeds by direction. CB also owns sprinting: it stays on while toggled, "
          "pauses while blocking, airborne or (while strafing) moving more than 50 deg from the facing, and ends on "
          "stopping, running out of stamina or overencumbrance; you can jump while sprinting. Off under "
          "bAnimationDriven, bSpeedSynced and bIsSynced. Every frame it writes the stick into the player's graph: "
          "iCB_StickDirection (degrees clockwise from the facing, 0-359) and iCB_StickIntensity (0-100). Needs bCamera (in third person); off without it. AE only. "
          "Unproven in game." },
        { "horse_movement_model", FlagKind::IniBool, "Character", "bHorseMovementModel", false, false,
          "Horse movement model",
          "The horse the player rides moves with the player's movement model and the horse's own numbers (900 units/s2 "
          "acceleration, friction 3, braking 700 units/s2, facing halflife 0.15 s, at most 45 deg/s in the air, all "
          "starting values): the stick is relative to CB's camera, the horse faces where it moves and never strafes or "
          "backs up. Its turns are held to its grip (480 units/s2 sideways: wider at speed, never tighter than 105 units); "
          "it never brakes harder than a sliding stop (412 units/s2); asked more than 60 deg off its course it digs in, "
          "braking up to that sliding stop for a full reversal while its body swings up to 60 deg toward the stick ahead "
          "of its momentum, turns the rest on the spot, then drives out. Holding forward climbs a gait ladder at the horse's own speeds: walk, trot (40% of the way to "
          "canter), canter; the sprint toggle gallops; the walk toggle caps it at walk, and on a gamepad a light push "
          "holds walk, a half push trot. With bHorseProxyController on too, the horse jumps the moment you press (the "
          "jump clip's own later launch is dropped). Vanilla while mounting, dismounting, rearing or staggering, in dialogue, and "
          "while CB's camera does not drive the view (so needs bCamera with its mounted view). AE only. Unproven in game." },
        { "char_swim_component", FlagKind::IniBool, "Character", "bSwimComponent", false, false,
          "Swim component",
          "While the player or the ridden horse swims (vanilla's swimming state), the movement model eases for water: "
          "half the acceleration and braking, 60% of the friction, a 1.5x slower body turn, and no grip limit or dig-in "
          "turns. The player may dive, the horse swims at the surface (as in vanilla, which still moves both vertically). "
          "Needs bMovementModel or bHorseMovementModel. Unproven in game." },
        { "char_move_rules", FlagKind::IniBool, "Character", "bMovementRules", true, true,
          "Movement rules",
          "The rule files in SKSE/Plugins/Community Behaviors/Movement/*.json change how the player moves while their "
          "Animation Relay condition holds: speed scales and caps, the fastest gait, acceleration, friction, braking, turn "
          "rate, the slope's pull, motion-matching tags and graph variables, eased in and out. Inert with no rule files. "
          "Needs bMovementModel. Unproven in game." },
        { "horse_proxy_controller", FlagKind::IniBool, "Character", "bHorseProxyController", false, false,
          "Horses on the proxy controller",
          "Every mountable race (the horse or mount keyword, flying races excepted) is built on the player's kind of "
          "character controller, the proxy, instead of the rigid body. Applies to every horse, NPC horses too (they run "
          "vanilla's proxy logic). With bHorseMovementModel on as well, the horse you ride runs CB's ground layer under "
          "the player's flags (bStateWrapper, bGroundStates, bPlanes, bStepQuery): its footing is checked under its front "
          "and hind hooves (grounded when both stand; one end on ground holds it), and it walks up to 55 deg (the "
          "player 47). Read once as the game starts: changing it needs a restart. Unproven in game." },
        { "npc_controller", FlagKind::IniBool, "Character", "bNpcController", false, false,
          "Human NPCs on the Advanced Controller",
          "Every race with the NPC keyword is built on the proxy controller, and each NPC in high process runs the player's "
          "movement model, ground layer and predictor, with its AI package's movement frame in place of the stick. With "
          "bMotionMatching on, those whose graph has the add-on also motion match, and the AI's canned turns at the start "
          "and end of a path stay out of their way. Creatures stay vanilla. Read once as the "
          "game starts: changing it needs a restart. An experiment: costly, and unproven in game." },
        { "char_sprint_free_out_of_combat", FlagKind::IniBool, "Character", "bSprintNoDrainOutOfCombat", true, true,
          "Free sprinting out of combat",
          "The player's sprint costs no stamina while out of combat; in combat it drains as vanilla's. Followers are "
          "unaffected. AE only. Unproven in game." },
        { "char_debug_hud", FlagKind::IniBool, "Character", "bDebugHud", false, false,
          "Character debug HUD",
          "Draws the player's controller state over the game: the collision shape's capsules (cyan; its box when part of "
          "it is no capsule), the floor-query rays (green walkable, red steep or "
          "wall, grey miss), under bPogo the pogo spring from the floating hull down to the floor it stands on (green "
          "pushing up, blue pulling down, grey at rest; a white cross at the feet), the output, desired and slide (orange) velocity arrows, the stick's direction (yellow arrowhead) and the "
          "body's facing (white tick) on the ring (needs bMovementModel), the ring and predicted path shaded by support (green "
          "holds, orange slides, blue airborne), falls "
          "and jumps included (needs bPredictorObserve), and a text panel (mode, verdict, timers, the movement model's "
          "speed and cap, the sprint state, iState). Hidden while the game is paused." },
        { "char_predictor", FlagKind::IniBool, "Character", "bPredictorObserve", false, false,
          "Trajectory predictor (observe)",
          "Step 8 of the character controller spec: predict the player's trajectory (1 s ahead) every step and log "
          "its error against where the player actually went. Under bMovementModel it runs the movement model itself "
          "from the player's current velocity and facing, the stick held; walking off a ledge or jumping predicts the fall and where it "
          "lands. Observes only. Unproven in game." },
        { "char_load_report", FlagKind::IniBool, "Debug", "bLoadReport", true, true,
          "Controller load report",
          "Every 30 s, log the frame time beside what the Advanced Controller did per frame: player and NPC trajectory "
          "predictions and the time they took, floor rays and shape sweeps, and how many NPCs it manages. With bTracy, the same "
          "numbers plot every frame. Off = no present hook of its own." },
        { "char_motion_matching", FlagKind::IniBool, "Character", "bMotionMatching", false, false,
          "Motion matching (prototype)",
          "Needs the Motion Matching add-on (Motion Matching.hky, the clips, and Motion Matching Wiring.hky, which switches "
          "locomotion to them) and bPredictorObserve. For the player, CB searches the "
          "add-on's clips every update for the frame whose next second best matches the predicted trajectory and the "
          "current pose, and plays it through the add-on's graph; NPCs keep vanilla locomotion. Only the databases the "
          "add-on's chooser picks are searched: each frame CB computes Unreal's Game Animation Sample inputs (movement "
          "mode, rotation mode, movement state, gait, stance, starting, pivoting, landing, turn in place, spin; "
          "iMMDatabaseLOD, default 0, as the LOD) and writes them as MM_* graph variables. Costs carry each database's "
          "additive biases (base, looping, and continuing for the playing frame), weighed by each database's profile. "
          "The search rules are the add-on's graph variables, which settings.ini [GraphVariables] sets by name "
          "(Name = value): it searches every MM_SearchInterval (default 0.1 s); a pick plays at least MM_MinDwell "
          "(0.3 s, MM_ForcedDwell 0.1 after a jump in the request), switches are MM_SwitchFloor (0.1 s) apart, and a "
          "candidate must beat the playing frame by MM_SwitchMargin (0.12 of its cost); MM_IgnoreSurrounding (10) "
          "frames either side of the playing one are no candidate. GASP's rules are all of those at 0, which our dead "
          "blend shows as skating feet. A change of those inputs that drops the playing database switches at once. Each "
          "switch is dead-blended over the switches still blending (up to 4 at once): the old clip's pose coasts at its "
          "velocity, slowing with an MM_BlendDecay halflife (default 0.1 s), while the new one blends in over "
          "MM_BlendTimeGround seconds (default 0.2), MM_BlendTimeLand just landed (0.2), MM_BlendTimeJump rising in the "
          "air (0.15) or MM_BlendTimeAir (0.2); 0 = hard cuts. The root takes the new pose at once; the bones the search "
          "matches on (the feature channels' bone sets: the feet and the pelvis) and every bone up their parent chains in "
          "0.3 of the time, the rest in all of it. A pick's stretch of motion stays banned for MM_ReselectTime seconds (default 0.3). Without "
          "the add-on it does nothing. Prototype." },
        { "foot_ik", FlagKind::IniBool, "FootIk", "bEnable", false, false,
          "FABRIK foot IK",
          "CB's foot IK: every character with foot IK data (creatures and people) runs CB's driver. Vanilla still finds "
          "each foot's ground target, rolls the foot to it and sinks the whole body; CB bends the legs and the spine (the "
          "three pieces below, each on unless turned off). Logs once per creature the chains and one frame's ankle "
          "targets. Unproven in game." },
        { "foot_ik_legs", FlagKind::IniBool, "FootIk", "bLegs", true, true,
          "Foot IK: FABRIK legs",
          "With bEnable: each leg bends with FABRIK over its whole chain (a horse's shoulder blade or femur down to the "
          "hoof), every joint hinging the way the animation bends it and never through straight, the knee one way within "
          "the data's range. Off = vanilla's two-joint bend (and no spine bend, which needs these legs)." },
        { "foot_ik_body", FlagKind::IniBool, "FootIk", "bBody", true, true,
          "Foot IK: spine bend",
          "With bEnable and bLegs: a creature with a hind and a fore anchor (a horse's pelvis and ribcage) bends its spine "
          "so the fore end rises or drops by what its legs ask beyond the hind end's; each spine joint folds at most 10 "
          "degrees past the animation. Vanilla's sink keeps the whole body's height. Off = the spine as animated." },
        { "foot_ik_tilt", FlagKind::IniBool, "FootIk", "bTilt", true, true,
          "Foot IK: ground tilt",
          "With bEnable: a creature with a hind and a fore anchor tilts toward the slope between its hind and fore hooves "
          "at the graph's align gain (through vanilla's channel into the controller's pitch). Off = vanilla's tilt." },
        { "hand_ik", FlagKind::IniBool, "HandIk", "bEnable", false, false,
          "Hand IK and root docking",
          "CBHandIkModifier: each enabled hand reaches for its bound target, its arm (the character data's "
          "handIkDriverInfo: shoulder, elbow, wrist) solved with FABRIK after foot IK, fading in and out; with a "
          "dockWeight the root also travels over dockDuration so the hands land, while the graph drives the actor "
          "(bAnimationDriven / bIsSynced). Characters without foot IK data get no arm solve yet. Logs each character's "
          "arms once. Off = the modifier does nothing. Unproven in game." },
        { "runtime_trace", FlagKind::IniBool, "Debug", "bRuntimeTrace", false, false,
          "Runtime graph-variable trace",
          "Log live behavior-graph variable values (the classes/vars a debug/*.yaml probe names via its "
          "watch: list) per-frame ON CHANGE to a greppable file." },
        { "float_slots", FlagKind::IniBool, "Debug", "bFloatSlots", false, false,
          "Animation float slots",
          "Log every float slot of the player's skeleton (its name and value, - when no clip writes it) when one changes, "
          "at most four times a second. Third person only." },
        { "hitch_watch", FlagKind::IniBool, "Debug", "bHitchWatch", true, true,
          "Hitch watch",
          "Times every hook subscriber and the background workers. Once a second in which a frame took over 50 ms, the log names "
          "what the plugin spent and by whom; once a minute, what it spent in all. Off = nothing timed." },
        { "tracy", FlagKind::IniBool, "Debug", "bTracy", false, false,
          "Tracy profiler",
          "Start the Tracy profiler client built into the plugin: zones on every hook subscriber, the warm-up and motion "
          "matching, plots, and a frame mark per present. It records only while a Tracy 0.13.1 viewer on this machine is "
          "connected. Off = no profiler thread and no socket." },
        { "ui_test_modal", FlagKind::IniBool, "Debug", "bUiTestModal", false, false,
          "UI test prompt",
          "Show a Yes/No prompt over the game at start-up (AE only): the game gets no input and a cursor is drawn until it "
          "is answered. Enter and Escape answer No. For trying the UI host's input path. Off = nothing shown." },
    });

}  // namespace CB::core::debug
