#include "PCH.h"

#include "CharCareful.h"
#include "CharRail.h"
#include "CharTravel.h"
#include "CharWall.h"
#include "CharGraph.h"
#include "CharHang.h"
#include "CharThrough.h"

#include "CharDebugHud.h"
#include "CharMovementTuning.h"
#include "CharFacing.h"
#include "CharDragon.h"
#include "CharPresses.h"
#include "CharStick.h"
#include "CharItemReach.h"
#include "CharMoves.h"
#include "CharGround.h"
#include "CharComponents.h"
#include "CharMovementModel.h"
#include "CharMotionMatching.h"
#include "CharMoveRules.h"
#include "CharSpeedProfile.h"
#include "CharTalk.h"

#include <platform/game/DefaultObjects.h>
#include <platform/profile/Hitch.h>
#include <features/Camera/Camera.h>
#include <features/Camera/CameraLock.h>
#include <features/Advanced Input/History.h>
#include <hky/locomotion/Horse.h>
#include <hky/locomotion/RootTurn.h>
#include <platform/game/Movement.h>
#include <platform/hooks/Override.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <format>
#include <limits>
#include <mutex>
#include <string>
#include <unordered_map>

/// @file
/// @brief The frame drivers. The player's (char_movement_model, which the compatibility list switches off under TDM): each frame the engine computes its frame from
///        forward-only input, so its speed is the gait's forward speed with every multiplier; CB then steps the movement
///        model (CharMovementModel) with the stick, that speed as the cap, the slope and MOVT's direction ratios, and
///        hands the engine the model's velocity and facing. The ridden horse's (horse_movement_model, OnHorseFrame).
/// @note It holds the player only while CB's camera drives the third-person camera (camera::ControlYaw): the stick is
///       relative to the camera's yaw. Otherwise the frame stays the engine's.
/// @note The facing goes through the frame's turn rate, which Actor_ApplyFrameMovement applies to the heading before it
///       moves the actor (platform/game/Movement.h), so the direction is written relative to the new heading.

namespace CB::feature::controller {

    namespace {

        namespace hooks = platform::hooks;
        namespace game  = platform::game;
        using Frame     = hooks::Override<&game::MovementControllerNPC_ComputeFrameMovement>;

        using hky::locomotion::kStickDeadzone;
        /// @brief How far ahead of the player the camera-facing target sits: far enough that its bearing is the
        ///        camera's yaw from anywhere the player moves within a frame.
        constexpr float kFaceCameraReach = 100000.0f;
        constexpr float kMagnetReach     = 400.0f;      ///< units
        constexpr float kMagnetCone      = 1.0471976f;  ///< 60 deg either side of the aim
        constexpr float kNpcStillSpeed   = 1.0f;        ///< game units/s: an AI asking for less stands

        RE::Actor* PlayerOf(RE::MovementControllerNPC* controller)
        {
            auto* player = RE::PlayerCharacter::GetSingleton();
            if (!player) return nullptr;
            const auto& mc = player->GetActorRuntimeData().movementController;
            return mc && static_cast<void*>(mc.get()) == controller ? player : nullptr;
        }

        /// @brief The raw stick this frame (PlayerControls moveInputVec before CB rewrites it), for StickHeading.
        /// @note Published, not re-read: the rewrite stands while the engine computes the frame, and readers on other
        ///       threads (the graph's predictor) must never see it as the stick.
        struct Stick {
            std::atomic<float>  x{ 0.0f }, y{ 0.0f };
            std::atomic<double> at{ -1.0e9 };
        };
        Stick g_stick;

        /// @brief The smoothed slope factor (ch::SlopeSpeedScale) the cap carries.
        struct Slope {
            bool  init  = false;
            float scale = 1.0f;
            float rate  = 0.0f;
        };

        /// @brief The engine's own frame speed and direction (angles[2]) last frame (before CB's model) and what CB
        ///        handed on.
        struct EngineSpeed {
            bool  have       = false;
            float engine     = 0.0f;
            float written    = 0.0f;
            float engineDir  = 0.0f;
            float writtenDir = 0.0f;
        };

        /// @brief One driven actor's frame state, carried from frame to frame.
        struct Driven {
            bool        init = false;   ///< the model has stepped since it last restarted from the engine's frame
            move::State state;
            /// @brief The stick's history and what it decided last (hky::locomotion::StickIntent); the player's alone.
            hky::locomotion::InputRing    ring;
            hky::locomotion::IntentMemory intent;
            float                         ringClock = 0.0f;   ///< seconds the ring's readings are stamped in
            /// @brief The last frame's stick motion and spin, for the gestures' rising edges (RecordGestures).
            hky::locomotion::StickMotion  lastMotion   = hky::locomotion::StickMotion::Hold;
            bool                          lastSpinning = false;
            Slope       slope;
            EngineSpeed engineSpeed;
            /// @brief The engine's speed for each gait once it last held steady (SettledEngine), the last frame's, and how many frames it held.
            std::array<float, 4> engineSettled{};
            float                engineLast   = 0.0f;
            int                  engineSteady = 0;
        };

        /// @brief The speed the engine's cap is going to: while it climbs (0.18 s from a stand to a run), the speed it last settled at for this
        ///        gait; else where it is. For the search only (WalkAhead.h's WalkNow::caps, pose-node): told the climbing cap, it read her as
        ///        staying slow and picked a run loop before every run start. The model still steps with the cap where it is.
        float SettledEngine(Driven& d, Gait gait, float engine)
        {
            constexpr float kSteady = 0.5f;   ///< units/s a frame: no more change than this is the cap holding
            constexpr int   kFrames = 3;
            const auto      g       = (std::min)(static_cast<std::size_t>(gait), d.engineSettled.size() - 1);
            const bool      rising  = engine > d.engineLast + kSteady;
            /// @note Never a stand's 0: the engine may keep the gait while she stands, and the start from a stand is what it is kept for.
            if (std::fabs(engine - d.engineLast) <= kSteady) {
                if (++d.engineSteady >= kFrames && engine >= 1.0f) d.engineSettled[g] = engine;
            } else
                d.engineSteady = 0;
            d.engineLast = engine;
            return rising && d.engineSettled[g] > engine ? d.engineSettled[g] : engine;
        }
        /// @brief Every driven actor's state, by FormID (the player today; a ridden horse next).
        /// @note  Each actor's frame runs on one movement job at a time, so only that actor's frame touches its entry: the
        ///        lock guards the table, not the entries. Map nodes are stable, so an entry's reference outlives later
        ///        inserts. Never pruned: a handful of actors.
        struct DrivenTable {
            std::mutex                              lock;
            std::unordered_map<RE::FormID, Driven> byActor;

            Driven& Of(RE::FormID actor)
            {
                std::scoped_lock guard(lock);
                return byActor[actor];
            }
        };
        DrivenTable       g_driven;

        const input::MomentId kStickSnap = input::RegisterMoment("StickSnap");
        const input::MomentId kStickSpin = input::RegisterMoment("StickSpin");

        /// @brief The stick's gestures into the action history (Advanced Input/History.h), as they start: a snap with
        ///        the heading it snapped to, a spin (IntentRules::spinRate for spinHold) with its way round as the detail,
        ///        +1 clockwise and -1 the other way. A spin attack or a directional one reads them like any moment.
        void RecordGestures(const RE::Actor* actor, Driven& d, const hky::locomotion::Intent& intent)
        {
            using hky::locomotion::StickMotion;
            const auto event = hky::locomotion::HistoryPhase::Event;
            if (intent.motion == StickMotion::Snap && d.lastMotion != StickMotion::Snap) input::RecordFor(actor, kStickSnap, event, 0, intent.heading);
            if (intent.spinning && !d.lastSpinning) input::RecordFor(actor, kStickSpin, event, intent.thumbRate >= 0.0f ? 1 : -1, intent.heading);
            d.lastMotion   = intent.motion;
            d.lastSpinning = intent.spinning;
        }
        std::atomic<int>  g_restoreLogs{ 0 }, g_keepLogs{ 0 };
        std::atomic<bool> g_loggedTargetSpeed{ false };

        /// @brief What CurrentSpeed and CurrentIntent hand out, stamped with the frame that wrote it, by FormID.
        struct Published {
            FrameSpeed              speed;
            hky::locomotion::Intent intent;
            double                  at = -1.0e9;
        };
        struct PublishedTable {
            std::mutex                                lock;
            std::unordered_map<RE::FormID, Published> byActor;
        };
        PublishedTable   g_published;

        /// @brief WantFacing's yaws, by FormID.
        struct Wanted {
            float  yaw = 0.0f;
            double at  = -1.0e9;
        };
        struct WantedTable {
            std::mutex                             lock;
            std::unordered_map<RE::FormID, Wanted> byActor;
        };
        WantedTable      g_wanted;
        /// @brief The longest a wanted facing holds, and how near it is there (seconds, radians).
        constexpr double kWantedFor = 3.0;
        constexpr float  kFacesIt   = 0.09f;
        constexpr double kStale = 0.5;

        double Now() { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); }

        /// @brief The facing `actor` still has to turn to, standing at `yaw`; `yaw` itself when there is none.
        float FacingWanted(RE::FormID actor, float yaw, bool standing)
        {
            std::scoped_lock lock(g_wanted.lock);
            const auto       it = g_wanted.byActor.find(actor);
            if (it == g_wanted.byActor.end()) return yaw;
            if (!standing || Now() - it->second.at > kWantedFor || std::fabs(hky::locomotion::HeadingDelta(yaw, it->second.yaw)) < kFacesIt) {
                g_wanted.byActor.erase(it);
                return yaw;
            }
            return it->second.yaw;
        }

        using hky::locomotion::kNoDirection;

        /// @brief locomotion::Face onto the frame's turn[2] and angles[2].
        void Face(game::MovementFrame* out, float heading, float yaw, float worldDir, float dt)
        {
            hky::locomotion::Face(out->turn[2], out->angles[2], heading, yaw, worldDir, dt);
        }

        /// @brief locomotion::StickHeadingOf for the game's stick vector.
        bool StickHeadingOf(RE::NiPoint2 stick, float cameraYaw, float& heading)
        {
            return hky::locomotion::StickHeadingOf(stick.x, stick.y, cameraYaw, heading);
        }

        /// @brief settings.ini `[Character] fStickMoveThreshold`: the stick length (0..1) from which the player moves, at a
        ///        gait's one speed (StickRunThreshold splits walk from run); below it (past kStickDeadzone) the stick only
        ///        turns them in place.
        /// @note  Why fixed speeds: the clips cover each gait at one speed, so a slower stick slid (GASP's own advice is its
        ///        Fixed Speed - Walk/Run stick mode). Variable speed waits on distance matching.
        float StickMoveThreshold()
        {
            static const float threshold = std::clamp(SettingFloat("fStickMoveThreshold", 0.35f), kStickDeadzone, 1.0f);
            return threshold;
        }

        /// @brief settings.ini `[Character] fStickRunThreshold`: the stick length (0..1) from which a running player runs;
        ///        between StickMoveThreshold and it they walk, at the type's walk speed.
        /// @note  The engine's own stick-to-speed is an analog curve (PlayerControls 0x14079b3c0), not a gait: with the
        ///        input written at full length it would always run.
        float StickRunThreshold()
        {
            static const float threshold = std::clamp(SettingFloat("fStickRunThreshold", 0.8f), StickMoveThreshold(), 1.0f);
            return threshold;
        }

        /// @brief `actor`'s intent rules, the unset stick lengths (tuning::GameStickIntent) filled from the game's stick
        ///        thresholds: moveExit and runExit 0.1 under their enters, commitLength runEnter.
        hky::locomotion::IntentRules IntentRulesOf(RE::Actor* actor)
        {
            hky::locomotion::IntentRules r = tuning::IntentOf(actor->GetFormID());
            if (r.moveEnter <= 0.0f) r.moveEnter = StickMoveThreshold();
            if (r.runEnter <= 0.0f) r.runEnter = StickRunThreshold();
            if (r.moveExit <= 0.0f) r.moveExit = r.moveEnter - 0.1f;
            if (r.runExit <= 0.0f) r.runExit = r.runEnter - 0.1f;
            if (r.commitLength <= 0.0f) r.commitLength = r.runEnter;
            r.moveExit = std::clamp(r.moveExit, kStickDeadzone, r.moveEnter);
            r.runExit  = std::clamp(r.runExit, r.moveEnter, r.runEnter);
            return r;
        }

        /// @brief While CB holds the player, the move input is CB's to rewrite: forward at full length, or none for a light
        ///        stick (StickMoveThreshold), which only turns the player.
        /// @note Why: the engine then computes a native forward frame (forward direction, forward MOVT speed with every
        ///       multiplier), which is the model's cap; the direction is the model's, written after. The player-controls
        ///       agents read PlayerControls::data.moveInputVec while computing this frame, so it is rewritten before
        ///       `next` and the raw stick put back after.
        /// @note PlayerControls rebuilds moveInputVec from zero on every input dispatch (0x14079a970), so outside the
        ///       frame it is the raw stick.
        void RewriteInput(RE::PlayerControls* controls, RE::NiPoint2 raw)
        {
            const float len = std::sqrt(raw.x * raw.x + raw.y * raw.y);
            if (len < kStickDeadzone) return;
            controls->data.moveInputVec = RE::NiPoint2(0.0f, len < StickMoveThreshold() ? 0.0f : 1.0f);
        }

        /// @brief Writes the player's stick into the graph as `iCB_StickDirection` and `iCB_StickIntensity`
        ///        (locomotion::StickInputOf: degrees clockwise from the facing, percent), every frame.
        /// @note  Why: vanilla's graphs have no stick variable; a dodge's 2D blend space binds to these. Int variables bind
        ///        to float members: the binding converts. Every frame rather than on change, since a reloaded graph starts
        ///        from its own defaults.
        /// @note  Without CB's camera (`cameraYaw` = the facing) the stick reads relative to the body.
        void PublishStick(RE::Actor* player, RE::NiPoint2 raw, float cameraYaw, float heading)
        {
            static const RE::BSFixedString direction("iCB_StickDirection");
            static const RE::BSFixedString intensity("iCB_StickIntensity");
            /// @note The player's frame only, one at a time.
            static int held = 0;
            const auto in   = hky::locomotion::StickInputOf(raw.x, raw.y, cameraYaw, heading, held);
            held            = in.direction;
            SetGraphInt(player, direction, in.direction);
            SetGraphInt(player, intensity, in.intensity);
        }

        /// @brief Whether the player is doing something aimed (an attack or a bow, blocking, casting): then the body
        ///        faces the camera and strafes.
        float MagnetizedAim(RE::Actor* actor, float heading);

        /// @brief Where an attack goes: while the camera is locked onto a fight, at its primary target (the stick does not
        ///        redirect it; a flick of the look stick changes the target); otherwise the stick's heading, magnetized.
        float AttackAim(RE::Actor* actor, bool haveStick, float stickHeading, float heading)
        {
            float x = 0.0f, y = 0.0f;
            if (camera::lock::Primary(x, y)) {
                const RE::NiPoint3 at = actor->GetPosition();
                return std::atan2(x - at.x, y - at.y);
            }
            return MagnetizedAim(actor, haveStick ? stickHeading : heading);
        }

        bool Aiming(RE::Actor* actor)
        {
            return actor->AsActorState()->GetAttackState() != RE::ATTACK_STATE_ENUM::kNone || actor->IsBlocking() || actor->WhoIsCasting() != 0;
        }

        /// @brief The graph flag under which the graph drives the speed itself (ch::GraphMovesActor's, or speed-synced),
        ///        the frame then left alone; empty when none is set.
        /// @brief How fast (rad/s) an attack the graph moves may turn the player toward the aim (the stick, magnetized): the attack-steering seam.
        /// @note The rates are CBMotionModifier's (attackTurnRate, attackCommitTurnRate), so the graph sets and binds them;
        ///       which applies is the attack's state: the first through the wind-up (kDraw), between chained attacks
        ///       (kNextAttack) and while a bow is drawn, the second from the swing on, so a committed strike holds its line.
        float AttackTurnRate(RE::Actor* actor)
        {
            using A                    = RE::ATTACK_STATE_ENUM;
            const tuning::Extras rates = tuning::ExtrasOf(actor->GetFormID());
            switch (actor->AsActorState()->GetAttackState()) {
            case A::kDraw:
            case A::kNextAttack:
            case A::kBowDraw:
            case A::kBowAttached:
            case A::kBowDrawn:
            case A::kBowNextAttack:
                return rates.attackTurnRate;
            default:
                return rates.attackCommitTurnRate;
            }
        }

        /// @brief Whether the actor is in a melee attack (any attack state below the bow's).
        bool MeleeAttacking(RE::Actor* actor)
        {
            using A       = RE::ATTACK_STATE_ENUM;
            const A state = actor->AsActorState()->GetAttackState();
            return state != A::kNone && state < A::kBowDraw;
        }

        /// @brief Melee magnetism: the attack's aim pulled toward the closest hostile combatant near it.
        /// @note The pull fades with the angle off the aim (full at 0, none at kMagnetCone) and the closer of two candidates
        ///       wins, so the stick still chooses who is hit; past kMagnetReach nobody pulls.
        float MagnetizedAim(RE::Actor* player, float aim)
        {
            auto* lists = RE::ProcessLists::GetSingleton();
            if (!lists) return aim;
            const RE::NiPoint3 at = player->GetPosition();
            float              best = kMagnetReach, pull = 0.0f;
            for (const RE::ActorHandle& handle : lists->highActorHandles) {
                const auto actor = handle.get();
                if (!actor || actor.get() == player || actor->IsDead() || !actor->IsHostileToActor(player)) continue;
                const RE::NiPoint3 p    = actor->GetPosition();
                const float        dx   = p.x - at.x, dy = p.y - at.y;
                const float        dist = std::hypot(dx, dy);
                if (dist >= best) continue;
                const float off = WrapPi(std::atan2(dx, dy) - aim);
                if (std::abs(off) >= kMagnetCone) continue;
                best = dist;
                pull = off * (1.0f - std::abs(off) / kMagnetCone);
            }
            return aim + pull;
        }

        const char* GraphDrivesSpeed(RE::Actor* actor)
        {
            static const RE::BSFixedString speedSynced("bSpeedSynced");
            if (const char* moves = GraphMovesActor(actor); *moves) return moves;
            bool on = false;
            if (GetGraphBool(actor, speedSynced, on) && on) return "bSpeedSynced";
            return "";
        }

        std::atomic<int> g_diagLogs{ 0 };
        bool             DiagBudget() { return g_diagLogs.fetch_add(1, std::memory_order_relaxed) < 600; }

        Gait GaitOf(RE::Actor* actor)
        {
            const auto* state = actor->AsActorState();
            return state->IsSprinting() ? Gait::Sprint : state->IsRunning() ? Gait::Run : state->IsWalking() ? Gait::Walk : Gait::None;
        }

        /// @brief MOVT's left, right and back speeds as fractions of its forward speed, for the gait's column (walk, or run
        ///        for run and sprint).
        void DirectionRatios(RE::Actor* actor, Gait gait, move::Caps& caps)
        {
            auto* process = actor->GetActorRuntimeData().currentProcess;
            auto* high    = process ? process->high : nullptr;
            if (!high) return;
            using Dir         = RE::Movement::SPEED_DIRECTIONS;
            const auto& sp    = high->currentMovementType.defaultData.speeds;
            const int   col   = gait == Gait::Walk ? RE::Movement::MaxSpeeds::kWalk : RE::Movement::MaxSpeeds::kRun;
            /// @note A direction with no speed in the gait's column falls back to the run column's ratio: NPCSprinting has
            ///       no left or right speed at all, which capped a sprinting strafe at zero.
            const auto ratio = [&](Dir::SPEED_DIRECTION d, float& out) {
                for (const int c : { col, static_cast<int>(RE::Movement::MaxSpeeds::kRun) }) {
                    if (sp[Dir::kForward][c] > 0.0f && sp[d][c] > 0.0f) {
                        out = sp[d][c] / sp[Dir::kForward][c];
                        return;
                    }
                }
            };
            ratio(Dir::kLeft, caps.left);
            ratio(Dir::kRight, caps.right);
            ratio(Dir::kBack, caps.back);
        }

        /// @brief Once per gait: the MOVT speeds beside GASP's absolute sprint thresholds, which were converted from
        ///        centimetres and not rescaled to Skyrim's speeds.
        void LogSpeeds(RE::Actor* actor, Gait gait, float full)
        {
            static std::array<std::atomic<bool>, 4> logged{};
            auto& once = logged[static_cast<std::size_t>(gait) & 3];
            if (gait == Gait::None || full <= 0.0f || once.exchange(true)) return;
            auto* process = actor->GetActorRuntimeData().currentProcess;
            auto* high    = process ? process->high : nullptr;
            if (!high) return;
            using Dir      = RE::Movement::SPEED_DIRECTIONS;
            const auto& sp = high->currentMovementType.defaultData.speeds;
            static constexpr const char* kNames[4] = { "none", "walk", "run", "sprint" };
            LOG_INFO("movement: {} - engine forward speed {:.0f}; MOVT '{}' walk F/L/R/B {:.0f}/{:.0f}/{:.0f}/{:.0f}, run {:.0f}/{:.0f}/{:.0f}/{:.0f}; "
                     "GASP's sprint ramps: acceleration over {:.0f}->{:.0f}, friction over 0->{:.0f}",
                     kNames[static_cast<int>(gait) & 3], full, high->currentMovementType.typeName.c_str(), sp[Dir::kForward][0], sp[Dir::kLeft][0],
                     sp[Dir::kRight][0], sp[Dir::kBack][0], sp[Dir::kForward][1], sp[Dir::kLeft][1], sp[Dir::kRight][1], sp[Dir::kBack][1],
                     tuning::Current().sprintAccelFrom, tuning::Current().sprintAccelTo, tuning::Current().sprintFrictionTo);
        }

        void PublishFrame(RE::FormID actor, const FrameSpeed& speed, const hky::locomotion::Intent& intent)
        {
            std::scoped_lock lock(g_published.lock);
            g_published.byActor[actor] = Published{ speed, intent, Now() };
        }

        float CapNow(const move::Caps& caps, const move::Input& in, const move::State& s)
        {
            return move::MaxSpeed(caps, in.mode, std::hypot(s.vx, s.vy) > 1.0f ? std::atan2(s.vx, s.vy) : s.yaw, s.yaw);
        }

        bool Airborne(RE::Actor* actor)
        {
            auto* ctrl = actor->GetCharController();
            if (!ctrl) return false;
            const auto state = ctrl->context.currentState;
            return state == RE::hkpCharacterStateType::kInAir || state == RE::hkpCharacterStateType::kJumping;
        }

        /// @brief Who steers the player this frame while CB would hold them.
        enum class Steer : std::uint8_t {
            Player,     ///< the player's own input: CB's model drives
            Dialogue,   ///< the dialogue menu is open: CB holds still and faces the speaker
            Vanilla,    ///< AI-driven (scenes, packages) or movement controls disabled: vanilla's, untouched
        };

        /// @param speaker set to the dialogue speaker's position when the result is Dialogue and one resolves
        Steer WhoSteers(RE::MovementControllerNPC* controller, bool& haveSpeaker, RE::NiPoint3& speaker)
        {
            haveSpeaker = false;
            if (auto* topics = RE::MenuTopicManager::GetSingleton(); topics && topics->menuOpen) {
                if (const auto ref = topics->speaker.get()) {
                    speaker     = ref->GetPosition();
                    haveSpeaker = true;
                }
                return Steer::Dialogue;
            }
            if (controller->GetAIDriven()) return Steer::Vanilla;
            if (auto* controls = RE::ControlMap::GetSingleton(); controls && !controls->IsMovementControlsEnabled()) return Steer::Vanilla;
            return Steer::Player;
        }

        /// @brief Puts the engine's own speed and direction back before it computes a frame from them (see OnFrame's note).
        void PutEngineStateBack(const EngineSpeed& es, RE::MiddleHighProcessData& mh)
        {
            if (!es.have) return;
            const float seen = mh.currentMovementSpeed;
            if (std::fabs(seen - es.written) <= 1.0e-3f * (std::max)(1.0f, std::fabs(es.written))) {
                if (es.written != es.engine && g_restoreLogs.fetch_add(1, std::memory_order_relaxed) < 5)
                    LOG_INFO("movement: engine speed state put back {:.1f} -> {:.1f}", seen, es.engine);
                mh.currentMovementSpeed = es.engine;
            } else if (g_keepLogs.fetch_add(1, std::memory_order_relaxed) < 5) {
                LOG_INFO("movement: engine speed state {:.1f} is not CB's {:.1f} - the engine set it, kept", seen, es.written);
            }
            /// @note The direction the same way: Actor_ApplyFrameMovement stores the frame's angles in
            ///       MiddleHighProcessData::rotation (+0xb0), which the actor's movement state hands back as its
            ///       current movement (0x1406a2c70 -> 0x140710870), and MovementHandlerAgentLargeDeltaIdle
            ///       (0x141210290 -> 0x1412192a0) weighs the current movement against the one asked for before it
            ///       tweens instead of moving. CB's backward direction against the forward-only input is the largest
            ///       delta there is.
            /// @invariant The engine never sees CB's direction as its own.
            if (mh.rotation.z == es.writtenDir) mh.rotation.z = es.engineDir;
        }

        /// @brief The player's Sneak, Sprint and Jump presses from the input event stream (every device, as mapped),
        ///        each taken once by the frame that reads it: the crouch slide's start (Sneak at a sprint) and its ends.
        /// @note  Only listens: the buttons reach the game as always. Registered lazily from the player's frame (the
        ///        input device manager exists long before the player moves).
        class SlideButtons final : public RE::BSTEventSink<RE::InputEvent*> {
        public:
            enum Button : int { kSneak, kSprint, kJump, kButtons };

            static SlideButtons& Get()
            {
                static SlideButtons s;
                return s;
            }

            void EnsureRegistered()
            {
                if (m_registered.load(std::memory_order_acquire)) return;
                auto* devices  = RE::BSInputDeviceManager::GetSingleton();
                bool  expected = false;
                if (devices && m_registered.compare_exchange_strong(expected, true)) devices->AddEventSink(this);
            }

            /// @return whether `b` was pressed since the last Take of it
            bool Take(Button b)
            {
                const std::uint32_t now = m_pressed[b].load(std::memory_order_relaxed);
                const bool          was = now != m_taken[b];
                m_taken[b]              = now;
                return was;
            }

            RE::BSEventNotifyControl ProcessEvent(RE::InputEvent* const* a_event, RE::BSTEventSource<RE::InputEvent*>*) override
            {
                auto* names = RE::UserEvents::GetSingleton();
                for (RE::InputEvent* e = a_event && names ? *a_event : nullptr; e; e = e->next) {
                    const RE::ButtonEvent* b = e->AsButtonEvent();
                    if (!b || !b->IsDown()) continue;
                    const auto& user = b->QUserEvent();
                    const int   i    = user == names->sneak ? kSneak : user == names->sprint ? kSprint : user == names->jump ? kJump : -1;
                    if (i >= 0) m_pressed[i].fetch_add(1, std::memory_order_relaxed);
                }
                return RE::BSEventNotifyControl::kContinue;
            }

        private:
            std::atomic<bool>                                m_registered{ false };
            std::array<std::atomic<std::uint32_t>, kButtons> m_pressed{};
            std::array<std::uint32_t, kButtons>              m_taken{};   ///< the player's frame's alone
        };

        /// @brief Seconds a Sneak press still counts as at a sprint after the gait left it: the game may end the sprint as
        ///        it toggles sneak, before the frame reads the press.
        constexpr double kSlideSprintGrace = 0.25;

        void OnFrame(Frame::Next next, RE::MovementControllerNPC* controller, float deltaTime, game::MovementFrame* out)
        {
            RE::Actor* player   = out ? PlayerOf(controller) : nullptr;
            if (player) ::CB::platform::profile::hitch::Frame(deltaTime);
            auto*      controls = player ? RE::PlayerControls::GetSingleton() : nullptr;
            auto*      process  = player ? player->GetActorRuntimeData().currentProcess : nullptr;
            auto*      mh       = process ? process->middleHigh : nullptr;
            Driven*    driven   = player ? &g_driven.Of(player->GetFormID()) : nullptr;

            /// @note The engine's own speed state is MiddleHighProcessData::currentMovementSpeed (+0x2a8): the frame
            ///       movement starts from it, PlayerControls (0x14079d630) reads it as the current speed and writes the
            ///       stick's target into it, and Actor_ApplyFrameMovement writes the frame's speed (ours, after this
            ///       hook) back into it for the graph's Speed. Left there, CB's speed would become the engine's next
            ///       starting point (a per-frame factor once compounded 435 -> 12868 game units/s in 1.4 s), so before the
            ///       engine computes, the state is put back to the engine's own last value, unless the engine wrote a new
            ///       one since (the stick moved).
            /// @invariant The engine never sees CB's speed as its own.
            if (driven && mh) PutEngineStateBack(driven->engineSpeed, *mh);

            RE::NiPoint2 raw(0.0f, 0.0f);
            if (controls) {
                raw = controls->data.moveInputVec;
                g_stick.x.store(raw.x, std::memory_order_relaxed);
                g_stick.y.store(raw.y, std::memory_order_relaxed);
                g_stick.at.store(Now(), std::memory_order_release);
            }
            float        cameraYaw   = 0.0f;
            const bool   hold        = controls && camera::ControlYaw(cameraYaw);
            bool         haveSpeaker = false;
            RE::NiPoint3 speakerAt;
            const Steer  steer = hold ? WhoSteers(controller, haveSpeaker, speakerAt) : Steer::Player;
            /// @note Taking the player out of the player's hands: the engine's speed state still holds the speed of the
            ///       last frame CB drove, and with the stick ignored nothing brings it down, so the player slid on at it
            ///       (seen in dialogue). It is zeroed once, at the hand-over: from then on vanilla, the AI or the scene sets it.
            /// @warning Only the player's frames may touch it: every actor's frame runs this hook, on job threads in
            ///          parallel, and an NPC's "player" verdict would re-arm the hand-over every frame.
            static Steer lastSteer = Steer::Player;
            if (player && steer != lastSteer) {
                if (lastSteer == Steer::Player && mh) mh->currentMovementSpeed = 0.0f;
                if (steer != Steer::Player) driven->engineSpeed = EngineSpeed{};
                if (DiagBudget())
                    LOG_INFO("movement: {} steers the player", steer == Steer::Player ? "the player" : steer == Steer::Dialogue ? "dialogue" : "vanilla");
                lastSteer = steer;
            }
            float      stickHeading = 0.0f;
            const bool driving      = hold && steer == Steer::Player;
            const bool haveStick    = driving && StickHeadingOf(raw, cameraYaw, stickHeading);
            if (driving) RewriteInput(controls, raw);
            next(controller, deltaTime, out);
            if (driving) controls->data.moveInputVec = raw;
            if (!player) return;
            Driven&      d  = *driven;
            EngineSpeed& es = d.engineSpeed;

            const float heading    = player->GetHeading(false);
            PublishStick(player, raw, hold ? cameraYaw : heading, heading);
            const float engineFull = out->speed;
            /// @note The speed profile's, not the movement type record's (CharSpeedProfile): the engine's own stays in engineFull.
            const float deflection = (std::min)(1.0f, std::hypot(raw.x, raw.y));
            /// @note The intent (turn, move, at which gait) from the stick's history, not this frame's length alone: a turn
            ///       gesture that crosses the move threshold for a moment stays a turn (hky::locomotion::StickIntent).
            d.ringClock += (std::max)(deltaTime, 0.0f);
            /// @note With the camera yaw that turned it: the intent reads the thumb's motion apart from the camera's turn.
            d.ring.Push(d.ringClock, haveStick ? deflection * std::sin(stickHeading) : 0.0f, haveStick ? deflection * std::cos(stickHeading) : 0.0f,
                        haveStick ? cameraYaw : 0.0f);
            const Gait                    toggle = GaitOf(player);
            const hky::locomotion::Intent intent = hky::locomotion::StickIntent(d.intent, d.ring, heading, std::hypot(d.state.vx, d.state.vy), toggle,
                                                                               IntentRulesOf(player), deltaTime);
            RecordGestures(player, d, intent);
            Gait  gait = toggle;
            float full = speed::Forward(player, gait, engineFull);
            if (toggle == Gait::Run && intent.gait == Gait::Walk) {
                gait = Gait::Walk;
                full = speed::WalkOfRun(player, full);
            }
            /// @note The movement rules (CharMoveRules), once this frame while the model holds the player: the gait cap before
            ///       the speed column is final, the slope's tuning before its factor; the component lays on the rest.
            const rules::ModifierState mods = hold ? rules::Step(*player, deltaTime) : rules::ModifierState{};
            gait                            = rules::CapGait(*player, mods, gait, full);
            if (careful::Held() && gait == Gait::Run) gait = Gait::Walk, full = speed::WalkOfRun(player, full);
            const float engineDir = out->angles[2];
            const char* graphFlag   = hold ? GraphDrivesSpeed(player) : "";
            const bool  graphDrives = graphFlag[0] != 0;
            /// @note Diagnostic: every hand-over to the graph and back, with the speeds either side.
            static const char* lastFlag = "";
            if (graphFlag != lastFlag) {
                if (DiagBudget())
                    LOG_INFO("movement: graph {} the speed ({}) - model {:.0f}, engine frame {:.0f}", *graphFlag ? "takes" : "returns",
                             *graphFlag ? graphFlag : lastFlag, std::hypot(d.state.vx, d.state.vy), out->speed);
                lastFlag = graphFlag;
            }
            move::State& s = d.state;
            const bool   vanilla = steer == Steer::Vanilla;
            if (!hold || !d.init || graphDrives || vanilla || deltaTime <= 0.0f) {
                /// @note Off, first frame, the graph moving the actor, or vanilla steering: the model restarts from the
                ///       engine's own frame.
                const float dir = heading + out->angles[2];
                s       = move::State{ out->speed * std::sin(dir), out->speed * std::cos(dir), heading, 0.0f };
                d.init  = hold && !vanilla;
                es      = EngineSpeed{};
                /// @note The graph owns the attack's translation (root motion) but not its yaw: the turn toward the aim is
                ///       CB's, capped by AttackTurnRate. Actor_ApplyFrameMovement adds turn[2]*dt to the heading before the move.
                if (graphDrives && hold && !vanilla && steer == Steer::Player && deltaTime > 0.0f &&
                    player->AsActorState()->GetAttackState() != RE::ATTACK_STATE_ENUM::kNone) {
                    const float cap  = AttackTurnRate(player) * deltaTime;
                    const float aim  = AttackAim(player, haveStick, stickHeading, heading);
                    const float step = std::clamp(WrapPi(aim - heading), -cap, cap);
                    out->turn[2]     = step / deltaTime;
                }
                if (!hold || graphDrives || vanilla) return;
            }

            if (steer == Steer::Dialogue) {
                /// @note In dialogue the player stands: the model's velocity is dropped, and the facing spring turns them
                ///       toward the speaker (when one resolves), with the model's halflife.
                s.vx = s.vy = 0.0f;
                s.yaw       = heading + WrapPi(s.yaw - heading);
                /// @note The speaker owns the facing: the desired facing goes, or the player turns back once it ends.
                s.desiredYaw = kNoDirection;
                if (haveSpeaker) {
                    const RE::NiPoint3 at   = player->GetPosition();
                    const float        dx   = speakerAt.x - at.x, dy = speakerAt.y - at.y;
                    if (dx * dx + dy * dy > 1.0f) {
                        const float goal = s.yaw + WrapPi(std::atan2(dx, dy) - s.yaw);
                        SpringDamperExact(s.yaw, s.yawRate, goal, tuning::Current().facingHalflife, deltaTime);
                    }
                }
                out->speed     = 0.0f;
                out->angles[2] = 0.0f;
                Face(out, heading, s.yaw, kNoDirection, deltaTime);
                return;
            }

            /// @note The graph's TargetSpeed (MiddleHighProcessData +0x2ac) is written only on the NPC path-following
            ///       branch, so for the player it carries the forward speed asked for.
            if (mh) {
                bool expected = false;
                if (g_loggedTargetSpeed.compare_exchange_strong(expected, true))
                    LOG_INFO("movement: player TargetSpeed was {:.1f} before CB's first write (speed {:.1f})", mh->unk2AC, full);
                mh->unk2AC = full;
            }

            /// @note Keep the spring on the heading the game actually has (a teleport, a sync scene, the engine's own turns).
            s.yaw = heading + WrapPi(s.yaw - heading);

            const RE::NiPoint3 pos = player->GetPosition();
            move::Input        in;
            /// @note Locked onto a fight (the camera's target lock), the body strafes toward the primary target, except
            ///       while sprinting.
            float      lockX = 0.0f, lockY = 0.0f;
            const bool lockedOn = gait != Gait::Sprint && camera::lock::Primary(lockX, lockY);
            in.mode      = Aiming(player) || lockedOn ? move::Mode::Strafe : move::Mode::Orient;
            in.gait      = gait;
            in.airborne  = Airborne(player);
            hky::locomotion::ApplyIntent(in, intent);
            /// @note The movement rules' cap (CapGait) over the intent's gait.
            in.gait = gait;
            /// @note The crouch slide: Sneak pressed at a sprint asks for one (the model decides, Profile::slideEnabled and
            ///       the speed); Jump or Sprint ends one. Silent Roll is the add-on's to keep out of the way (its graph
            ///       gates the roll's transitions on motion matching).
            {
                SlideButtons& buttons = SlideButtons::Get();
                buttons.EnsureRegistered();
                static double sprintAt = -1.0e9;
                if (gait == Gait::Sprint) sprintAt = Now();
                const bool sneak = buttons.Take(SlideButtons::kSneak);
                const bool jump  = buttons.Take(SlideButtons::kJump);
                const bool run   = buttons.Take(SlideButtons::kSprint);
                in.slide         = sneak && Now() - sprintAt <= kSlideSprintGrace;
                in.cancelSlide   = jump || run;
            }
            /// @note Facing the camera is strafing toward a target far along the camera's yaw.
            /// @note A melee attack faces its own aim instead (the stick, magnetized), held once the swing commits.
            /// @note Blocking with the block recenter on (camera::BlockFacing), the body faces the yaw the look stick turns
            ///       and the camera eases in behind it, rather than the body turning to the camera.
            if (in.mode == move::Mode::Strafe) {
                float face = lockedOn ? std::atan2(lockX - pos.x, lockY - pos.y) : cameraYaw;
                if (float block = 0.0f; !lockedOn && camera::BlockFacing(block)) face = block;
                if (MeleeAttacking(player)) {
                    face = heading;
                    if (AttackTurnRate(player) > 0.0f) face = AttackAim(player, haveStick, stickHeading, heading);
                }
                in.haveTarget = true;
                in.targetX    = pos.x + kFaceCameraReach * std::sin(face);
                in.targetY    = pos.y + kFaceCameraReach * std::cos(face);
            }

            /// @note The slope factor follows the ground under the player along the velocity, smoothed so its drops
            ///       ease as a crest passes; it scales the cap, so acceleration and braking ease toward it.
            float            slopeGoal = 1.0f;
            FloorVerdict     ground;
            const float      speed0 = std::hypot(s.vx, s.vy);
            if (LatestVerdict(ground)) {
                /// @note The ground's tilt for the slide: its normal's horizontal part points downhill.
                if (Supported(ground)) {
                    const float len = std::sqrt(ground.groundNx * ground.groundNx + ground.groundNy * ground.groundNy + ground.groundNz * ground.groundNz);
                    if (len > 1.0e-4f) in.downhillX = ground.groundNx / len, in.downhillY = ground.groundNy / len;
                }
                const float dir = speed0 > 1.0f ? std::atan2(s.vx, s.vy) : (haveStick ? stickHeading : heading);
                hky::locomotion::Tuning slope = SlopeTuning();
                hky::locomotion::ApplyModifiers(mods, slope);
                slopeGoal = SlopeSpeedScale(ground, std::sin(dir), std::cos(dir), slope);
            }
            Slope& sl = d.slope;
            if (!sl.init) sl = Slope{ true, slopeGoal, 0.0f };
            else SpringDamperExact(sl.scale, sl.rate, slopeGoal, kSlopeSpeedHalflife, deltaTime);

            move::Caps caps;
            caps.forward = full * sl.scale;
            DirectionRatios(player, in.gait, caps);
            speed::Ratios(player, in.gait, caps);
            LogSpeeds(player, in.gait, full);

            /// @note The components pushed on the player (swimming) reshape the profile, caps and input before the step.
            component::Frame cf{ component::Character::Player, tuning::Current(), caps, in };
            component::Apply(*player, cf);
            in   = cf.input;
            caps = cf.caps;
            const bool newMoves = moves::New();
            /// @note The stick as she holds it, before anything steers it (CharStick.h), and the press count's start (CharPresses.h): the dragon
            ///       and the new parkour read both, whatever parkour is on.
            stick::Note(in, in.haveStick ? deflection : 0.0f);
            presses::Register();
            /// @note On a beam the stick means a way along it (or a turn on the spot), whatever it points at between. The old parkour's: with the
            ///       new one (CharMoves.h) none of these is asked (old-parkour-goes.md, controller's lines).
            if (rail::On() && !newMoves) {
                rail::Steer(pos, gait == Gait::Sprint, s, in, caps, in.haveStick ? deflection : 0.0f);
                /// @note And pushed at a wall she stops at it, as at a beam's end.
                if (!rail::Riding()) wall::Steer(in, caps);
                hang::Steer(s, in);
                through::Steer(s, in);
            } else if (newMoves && !itemreach::Leads()) {
                /// @note On a beam the new parkour's (CharMoves.h, beams.md): the stick a way along it or a turn on the spot. While an item leads her a
                ///       beam gives no stick, as the rail gave none.
                moves::BeamSteer(pos, gait == Gait::Sprint, s, in, caps);
            }
            move::Step(s, in, caps, cf.profile, pos.x, pos.y, deltaTime);
            if (rail::On() && !newMoves) hang::Face(s, heading, deltaTime), through::Face(s, heading, deltaTime);
            if (float on = 0.0f; dragon::Heading(on)) s.yaw = on, s.yawRate = 0.0f;
            else if (newMoves && moves::Heading(on)) s.yaw = on, s.yawRate = 0.0f;
            /// @note The capsule turns the body: the movement model's facing (speed-gated: it turns with the ground covered),
            ///       which the animation follows and never drives. The graph scales it (CBMotionModifier turnRateScale: an
            ///       attack or a state may hold the facing still).
            /// @note Why not the clips' root turn: driving the facing from the animation fed the clip back into gameplay
            ///       (bows, spells and the camera read the facing), and with distance-matched pivots the facing, the clip's
            ///       time and the reversal waited on each other (a pivot stuck turning slowly, in slow motion).
            if (deltaTime > 0.0f) {
                const float wanted = WrapPi(s.yaw - heading);
                const float turn   = hky::locomotion::ComposeFacingTurn(wanted, std::nullopt, tuning::Controls(player->GetFormID()));
                s.yaw              = heading + turn;
                /// @note The model's own rate, held back only as far as the graph holds the turn back (an attack): taken from the game's heading,
                ///       which trails the model by a frame or two, it came out too fast and carried the facing past where it was going.
                if (std::fabs(wanted) > 1.0e-5f) s.yawRate *= std::clamp(turn / wanted, 0.0f, 1.0f);
                else if (std::fabs(turn) > 1.0e-5f) s.yawRate = turn / deltaTime;
            }

            const float speed = std::hypot(s.vx, s.vy);
            out->speed        = speed;
            out->angles[2]    = 0.0f;
            /// @note Diagnostic: the game's heading more than 10 deg off the model's facing (an overshoot, or the game turning her itself).
            if (static int strays = 0; std::fabs(WrapPi(s.yaw - heading)) > 0.17f && strays < 40) {
                ++strays;
                LOG_INFO("facing: the game has her at {:.1f} deg, the model at {:.1f} (rate {:.0f} deg/s, moving toward {:.1f} at {:.0f}/s, dt {:.4f})", heading * 57.29578f,
                         s.yaw * 57.29578f, s.yawRate * 57.29578f, speed > 0.5f ? std::atan2(s.vx, s.vy) * 57.29578f : 0.0f, speed, deltaTime);
            }
            Face(out, heading, s.yaw, speed > 0.5f ? std::atan2(s.vx, s.vy) : kNoDirection, deltaTime);
            es = EngineSpeed{ true, engineFull, speed, engineDir, out->angles[2] };

            /// @note The search is told the speed she is going to (SettledEngine), the model stepped with the cap where it is.
            move::Caps aheadCaps = caps;
            /// @note By the engine's own gait and speeds: the cap is proportional to the engine's speed whatever the intent and the rules made of
            ///       the gait. Under a unit (a stand's first frame) it is left as it is.
            if (const float settled = SettledEngine(d, toggle, engineFull); engineFull >= 1.0f) aheadCaps.forward = caps.forward * settled / engineFull;
            move::Publish(player->GetFormID(), move::Snapshot{ s, in, aheadCaps, cf.profile, pos.x, pos.y });
            /// @note Diagnostic: twice a second while moving or asked to move, the model's inputs and output (a stick held
            ///       at no speed is a stall).
            static auto lastDiag = std::chrono::steady_clock::now();
            if (const auto now = std::chrono::steady_clock::now(); (speed > 1.0f || haveStick) && now - lastDiag > std::chrono::milliseconds(500)) {
                lastDiag = now;
                static constexpr const char* kGaits[4] = { "none", "walk", "run", "sprint" };
                constexpr float kRad = 57.29578f;
                if (DiagBudget())
                    LOG_INFO("movement: {} {} - stick {} deg, velocity {:.0f} at {:.0f} deg, cap {:.0f} (forward {:.0f} = engine {:.0f} at {:.0f} deg "
                             "x slope {:.2f}; L/R/B {:.2f}/{:.2f}/{:.2f}){}",
                             in.mode == move::Mode::Strafe ? "strafe" : "orient", kGaits[static_cast<int>(in.gait) & 3],
                             haveStick ? std::format("{:.0f}", WrapPi(stickHeading - s.yaw) * kRad) : std::string("none"), speed,
                             WrapPi(std::atan2(s.vx, s.vy) - s.yaw) * kRad, CapNow(caps, in, s), caps.forward, full, engineDir * kRad, sl.scale,
                             caps.left, caps.right, caps.back, in.airborne ? ", airborne" : "");
                if (DiagBudget())
                    LOG_INFO("movement: thread {} - raw stick ({:.2f}, {:.2f}), camera yaw {:.1f}, stick heading {:.1f}, body {:.1f} -> facing "
                             "{:.1f} (turn {:.1f} deg/s), moving toward {:.1f}",
                             ::GetCurrentThreadId(), raw.x, raw.y, cameraYaw * kRad, haveStick ? stickHeading * kRad : -1.0f, heading * kRad,
                             s.yaw * kRad, out->turn[2] * kRad, std::atan2(s.vx, s.vy) * kRad);
            }
            PublishFrame(player->GetFormID(), FrameSpeed{ full, speed, sl.scale, in.gait }, intent);
            if (hud::On() && !Riding()) {
                hud::Movement h;
                h.strafe    = in.mode == move::Mode::Strafe;
                h.speed     = speed;
                h.full      = full;
                h.slope     = sl.scale;
                h.cap       = move::MaxSpeed(caps, in.mode, speed > 1.0f ? std::atan2(s.vx, s.vy) : s.yaw, s.yaw);
                h.yaw       = s.yaw;
                h.haveStick = haveStick;
                h.stickYaw  = stickHeading;
                h.haveDesired = !std::isnan(s.desiredYaw);
                h.desiredYaw  = s.desiredYaw;
                hud::Publish(h);
            }
        }

        [[maybe_unused]] const bool s_subscribed = Frame::Subscribe(&OnFrame, hooks::Priority::Late, "CharFacing", "char_movement_model");

        using hky::locomotion::kHorse;
        using hky::locomotion::Rung;

        /// @brief locomotion::TopRung for `horse` under the rider's controls.
        /// @note  "Running" is vanilla's own test (0x14079b230, the one Planner Horse Controls doubles its speed by): a
        ///        gamepad always runs, else PlayerControlsData::running (the run/walk toggle). So the walk toggle caps
        ///        keyboard riders and the deflection gamepad ones.
        Rung TopRung(RE::Actor* horse, const RE::PlayerControlsData& data, float deflection)
        {
            const bool sprinting = horse->AsActorState()->IsSprinting();
            auto*      devices   = RE::BSInputDeviceManager::GetSingleton();
            const bool running   = (devices && devices->IsGamepadEnabled()) || data.running;
            return hky::locomotion::TopRung(sprinting, running, deflection);
        }

        /// @brief locomotion::RungSpeed from the horse's current movement type's forward walk and run speeds (while
        ///        sprinting, the sprint type the graph's iState switches to); 0 without a high process.
        float RungSpeed(RE::Actor* horse, Rung rung)
        {
            auto* process = horse->GetActorRuntimeData().currentProcess;
            auto* high    = process ? process->high : nullptr;
            if (!high) return 0.0f;
            using Dir         = RE::Movement::SPEED_DIRECTIONS;
            const auto& sp    = high->currentMovementType.defaultData.speeds;
            const float walk  = sp[Dir::kForward][RE::Movement::MaxSpeeds::kWalk];
            const float run   = sp[Dir::kForward][RE::Movement::MaxSpeeds::kRun];
            return hky::locomotion::RungSpeed(rung, walk, run);
        }

        /// @brief The player's horse whose frame this is, while the player rides it (sit state riding).
        /// @note  The Ridden component's activation (spec H12), until the component system exists: only then is the
        ///        horse's input the player's stick.
        RE::NiPointer<RE::Actor> RiddenHorseOf(RE::MovementControllerNPC* controller)
        {
            auto* player = RE::PlayerCharacter::GetSingleton();
            if (!player || !player->IsOnMount() || player->AsActorState()->GetSitSleepState() != RE::SIT_SLEEP_STATE::kRidingMount) return {};
            RE::NiPointer<RE::Actor> mount;
            if (!player->GetMount(mount) || !mount) return {};
            const auto& mc = mount->GetActorRuntimeData().movementController;
            if (!mc || static_cast<void*>(mc.get()) != controller) return {};
            return mount;
        }

        /// @brief The ridden horse's frame driver: the player's movement model with the horse's numbers, steered by the
        ///        stick relative to CB's camera (spec H1, H2), its cap the gait ladder's rung (H6, H7).
        /// @note  It runs after the engine computed the horse's frame (Planner Horse Controls -> Angle and Translation
        ///        Controllers) and replaces its speed, direction and yaw rate; pitch stays the engine's.
        /// @note  Unlike the player's driver it does not put the engine's speed state back: the cap comes from the
        ///        movement type, never from the engine's frame, so CB's speed written into currentMovementSpeed cannot
        ///        compound.
        /// @note  Hands the horse to vanilla while CB's camera does not hold the yaw, movement controls are disabled, a
        ///        dialogue menu is open, or the graph moves it (mount and dismount are synced clips; rear-up and stagger
        ///        are animation-driven).
        void OnHorseFrame(Frame::Next next, RE::MovementControllerNPC* controller, float deltaTime, game::MovementFrame* out)
        {
            next(controller, deltaTime, out);
            if (!out) return;
            const RE::NiPointer<RE::Actor> horse = RiddenHorseOf(controller);
            if (!horse) return;
            /// @note Every ridden frame, vanilla-steered ones too: the ground layer manages the horse whenever it is ridden.
            PublishRiddenHorse(horse.get());

            Driven&      d         = g_driven.Of(horse->GetFormID());
            auto*        controls  = RE::PlayerControls::GetSingleton();
            float        cameraYaw = 0.0f;
            const bool   hold      = controls && camera::ControlYaw(cameraYaw);
            const char*  graphFlag = hold ? GraphDrivesSpeed(horse.get()) : "";
            auto*        menus     = RE::ControlMap::GetSingleton();
            auto*        topics    = RE::MenuTopicManager::GetSingleton();
            const bool   vanilla   = !hold || graphFlag[0] != 0 || (menus && !menus->IsMovementControlsEnabled()) || (topics && topics->menuOpen);
            const float  heading   = horse->GetHeading(false);
            move::State& s         = d.state;
            if (vanilla || !d.init || deltaTime <= 0.0f) {
                /// @note The model restarts from the engine's own frame whenever it takes the horse back.
                const float dir = heading + out->angles[2];
                s      = move::State{ out->speed * std::sin(dir), out->speed * std::cos(dir), heading, 0.0f };
                d.init = !vanilla;
                if (vanilla || deltaTime <= 0.0f) return;
            }
            s.yaw = heading + WrapPi(s.yaw - heading);

            const RE::NiPoint2 raw          = controls->data.moveInputVec;
            const float        deflection   = (std::min)(1.0f, std::sqrt(raw.x * raw.x + raw.y * raw.y));
            float              stickHeading = 0.0f;
            const bool         haveStick    = StickHeadingOf(raw, cameraYaw, stickHeading);
            const Rung         rung         = TopRung(horse.get(), controls->data, deflection);

            move::Input in;
            in.mode      = move::Mode::Orient;
            in.gait      = rung == Rung::Gallop ? Gait::Sprint : rung == Rung::Walk ? Gait::Walk : Gait::Run;
            in.airborne  = Airborne(horse.get());
            in.haveStick = haveStick;
            if (haveStick) in.stickX = std::sin(stickHeading), in.stickY = std::cos(stickHeading);
            move::Caps caps;
            caps.forward = RungSpeed(horse.get(), rung);

            const RE::NiPoint3 pos = horse->GetPosition();
            /// @note The components pushed on the horse (swimming) reshape its profile, caps and input before the step.
            component::Frame cf{ component::Character::Horse, kHorse.model, caps, in };
            component::Apply(*horse, cf);
            in   = cf.input;
            caps = cf.caps;
            move::Step(s, in, caps, cf.profile, pos.x, pos.y, deltaTime);

            const float speed = std::hypot(s.vx, s.vy);
            out->speed        = speed;
            out->angles[2]    = 0.0f;
            Face(out, heading, s.yaw, speed > 0.5f ? std::atan2(s.vx, s.vy) : kNoDirection, deltaTime);
            move::Publish(horse->GetFormID(), move::Snapshot{ s, in, caps, cf.profile, pos.x, pos.y });
            if (hud::On()) {
                hud::Movement h;
                h.speed     = speed;
                h.full      = caps.forward;
                h.cap       = move::MaxSpeed(caps, in.mode, speed > 1.0f ? std::atan2(s.vx, s.vy) : s.yaw, s.yaw);
                h.yaw       = s.yaw;
                h.haveStick = haveStick;
                h.stickYaw  = stickHeading;
                hud::Publish(h);
            }

            /// @note Diagnostic: twice a second while moving or asked to move.
            static std::atomic<double> lastDiag{ -1.0e9 };
            if (const double now = Now(); (speed > 1.0f || haveStick) && now - lastDiag.load(std::memory_order_relaxed) > 0.5) {
                lastDiag.store(now, std::memory_order_relaxed);
                static constexpr const char* kRungs[4] = { "walk", "trot", "canter", "gallop" };
                constexpr float kRad = 57.29578f;
                if (DiagBudget())
                    LOG_INFO("horse: {} (deflection {:.2f}) - stick {} deg, velocity {:.0f} at {:.0f} deg, cap {:.0f}{}", kRungs[static_cast<int>(rung) & 3],
                             deflection, haveStick ? std::format("{:.0f}", WrapPi(stickHeading - s.yaw) * kRad) : std::string("none"), speed,
                             WrapPi(std::atan2(s.vx, s.vy) - s.yaw) * kRad, caps.forward, in.airborne ? ", airborne" : "");
            }
        }

        [[maybe_unused]] const bool s_horseSubscribed = Frame::Subscribe(&OnHorseFrame, hooks::Priority::Late, "CharFacing horse", "horse_movement_model");

        /// @brief A human NPC on the proxy whose frame this is.
        /// @note  Who is one: the race's NPC keyword, the test that put it on the proxy, so a creature that got there another
        ///        way (a horse) stays out.
        RE::Actor* NpcOf(RE::MovementControllerNPC* controller)
        {
            RE::Actor* actor = controller ? controller->actor : nullptr;
            if (!actor || actor == RE::PlayerCharacter::GetSingleton() || !actor->Is(RE::FormType::ActorCharacter)) return nullptr;
            const auto& mc = actor->GetActorRuntimeData().movementController;
            if (!mc || static_cast<void*>(mc.get()) != controller) return nullptr;
            static RE::BGSKeyword* const npcKey = platform::game::DefaultObjectOf<RE::BGSKeyword>(platform::game::kKeywordNPC);
            const RE::TESRace* race = actor->GetRace();
            if (!npcKey || !race || !race->HasKeyword(npcKey)) return nullptr;
            const auto* character = reinterpret_cast<const ::bhkCharacterController*>(actor->GetCharController());
            return character && IsProxy(*character) ? actor : nullptr;
        }

        /// @brief Whether the engine keeps `npc` whatever it asks: nothing here reads an AI's walking.
        bool NpcOutOfHand(RE::Actor* npc)
        {
            const auto* state = npc->AsActorState();
            return npc->IsDead() || npc->IsInRagdollState() || npc->IsOnMount() || state->IsSwimming() || state->GetSitSleepState() != RE::SIT_SLEEP_STATE::kNormal ||
                   state->GetKnockState() != RE::KNOCK_STATE_ENUM::kNormal || state->GetFlyState() != RE::FLY_STATE::kNone;
        }

        /// @brief An NPC's frame driver: the player's movement model, with what the AI asks for in place of the stick.
        /// @note  It runs after the engine computed the NPC's frame: a package's goal has become a path and the path this
        ///        frame's speed and direction by then. Those are the input, and the frame's speed the cap, so the AI still
        ///        decides everything and the model only decides how the body gets there.
        /// @note  The facing stays the engine's (the turn it asked for): an NPC faces what its AI faces, a combat target
        ///        included. Only the velocity is the model's.
        void OnNpcFrame(Frame::Next next, RE::MovementControllerNPC* controller, float deltaTime, game::MovementFrame* out)
        {
            RE::Actor* npc     = out && move::On() ? NpcOf(controller) : nullptr;
            auto*      process = npc ? npc->GetActorRuntimeData().currentProcess : nullptr;
            auto*      mh      = process ? process->middleHigh : nullptr;
            Driven*    driven  = npc ? &g_driven.Of(npc->GetFormID()) : nullptr;
            if (driven && mh) PutEngineStateBack(driven->engineSpeed, *mh);
            next(controller, deltaTime, out);
            if (!npc) return;

            Driven&      d  = *driven;
            EngineSpeed& es = d.engineSpeed;
            if (NpcOutOfHand(npc)) {
                UnpublishNpc(*npc);
                d.init = false;
                es     = EngineSpeed{};
                return;
            }
            PublishNpc(*npc);

            /// @note On a way of its own (CharTravel.h) it goes where that goes, and its AI's walking is let be.
            travel::Drive drive;
            const bool    travels = travel::Steer(*npc, deltaTime, drive);
            const float heading   = npc->GetHeading(false);
            const float engineFull = out->speed;
            const float full       = travels ? drive.speed : speed::Forward(npc, GaitOf(npc), engineFull);
            const float engineDir  = travels ? WrapPi(drive.heading - heading) : out->angles[2];
            move::State& s = d.state;
            const bool graphDrives = GraphDrivesSpeed(npc)[0] != 0;
            if (!d.init || graphDrives || deltaTime <= 0.0f) {
                /// @note The model restarts from the engine's own frame whenever it takes the NPC back.
                const float dir = heading + engineDir;
                s      = move::State{ full * std::sin(dir), full * std::cos(dir), heading, 0.0f };
                d.init = !graphDrives;
                es     = EngineSpeed{};
                if (graphDrives || deltaTime <= 0.0f) return;
            }
            s.yaw = heading;

            const RE::NiPoint3 pos = npc->GetPosition();
            /// @note The AI's ask is the NPC's intent (hky::locomotion::AiIntent): a direction it moves in is always a
            ///       committed move, with no ring, because the AI doesn't jitter.
            const bool moves = full > kNpcStillSpeed;
            Gait       gait  = travels ? Gait::None : GaitOf(npc);
            /// @note An AI's walking need not raise the walk or run flag the way a stick does: its speed says which.
            if (gait == Gait::None && moves) gait = speed::GaitOfSpeed(npc, full);
            const hky::locomotion::Intent intent = hky::locomotion::AiIntent(moves, heading + engineDir, gait);
            move::Input                   in;
            in.mode     = move::Mode::Orient;
            in.airborne = Airborne(npc);
            hky::locomotion::ApplyIntent(in, intent);

            float slopeGoal = 1.0f;
            FloorVerdict ground;
            const float  speed0 = std::hypot(s.vx, s.vy);
            if (const auto* character = reinterpret_cast<const ::bhkCharacterController*>(npc->GetCharController()); character && PublishedVerdict(*character, ground)) {
                const float dir = speed0 > 1.0f ? std::atan2(s.vx, s.vy) : heading + engineDir;
                slopeGoal       = SlopeSpeedScale(ground, std::sin(dir), std::cos(dir));
            }
            Slope& sl = d.slope;
            if (!sl.init) sl = Slope{ true, slopeGoal, 0.0f };
            else SpringDamperExact(sl.scale, sl.rate, slopeGoal, kSlopeSpeedHalflife, deltaTime);

            move::Caps caps;
            caps.forward = full * sl.scale;
            /// @brief The fastest a traveller turns to where its way has it face (radians/s).
            constexpr float kTravelTurn = 14.0f;
            float turned = !travels       ? heading + out->turn[2] * deltaTime
                           : drive.facing ? heading + std::clamp(hky::locomotion::HeadingDelta(*drive.facing, heading), -kTravelTurn * deltaTime, kTravelTurn * deltaTime)
                                          : heading;
            const move::Profile profile = tuning::Current(npc->GetFormID());
            move::Step(s, in, caps, profile, pos.x, pos.y, deltaTime);
            /// @note Walk and talk (CharTalk.h): a moving talker turns to its listener while the clips can strafe or backpedal
            ///       to it, and the velocity keeps its way. Standing, the engine's own turn to a speaker is let be; on a way of
            ///       its own the way owns the facing.
            /// @brief The fastest a talker's body turns to its listener (radians/s): a walk's turn, not a snap.
            constexpr float kTalkTurn = 5.0f;
            if (!travels && in.haveStick) {
                if (const auto face = talk::Facing(*npc, s.vx, s.vy, deltaTime))
                    turned = heading + std::clamp(hky::locomotion::HeadingDelta(*face, heading), -kTalkTurn * deltaTime, kTalkTurn * deltaTime);
            }
            /// @note The facing is the engine's, so the desired facing is too: the AI turns an NPC itself, and its last
            ///       walking direction would hold ShouldTurnInPlace up while it faced anything else. Standing, with a turn
            ///       still to go (WantFacing), it is where that ends.
            s.desiredYaw = FacingWanted(npc->GetFormID(), turned, !in.haveStick);

            const float speed = std::hypot(s.vx, s.vy);
            out->speed        = speed;
            out->angles[2]    = 0.0f;
            Face(out, heading, turned, speed > 0.5f ? std::atan2(s.vx, s.vy) : kNoDirection, deltaTime);
            es = EngineSpeed{ true, engineFull, speed, engineDir, out->angles[2] };
            move::Publish(npc->GetFormID(), move::Snapshot{ s, in, caps, profile, pos.x, pos.y });
            PublishFrame(npc->GetFormID(), FrameSpeed{ full, speed, sl.scale, in.gait }, intent);
        }

        [[maybe_unused]] const bool s_npcSubscribed = Frame::Subscribe(&OnNpcFrame, hooks::Priority::Late, "CharFacing NPC");

    }  // namespace

    void controller::move::WantFacing(RE::FormID actor, float yaw)
    {
        std::scoped_lock lock(g_wanted.lock);
        g_wanted.byActor[actor] = { hky::locomotion::HeadingDelta(yaw, 0.0f), Now() };
    }

    bool CurrentSpeed(RE::FormID actor, FrameSpeed& out)
    {
        std::scoped_lock lock(g_published.lock);
        const auto       it = g_published.byActor.find(actor);
        if (it == g_published.byActor.end() || Now() - it->second.at > kStale) return false;
        out = it->second.speed;
        return true;
    }

    bool CurrentSpeed(FrameSpeed& out) { return CurrentSpeed(move::kPlayerId, out); }

    bool CurrentIntent(RE::FormID actor, hky::locomotion::Intent& out)
    {
        std::scoped_lock lock(g_published.lock);
        const auto       it = g_published.byActor.find(actor);
        if (it == g_published.byActor.end() || Now() - it->second.at > kStale) return false;
        out = it->second.intent;
        return true;
    }

    bool StickHeading(float& heading)
    {
        float cameraYaw = 0.0f;
        if (!camera::ControlYaw(cameraYaw)) return false;
        if (Now() - g_stick.at.load(std::memory_order_acquire) > kStale) return false;
        const RE::NiPoint2 stick(g_stick.x.load(std::memory_order_relaxed), g_stick.y.load(std::memory_order_relaxed));
        return StickHeadingOf(stick, cameraYaw, heading);
    }

}  // namespace CB::feature::controller
