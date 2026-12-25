#include "PCH.h"

#include "CharCareful.h"
#include "CharDragon.h"
#include "CharChargeJump.h"
#include "CharDebugHud.h"
#include "CharFall.h"
#include "CharGround.h"
#include "CharHang.h"
#include "CharMoves.h"
#include "CharIntent.h"
#include "CharItemReach.h"
#include "CharStride.h"
#include "CharThrough.h"
#include "CharJumpTakeoff.h"
#include "CharAffordance.h"
#include "CharLaunch.h"
#include "CharMovementModel.h"
#include "CharNodes.h"
#include "CharRail.h"
#include "CharStick.h"
#include "CharTravel.h"
#include "CharSpots.h"
#include "features/Sequence/SequenceModifier.h"
#include "features/Path/PathObject.h"
#include "features/Warp/WarpModifier.h"
#include <hky/locomotion/Warp.h>
#include <hky/locomotion/Path.h>
#include <platform/physics/GameGraph.h>
#include <platform/thread/Thread.h>

#include <Physics/Utilities/CharacterControl/StateMachine/hkpCharacterContextAccess.h>
#include <core/debug/Settings.h>
#include <platform/hooks/hookslib.h>
#include <platform/hooks/Override.h>

#include <Common/Base/hkBase.h>
#include <Physics/Dynamics/Entity/hkpRigidBody.h>
#include <BSHavok/bhkCharacterController.h>
#include <BSHavok/bhkCharacterState.h>
#include <BSHavok/bhkWorld.h>
#include <Physics/Utilities/CharacterControl/StateMachine/hkpCharacterStateManager.h>
#include <Physics/Utilities/CharacterControl/StateMachine/Util/hkpCharacterMovementUtil.h>

#include <hky/locomotion/Momentum.h>
#include <hky/locomotion/Grip.h>
#include <hky/locomotion/Places.h>
#include <hky/locomotion/Grounding.h>
#include <hky/locomotion/Route.h>
#include <hky/locomotion/Walk.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <format>
#include <string>
#include <mutex>
#include <unordered_map>

/// @file
/// @brief Steps 1, 3, 6 and 7 of the character controller spec. hkpCharacterStateManager::getState (overridden)
///        returns a wrapper for ids 0 to 2 (OnGround, Jumping, InAir); the wrapper's Simulate decides per controller.
///        A managed proxy controller runs CB's ground states (Grounded mapped to OnGround, Airborne mapped to InAir,
///        Jumping only a request token); every other controller forwards to the vanilla state.
/// @note Why getState and not registerState: one hkpCharacterStateManager is shared by every controller (created by
///       the bhkCharacterControllerCinfo constructor, 0x140e9c960), so a registered state would replace it for every
///       actor; the wrapper dispatches per controller instead.

namespace CB::feature {

    namespace {

        namespace ch = CB::feature::controller;
        platform::physics::QueryTag kFloorTag{ "char.state.floor" };
        namespace eng        = platform::hooks::engine;
        using GetState       = platform::hooks::Override<&::hkpCharacterStateManager::getState>;
        using SimulateFn     = void (*)(const void* state, ::bhkCharacterController* controller);

        constexpr int kSlots        = 9;   ///< hkReferencedObject 0-2, getType 3, enter/leave 4-5, update/change 6-7, Simulate 8
        constexpr int kSimulateSlot = 8;
        constexpr int kWrapped      = 3;   ///< OnGround 0, Jumping 1, InAir 2

        /// @brief Object sizes per vanilla (bhkCharacterState.h): OnGround and InAir 0x18, Jumping 0x10.
        constexpr std::array<std::size_t, kWrapped> kStateSize = { 0x18, 0x10, 0x18 };

        /// @brief A byte copy of one vanilla state object under a cloned vtable whose Simulate is CB's.
        /// @invariant Every slot but Simulate is vanilla's own code, run on a byte-identical copy (the shared state
        ///            objects hold configuration only, never per-character data).
        /// @note Reference counting: m_memSizeAndFlags 0 and a reference count of 0x4000 so no add/removeReference
        ///       pair can ever free it, whichever rule Havok applies (removeReference is out of line, unread).
        /// @note vtable[0] is vanilla's RTTI complete-object locator (MSVC reads it at vptr[-1] for dynamic_cast); the
        ///       object's vptr points at vtable[1].
        struct Wrapper {
            alignas(16) std::uint8_t     bytes[0x20]{};
            std::array<const void*, kSlots + 1> vtable{};
            const void*                  vanilla = nullptr;           ///< the vanilla state object it copies
            SimulateFn                   vanillaSimulate = nullptr;
            std::atomic<bool>            ready{ false };
        };

        std::array<Wrapper, kWrapped> g_wrappers;
        std::mutex                    g_buildLock;

        /// @brief Player calls per state id, logged at the first call and every power of two.
        std::array<std::atomic<std::uint64_t>, kWrapped> g_playerCalls{};
        std::atomic<int>                                 g_lastPlayerState{ -1 };

        using ch::SpringDamperExact;

        /// @brief Game units per Havok unit: bhkWorld::s_worldScaleInverse, which the plugin does not link.
        constexpr float kGameUnitsPerHavok = 69.99125f;
        /// @brief The pogo's spring, Box3D's dynamic mover numbers.
        constexpr hky::locomotion::Pogo kPogo{};
        /// @brief G2: how long after walking off a jump request is still honoured (seconds).
        constexpr float kCoyoteTime = 0.1f;
        /// @brief G3: a launch (a jump, a requested InAir, out of the water) rising faster than this off the ground
        ///        (Havok units/s, about 35 game units/s), measured against what following the ground gives (ch::SlopeRise of
        ///        the horizontal velocity), never lands (locomotion::GroundGate::maxRise).
        /// @note Why only a launch's rise: the proxy's solver pushing the hull up a stair or a lip holds vz at +1.4-2.1
        ///       over a flat tread, which as a landing gate kept the player Airborne for ~2 s over ground and as a leaving
        ///       gate walked them off stairs (2026-11-23 capture). Ground entry and exit are distance decisions
        ///       (locomotion::DecideGround).
        constexpr float kStickMaxRise = 0.5f;
        /// @brief A wind-up with this little left (seconds) is done: the step launches.
        constexpr float kWindupDone = 1.0e-4f;
        /// @brief Seconds for the grip to go from full to none or back (Box3D's dynamic mover slideDuration).
        constexpr float kGripFade = 0.2f;
        /// @brief G6: the step vanilla InAir's per-step gain was tuned at; the gain becomes a halflife at this rate so
        ///        air control no longer depends on the frame rate.
        /// @note Assumed 60 Hz (vanilla's usual physics step); unverified against bhkWorld's step time.
        constexpr float kAirReferenceStep = 1.0f / 60.0f;
        constexpr ::hkUint32 kHitFlags  = 1u << 7;   ///< landing: UpdatePhysics returns 2, the fall-damage path
        constexpr ::hkUint32 kChaseOrRagdoll = 0x1800;   ///< kChaseBip | kFollowRagdoll: left to vanilla

        /// @note No Sliding mode: ground too steep to stand on is Grounded with low support, where the slide velocity
        ///       gravity carries the character down and the player cannot climb (locomotion::GroundBodyStep).
        enum class Mode : std::uint8_t { Grounded, Airborne };
        enum class AirEntry : std::uint8_t { None, WalkedOff, Jumped, Launched, OutOfWater, Charged };

        const char* Name(Mode m) { return m == Mode::Grounded ? "Grounded" : "Airborne"; }
        const char* Name(AirEntry e)
        {
            switch (e) {
                case AirEntry::WalkedOff:  return "walked off";
                case AirEntry::Jumped:     return "jumped";
                case AirEntry::Launched:   return "launched";
                case AirEntry::OutOfWater: return "out of water";
                case AirEntry::Charged:    return "charged";
                default:                   return "-";
            }
        }

        /// @brief One managed controller's state between steps.
        /// @invariant `vx`/`vy` is her one Grounded velocity relative to the surface (Havok units), the legs' push and
        ///            gravity's pull both in it. Where the ground holds her it is BEFORE the proxy's collision: the jump launch
        ///            reads it (G5's wall-jump fix).
        struct Track {
            bool     init = false;
            Mode     mode = Mode::Grounded;
            AirEntry entry = AirEntry::None;
            int      lastState = -1;   ///< m_context.m_currentState as of the last CB step
            float    airTime = 0.0f;
            hky::locomotion::Momentum momentum;   ///< where her weight is going, by where she has been
            bool     springInit = false;
            float    vx = 0, vy = 0, ax = 0, ay = 0;
            float    grip = 1.0f;      ///< how much the ground holds her: the verdict's support, faded over kGripFade
            bool     sliding = false;  ///< the ground cannot hold her: gravity carries her down it
            float    toldX = 0, toldY = 0;       ///< the horizontal velocity the last Grounded step asked the body for, off the surface's
            hky::locomotion::Surface laidOn;     ///< and the ground it was laid along
            /// @brief A leap to somewhere (CharRail.h), in the air: steered so she is over the place when the arc comes down to
            ///        it, or held on its way when it goes to none. The stick has no say until it is over.
            bool     leaping = false, leapAimed = false;
            float    leapX = 0, leapY = 0;       ///< the place, Havok units
            float    leapLeft = 0.0f;            ///< seconds until the arc comes down to it
            bool     leapOver = false;           ///< up onto something thin: at the top, Jump still held goes on over it
            float    overX = 0, overY = 0;       ///< ... at this velocity, Havok units/s
            bool     leapHold = false;           ///< a leap her hands end (CharHang.h)
            /// @brief Her leap went to her graph as a sequence (8c-3 stage b): her landing tells the graph the step is done.
            bool     leapSent = false;
            bool     hanging  = false;           ///< she hangs from a hold: Airborne to the engine, with no gravity, carried by the hang
            float    overFor = 0.0f;             ///< seconds left in which going over, what is gone over is not landed on
            ch::Ground lastVerdict = ch::Ground::Airborne;
            float    launchHeight = 0.0f;    ///< game units, where the jump left the ground
            float    jumpHeight   = 0.0f;    ///< Havok units, this jump's height above the slope it left
            float    windup       = -1.0f;   ///< seconds left on a pending ground jump's wind-up, -1 for none
            /// @brief A leap to somewhere she is winding up for, the most it may still take, and what it has taken (seconds).
            std::optional<ch::rail::Leap> gather;
            float    gatherLeft = 0.0f, gatherTook = 0.0f;
            bool     gatherRuns = false;     ///< up a wall: she is still running to where she winds up for it
            /// @brief Up a wall: seconds until a foot is on it, -1 for none or past it; those from then to the hold; and how high her feet go (game
            ///        units, world).
            float    wallIn = -1.0f, wallRest = 0.0f, wallTo = 0.0f;
            float    wallX = 0.0f, wallY = 0.0f;   ///< where she hangs (Havok units): the foot goes on the wall further out, where it is a slope
            float    stepGather = -1.0f;     ///< seconds she has wound up for the step ahead that she takes by herself, -1 for none
            ch::FloorVerdict lastGround;     ///< the floor of the last Grounded step with ground under the feet
            bool     pogoHeld    = false;    ///< the pogo held the feet this step
            float    pogoRate    = 0.0f;     ///< the pogo spring's correction rate (Havok units/s, + up)
            float    pogoDz      = 0.0f;     ///< the floor it held the feet to, above where this step's correction leaves them
            /// @brief The correction rate this step's m_outVelocity carries, taken back out at the next step's start.
            float    pogoApplied = 0.0f;
            bool     riding      = false;    ///< the pogo is riding the feet down to a floor below the foot tolerance
            int      pogoRay     = -1;       ///< the floor ray the pogo stood on this step (ch::PogoFloor's numbering)
            /// @brief The fall-start policy (CharFall.h): while Airborne, m_fallStartHeight = fallApex - fallForgive.
            float    fallApex    = 0.0f;     ///< game units, the highest height since the last re-base
            float    fallForgive = 0.0f;     ///< game units below the apex the drop is counted from
            float    fallWritten = 0.0f;     ///< what CB last wrote to m_fallStartHeight; another value is adopted
            bool     fallOwned   = false;    ///< fallWritten is valid (false after a resync: adopt the field)
            hky::locomotion::GroundMemory ground;   ///< DecideGround's: a launch still rising, the time held up
            /// @brief The charge jump (CharChargeJump.h): Grounded and held still while `charging`.
            bool     charging     = false;
            float    chargeHold   = -1.0f;   ///< seconds Jump has stayed held since the landing, waiting for charge::Tunables::delay; -1 for none
            float    chargeTime   = 0.0f;    ///< seconds since the charge started
            float    chargeMeter  = 0.0f;    ///< 0-1, capped at lock 1 without Kest
            int      chargeWord   = 0;       ///< the word reached: 0 Wuld, 1 Nah, 2 Kest
            int      chargeMax    = 0;       ///< charge::WordMax() at the landing that started the charge, held to the landing after its launch
            bool     chargeLaunch = false;   ///< this flight is a charged launch's, until landing
            bool     chargeApex   = false;   ///< the charged launch has stopped rising
            float    toApex       = 0.0f;    ///< seconds to the apex, predicted at the charged launch
            /// @brief Solved launches (CharLaunch.h): a press held for its takeoff, and the launch coming (for the
            ///        predictor), while Grounded.
            hky::locomotion::RouteMemory route;
            float    launchIn     = -1.0f;   ///< seconds to a decided launch, -1 for none
            float    launchVz     = 0.0f;    ///< its vertical speed, Havok units/s
            std::uint64_t refusedBody = 0;        ///< the last ledge a launch refused, logged once
            const char*   refusedWhy  = nullptr;
            const char*   refusedVault = nullptr;   ///< and why no vault went by itself
        };

        /// @brief Vertical speed `vz` against what following the ground `g` gives at horizontal velocity (vx, vy).
        float RiseOffGround(const ch::FloorVerdict& g, float vx, float vy, float vz) { return vz - ch::SlopeRise(g, vx, vy); }

        /// @brief locomotion::FloorGap over CB's verdict: the feet's height above the highest floor-like hit (no wall, no
        ///        character), both ends of a long body; false when no ray met one.
        bool FloorGap(const ch::FloorVerdict& v, float& gap)
        {
            const ch::FloorTunables tun;
            bool                    found = false;
            float                   dz    = 0.0f;
            auto                    scan  = [&](const std::array<ch::FloorHit, 9>& hits) {
                for (const ch::FloorHit& h : hits) {
                    if (!h.hit || h.layer == ch::kCharControllerLayer || h.nz < tun.wallNormalZ) continue;
                    if (!found || h.dz > dz) dz = h.dz;
                    found = true;
                }
            };
            scan(v.hits);
            if (v.longBody) scan(v.hindHits);
            if (found) gap = -dz;
            return found;
        }

        /// @brief How long a jump from the ground waits at most before it launches, the character moving on the ground
        ///        meanwhile: for the player [Character] fJumpWindup seconds (default 0.4), cut short when the jump start
        ///        the pose search switched to reaches its takeoff (CharJumpTakeoff); for anyone else two 60 Hz steps.
        /// @note Why: the impulse waits for the animation's push-off, and the predictor sees the launch coming
        ///       (GroundNote::jumpIn). Jumps already off the ground (coyote, out of the water) never wait. 0 = instant.
        float JumpWindup(bool player)
        {
            static const float w = [] {
                const float v = std::clamp(ch::SettingFloat("fJumpWindup", 0.4f), 0.0f, 1.0f);
                LOG_INFO("ground states: the player's jump from the ground winds up for at most {:.3f} s, until the animation takes off", v);
                return v;
            }();
            return player ? w : 0.033f;
        }

        /// @note Keyed by controller address; references into an unordered_map survive rehashing, and only one
        ///       thread steps a given controller, so the lock guards lookup only.
        std::mutex                                  g_trackLock;
        std::unordered_map<const void*, Track>      g_tracks;

        std::atomic<std::uint32_t> g_logs{ 0 };
        constexpr std::uint32_t    kLogCap = 4000;
        bool LogBudget() { return g_logs.fetch_add(1, std::memory_order_relaxed) < kLogCap; }

        Track& TrackFor(const ::bhkCharacterController* ctrl)
        {
            std::scoped_lock lock(g_trackLock);
            return g_tracks[static_cast<const void*>(ctrl)];
        }

        /// @brief A float INI / game setting, `def` while absent (callers cache the value).
        using ch::IniFloat;
        float GmstFloat(const char* name, float def)
        {
            auto* gmst = RE::GameSettingCollection::GetSingleton();
            RE::Setting* s = gmst ? gmst->GetSetting(name) : nullptr;
            return s ? s->GetFloat() : def;
        }

        /// @brief The world's gravity (Havok units/s^2), zero without a world.
        void WorldGravity(::bhkCharacterController& c, float& gx, float& gy, float& gz)
        {
            gx = gy = gz = 0.0f;
            ::bhkWorld* world = c.GetHavokWorld();
            if (!world) return;
            const ::hkVector4& g = world->GetGravity();
            gx = g(0), gy = g(1), gz = g(2);
        }

        using ch::DesiredHorizontal;

        float HeightGame(::bhkCharacterController& c)
        {
            ::hkVector4 pos;
            c.GetPositionImpl(pos, true);
            return pos(2) * kGameUnitsPerHavok;
        }

        /// @brief fall::Rebase's requests, by controller, until that controller's next CB step takes them.
        std::mutex                             g_rebaseLock;
        std::unordered_map<const void*, float> g_rebaseRequests;
        std::atomic<bool>                      g_rebasePending{ false };

        /// @brief Takes `ctrl`'s pending fall::Rebase request, if any; `forgive` is its forgiveness.
        bool TakeRebaseRequest(const ::bhkCharacterController* ctrl, float& forgive)
        {
            if (!g_rebasePending.load(std::memory_order_acquire)) return false;
            std::scoped_lock lock(g_rebaseLock);
            auto it = g_rebaseRequests.find(static_cast<const void*>(ctrl));
            if (it == g_rebaseRequests.end()) return false;
            forgive = it->second;
            g_rebaseRequests.erase(it);
            if (g_rebaseRequests.empty()) g_rebasePending.store(false, std::memory_order_release);
            return true;
        }

        void WriteFallStart(::bhkCharacterController& c, Track& t)
        {
            t.fallWritten       = t.fallApex - t.fallForgive;
            t.fallOwned         = true;
            c.m_fallStartHeight = t.fallWritten;
        }

        /// @brief Re-bases the fall at `height` (game units) with `forgive` game units of forgiveness (CharFall.h).
        void RebaseFall(::bhkCharacterController& c, Track& t, float height, float forgive, const char* why)
        {
            t.fallApex    = height;
            t.fallForgive = std::clamp(forgive, 0.0f, ch::fall::kForgiveAll);
            WriteFallStart(c, t);
            if (t.fallForgive > 0.0f && LogBudget())
                LOG_INFO("fall start: re-based ({}) at {:.1f}, the drop counted from {:.1f} game units below", why, height, t.fallForgive);
        }

        /// @brief One Airborne step of the policy: adopts a fall start CB did not write, raises the apex to `height` (game
        ///        units) while rising, and writes the fall start. Returns whether the character is above its apex.
        /// @note  Vanilla InAir (0x140f01f40) raises m_fallStartHeight itself on the same strict test; with no
        ///        forgiveness this is that rule.
        bool RaiseFallApex(::bhkCharacterController& c, Track& t, float height)
        {
            if (!t.fallOwned || c.m_fallStartHeight != t.fallWritten) {
                if (t.fallOwned && LogBudget())
                    LOG_INFO("fall start: adopted {:.1f}, written outside CB (CB's was {:.1f})", c.m_fallStartHeight, t.fallWritten);
                t.fallApex    = c.m_fallStartHeight;
                t.fallForgive = 0.0f;
            }
            const bool rising = height > t.fallApex;
            if (rising) t.fallApex = height;
            WriteFallStart(c, t);
            return rising;
        }

        /// @brief Logs the player's landing drop and what vanilla's formula makes of it (no perk, no water), for checking
        ///        CB's fall start against vanilla drops.
        /// @note  The handler reads the drop after this step's integrate, so its value can differ by one step's motion.
        void LogLanding(::bhkCharacterController& c, const Track& t)
        {
            if (!ch::IsPlayer(&c) || !LogBudget()) return;
            static const float min  = GmstFloat("fJumpFallHeightMin", 600.0f);
            static const float mult = GmstFloat("fJumpFallHeightMult", 0.1f);
            static const float power = GmstFloat("fJumpFallHeightExponent", 1.45f);
            const float        drop = (std::max)(0.0f, c.m_fallStartHeight - HeightGame(c));
            const float        dmg  = drop > min ? std::pow((drop - min) * mult, power) : 0.0f;
            LOG_INFO("fall start: landed {:.1f} game units below the fall start {:.1f} (apex {:.1f}, forgiven {:.1f}) - vanilla damage {:.1f}",
                     drop, c.m_fallStartHeight, t.fallApex, t.fallForgive, dmg);
        }

        void Commit(::bhkCharacterController& c, ::hkpCharacterStateType state)
        {
            c.m_wantState = state;
            c.CommitWantedState();
        }

        /// @brief The player's Jump button, from the input event stream (every device, as the player mapped it).
        /// @note Registered lazily from the physics step: features have no load-time callback, and the input device
        ///       manager exists long before the player can step.
        class JumpInput final : public RE::BSTEventSink<RE::InputEvent*> {
        public:
            static JumpInput& Get()
            {
                static JumpInput s;
                return s;
            }

            void EnsureRegistered()
            {
                if (m_registered.load(std::memory_order_acquire)) return;
                auto* devices = RE::BSInputDeviceManager::GetSingleton();
                bool  expected = false;
                if (devices && m_registered.compare_exchange_strong(expected, true)) {
                    devices->AddEventSink(this);
                    LOG_INFO("ground states: listening for the Jump button");
                }
            }

            bool Held() const { return m_held.load(std::memory_order_relaxed); }

            /// @brief Seconds since Jump last went down; huge before the first press.
            float SincePress() const
            {
                const std::int64_t at = m_pressNs.load(std::memory_order_relaxed);
                if (at == 0) return 1.0e9f;
                return static_cast<float>(Now() - at) * 1.0e-9f;
            }

            RE::BSEventNotifyControl ProcessEvent(RE::InputEvent* const* a_event, RE::BSTEventSource<RE::InputEvent*>*) override
            {
                auto* names = RE::UserEvents::GetSingleton();
                for (RE::InputEvent* e = a_event && names ? *a_event : nullptr; e; e = e->next) {
                    const RE::ButtonEvent* b = e->AsButtonEvent();
                    if (!b || b->QUserEvent() != names->jump) continue;
                    if (b->IsDown()) {
                        m_pressNs.store(Now(), std::memory_order_relaxed);
                        m_held.store(true, std::memory_order_relaxed);
                    } else if (b->IsUp()) {
                        m_held.store(false, std::memory_order_relaxed);
                    }
                }
                return RE::BSEventNotifyControl::kContinue;
            }

        private:
            static std::int64_t Now()
            {
                return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
            }

            std::atomic<bool>         m_registered{ false };
            std::atomic<bool>         m_held{ false };
            std::atomic<std::int64_t> m_pressNs{ 0 };
        };

        using ch::SettingFloat;


        /// @brief G7 + G6: one Airborne step. Gravity 1x while rising (above the fall apex, which RaiseFallApex raises),
        ///        fInAirFallingCharGravityMult:HAVOK while falling; air control as the ground spring at the stiffness
        ///        vanilla InAir's gain implies.
        void AirStep(::bhkCharacterController& c, Track& t, float dt, bool steer)
        {
            /// @note Thrown off a dragon (CharDragon.h, Throw): no steering for a moment, or her air control eats the fling.
            if (steer && ch::IsPlayer(&c) && ch::dragon::Thrown()) steer = false;
            const ::hkVector4 v = c.m_outVelocity;
            float ox = v(0), oy = v(1), oz = v(2);
            if (t.leaping && t.leapOver && oz <= 0.0f) {
                /// @brief Long enough to be past a fence's top and the body with it.
                constexpr float kPast = 0.3f;
                t.leapOver = false;
                const bool held = JumpInput::Get().Held();
                if (held) t.leapAimed = false, t.leapLeft = kPast, t.overFor = kPast, ox = t.overX, oy = t.overY;
                if (LogBudget()) LOG_INFO("parkour: at the top, Jump {} - {}", held ? "held" : "let go", held ? "over" : "onto it");
            }
            t.overFor = (std::max)(0.0f, t.overFor - dt);
            if (t.leaping && t.wallIn >= 0.0f && (t.wallIn -= dt) <= 0.0f) {
                /// @note Her run is spent here: as fast up it as takes her just over where she hangs, from as high as she is.
                const hky::locomotion::LaunchTunables l    = ch::rail::Launch();
                const ch::Hull                        hull = ch::GetHull(c);
                const float                           rise = hull.valid ? t.wallTo + l.clearance - hull.feetZ * kGameUnitsPerHavok : 0.0f;
                oz       = (std::max)(oz, std::sqrt((std::max)(0.0f, 2.0f * l.riseGravity * rise)) / kGameUnitsPerHavok);
                t.wallIn = -1.0f, t.leapLeft = t.wallRest, t.leapX = t.wallX, t.leapY = t.wallY;
                if (LogBudget()) LOG_INFO("parkour: a foot on the wall, {:.0f} still to go, up at {:.0f}/s", rise, oz * kGameUnitsPerHavok);
            }
            if (t.leaping) {
                /// @brief The fastest the flight is steered (Havok units/s, about 560 game units/s, and as much more as a leap may leave with),
                ///        and how long past its time it still holds before the stick has her again (seconds): it missed.
                const float     kMost = 8.0f * std::sqrt(ch::rail::LeapReach());
                constexpr float kLate = 0.35f;
                if (t.leapAimed) {
                    const ch::Hull hull = ch::GetHull(c);
                    const float    in   = (std::max)(t.leapLeft, dt), dx = (t.leapX - hull.cx) / in, dy = (t.leapY - hull.cy) / in;
                    const float    s    = (std::min)(1.0f, kMost / (std::max)(std::hypot(dx, dy), 1.0e-3f));
                    if (hull.valid) ox = dx * s, oy = dy * s;
                }
                t.leapLeft -= dt;
                if (t.leapLeft < -kLate) t.leaping = false;
            } else if (steer && c.m_acrobatics > 0.0f) {
                static const float base = GmstFloat("fJumpMoveBase", 0.0f);
                static const float mult = GmstFloat("fJumpMoveMult", 0.0f);
                float gain = (c.m_flags & kChaseOrRagdoll) ? 1.0f : c.m_acrobatics * mult + base;
                if (gain > 0.0f) {
                    if (gain > 0.999f) gain = 0.999f;
                    const float rate     = -std::log(1.0f - gain) / kAirReferenceStep;
                    const float halflife = 0.6931472f / rate;
                    float dx, dy;
                    DesiredHorizontal(c, dx, dy);
                    SpringDamperExact(ox, t.ax, dx, halflife, dt);
                    SpringDamperExact(oy, t.ay, dy, halflife, dt);
                }
            }
            float      gravityMult = 1.0f;
            const float height     = HeightGame(c);
            if (!RaiseFallApex(c, t, height)) {
                static const float falling = IniFloat("fInAirFallingCharGravityMult:HAVOK", 1.35f);
                gravityMult = falling;
            }
            /// @note Thrown off a dragon: no fall counts, however high it was; the landing's own small cost is the climb's (hurt a little, never a death).
            if (float most = 0.0f; ch::IsPlayer(&c) && ch::dragon::ThrownFall(most) && t.fallApex - height > most)
                RebaseFall(c, t, height + most, 0.0f, "thrown off a dragon");
            float gx, gy, gz;
            WorldGravity(c, gx, gy, gz);
            const float k = gravityMult * c.m_gravity * dt;
            c.m_outVelocity.set(ox + gx * k, oy + gy * k, oz + gz * k, 0.0f);
            if (t.chargeLaunch && !t.chargeApex && oz + gz * k <= 0.0f) {
                t.chargeApex = true;
                ch::charge::Post(ch::charge::Signal::Apex, t.chargeWord);
                if (LogBudget()) LOG_INFO("charge jump: apex {:.1f} game units above the launch, {:.3f} s up", height - t.launchHeight, t.airTime);
            }
            c.AccumulateFallTime();
            t.airTime += dt;
        }

        /// @brief P2 + step 7: one Grounded step. Her one velocity is pushed by her legs toward the desired velocity and by
        ///        gravity down the slope, as much of each as the ground's grip leaves (locomotion::GroundBodyStep), then laid
        ///        along the ground plane at the same speed (as vanilla's surface frame does), plus one step of gravity
        ///        pressing into the floor (vanilla OnGround's pressure, never its 4x).
        /// @param still the character is held in place (a charge): the legs push for no horizontal velocity.
        void GroundStep(::bhkCharacterController& c, Track& t, const ch::FloorVerdict& fv, float dt, bool still = false)
        {
            const ::hkVector4 v    = c.m_outVelocity;
            const ::hkVector4 surf = c.m_surfaceInfo.m_surfaceVelocity;
            if (!t.springInit) {
                t.vx = v(0) - surf(0), t.vy = v(1) - surf(1), t.ax = t.ay = 0.0f;
                t.springInit = true;
            } else {
                ::hkVector4 body;
                c.GetLinearVelocityImpl(body);
                hky::locomotion::TakeBody(t.laidOn, t.grip, t.toldX, t.toldY, body(0) - surf(0), body(1) - surf(1), t.vx, t.vy);
            }
            float dx, dy;
            DesiredHorizontal(c, dx, dy);
            if (still) dx = dy = 0.0f;
            /// @note An NPC walking its path follows the path, not its next point (traversal-hfw.md P1.7, the drunken walk): at the speed its
            ///       follower asks, slowed before bends, toward a point ahead on it. Only where that is the way the follower aims too, near
            ///       enough: backing off, or anything else not along its path, stays the engine's.
            if (const float want = std::hypot(dx, dy) * kGameUnitsPerHavok; want > 1.0f && ch::IsManagedNpc(&c))
                if (const auto actor = ch::ManagedActor(c)) {
                    const RE::NiPoint3 at = actor->GetPosition();
                    if (const auto p = ch::travel::Pursue(actor->GetFormID(), { at.x, at.y, at.z }, std::hypot(t.vx, t.vy) * kGameUnitsPerHavok, want);
                        p && p->x * dx + p->y * dy > 0.0f)
                        dx = p->x / kGameUnitsPerHavok, dy = p->y / kGameUnitsPerHavok;
                }
            /// @note Box3D's slideDuration: the grip follows the verdict's support at most 1/kGripFade per second, so a
            ///       steep ray or two on rough ground cannot flip the character between walking and sliding. With no floor at
            ///       the feet (riding down to one) there is no support to follow.
            const float gripStep = dt / kGripFade;
            if (fv.ground == ch::Ground::Grounded) t.grip = std::clamp(fv.support, t.grip - gripStep, t.grip + gripStep);
            t.laidOn         = ch::SurfaceOf(fv);
            t.laidOn.support = t.grip;
            const bool onRail = ch::rail::Riding() && ch::IsPlayer(&c);
            float gx, gy, gz;
            WorldGravity(c, gx, gy, gz);
            const bool slid = t.sliding;
            t.sliding = hky::locomotion::GroundBodyStep(t.laidOn, gx * c.m_gravity, gy * c.m_gravity, gz * c.m_gravity, dx, dy, t.vx, t.vy, t.ax, t.ay, dt);
            if (t.sliding != slid && ch::IsPlayer(&c) && LogBudget())
                LOG_INFO("slide: {} on {:.0f} deg ground (grip {:.2f}, support {:.2f}, {} of {} rays walkable) at {:.0f}/s, stick {:.0f}/s", t.sliding ? "starts" : "ends",
                         std::acos(std::clamp(fv.groundNz, -1.0f, 1.0f)) * 57.29578f, t.grip, fv.support, fv.walkableHits, fv.supportHits,
                         std::hypot(t.vx, t.vy) * kGameUnitsPerHavok, std::hypot(dx, dy) * kGameUnitsPerHavok);

            float hx, hy, hz;
            hky::locomotion::LayAlong(t.laidOn, t.vx, t.vy, hx, hy, hz);
            /// @note The grip law (Grip.h) on the ground: where it cannot hold her she slides, and her legs have no grip to carry her up it. Laid up
            ///       a slope at the same speed, a run into a steep face became a climb for nothing (the mountain ridden up, 2026-12-18): there her
            ///       run is left level, and the world takes what goes into the face.
            if (t.sliding && hz > 0.0f) hx = t.vx, hy = t.vy, hz = 0.0f;
            if (onRail) {
                const auto actor = ch::ManagedActor(c);
                ch::rail::Move(ch::GetHull(c), t.laidOn, dt, actor && actor->AsActorState()->IsSprinting(), t.vx, t.vy, hx, hy, hz);
            } else if (ch::IsPlayer(&c) && ch::moves::New()) {
                /// @note On a beam, the new parkour's: her velocity along it, held to what still stops at its end (beams.md). Off one it touches nothing.
                const auto actor = ch::ManagedActor(c);
                ch::moves::BeamMove(ch::GetHull(c), t.laidOn, dt, actor && actor->AsActorState()->IsSprinting(), t.vx, t.vy, hx, hy, hz);
            }
            t.toldX = hx, t.toldY = hy;
            /// @note Under the pogo the spring holds the height instead of gravity's press into the floor (the floating
            ///       shape touches no floor to stop it); its rate moves the feet this step and is taken out of the
            ///       velocity at the next (pogoApplied).
            float vertical = gz * dt;
            t.pogoHeld     = false;
            if (ch::PogoOn()) {
                float floor = 0.0f;
                vertical    = 0.0f;
                if (ch::PogoFloor(c, fv, floor, &t.pogoRay)) {
                    vertical      = hky::locomotion::PogoStep(t.pogoRate, -floor, kPogo, true, dt);
                    t.pogoHeld    = true;
                    t.pogoDz      = floor - vertical * dt;
                    t.pogoApplied = vertical;
                } else t.pogoRate = 0.0f;
            }
            c.m_outVelocity.set(hx + surf(0), hy + surf(1), hz + surf(2) + vertical, 0.0f);
            c.ApplyInitialVelocity();
        }

        /// @brief Under the pogo, a fall that would carry the feet below the floor its rays found this step lands on it
        ///        instead: the floating shape would not stop them until they were the lift below it.
        void ClampLanding(::bhkCharacterController& c, const ch::FloorVerdict& fv, float dt)
        {
            float floor = 0.0f;
            if (!ch::PogoOn() || !(dt > 0.0f) || !ch::PogoFloor(c, fv, floor) || floor > 0.0f) return;
            const float vz = c.m_outVelocity(2);
            if (vz * dt < floor) c.m_outVelocity(2) = floor / dt;
        }

        void LogTransition(const Track& t, Mode to, const char* why, const ch::FloorVerdict& fv, float vz)
        {
            if (!LogBudget()) return;
            float      gap   = 0.0f;
            const bool floor = FloorGap(fv, gap);
            LOG_INFO("ground states: {} -> {} ({}) - verdict {} support {}/{} stickable {} stickDz {:.3f} gap {} vz {:.2f} airTime {:.3f}", Name(t.mode),
                     Name(to), why, ch::Name(fv.ground), fv.supportHits, fv.walkableHits, fv.stickable, fv.stickDz,
                     floor ? std::format("{:.3f}", gap) : std::string("none"), vz, t.airTime);
        }

        /// @brief G3/G4: the ground mode by the floor's distance below the feet (locomotion::DecideGround): lands within
        ///        the foot tolerance, or held up within the step height; leaves with no floor within the step height.
        hky::locomotion::GroundDecision DecideGround(const ::bhkCharacterController& c, Track& t, const ch::FloorVerdict& fv, float vz, float dt)
        {
            hky::locomotion::GroundGate gate;
            gate.enterGap = ch::FloorTunables{}.footTolerance;
            gate.leaveGap = (std::max)(c.m_stepHeight, gate.enterGap);
            gate.maxRise  = kStickMaxRise;
            hky::locomotion::GroundInput in;
            in.grounded = t.mode != Mode::Airborne;
            in.floor    = FloorGap(fv, in.gap);
            in.rise     = RiseOffGround(fv, c.m_outVelocity(0), c.m_outVelocity(1), vz);
            in.dt       = dt;
            return hky::locomotion::DecideGround(in, t.ground, gate);
        }

        /// @brief Ends a charge that did not launch (CharChargeJump.h).
        void CancelCharge(Track& t, const char* why)
        {
            if (!t.charging) return;
            t.charging    = false;
            t.chargeMeter = 0.0f;
            t.chargeWord  = 0;
            ch::charge::Post(ch::charge::Signal::Cancel);
            if (LogBudget()) LOG_INFO("charge jump: cancelled ({}) after {:.3f} s", why, t.chargeTime);
        }

        /// @brief Lets go of a leap being wound up for, and of the wind-up for a step.
        void DropGather(::bhkCharacterController& c, Track& t)
        {
            if (!t.gather && t.stepGather < 0.0f) return;
            t.gather.reset(), t.stepGather = -1.0f;
            if (!ch::IsPlayer(&c)) return;
            ch::takeoff::End();
            ch::rail::Gathering(false);
        }

        void EnterAirborne(::bhkCharacterController& c, Track& t, AirEntry entry, const ch::FloorVerdict& fv, float vz)
        {
            DropGather(c, t);
            if (entry != AirEntry::Charged) CancelCharge(t, Name(entry));
            if (ch::IsPlayer(&c)) ch::rail::Leave(Name(entry)), ch::hang::Leave(Name(entry));
            t.leaping = t.leapHold = t.hanging = false;
            t.chargeHold = -1.0f;
            LogTransition(t, Mode::Airborne, Name(entry), fv, vz);
            t.mode       = Mode::Airborne;
            t.entry      = entry;
            t.airTime    = 0.0f;
            t.ax = t.ay  = 0.0f;
            t.sliding    = false;
            t.springInit = false;
            t.pogoRate   = 0.0f;
            t.pogoHeld   = false;
            t.riding     = false;
            t.ground     = {};
            t.ground.rising = entry != AirEntry::WalkedOff;
            /// @note Off an edge she left the ground from here: Grab measures the holds she may catch from it, as from a jump's launch.
            if (entry == AirEntry::WalkedOff) t.launchHeight = HeightGame(c);
            /// @note A launch (jumped, out of water) re-bases itself, with its own forgiveness.
            if (entry != AirEntry::Jumped && entry != AirEntry::OutOfWater && entry != AirEntry::Charged) RebaseFall(c, t, HeightGame(c), 0.0f, Name(entry));
            Commit(c, ::HK_CHARACTER_IN_AIR);
        }

        void EnterGrounded(::bhkCharacterController& c, Track& t, Mode to, const char* why, const ch::FloorVerdict& fv, float vz)
        {
            if (ch::IsPlayer(&c)) ch::dragon::Landed();
            LogTransition(t, to, why, fv, vz);
            if (t.mode == Mode::Airborne) {
                LogLanding(c, t);
                c.m_flags |= kHitFlags;
                c.m_flags &= ~ch::kJumping;
                c.m_fallTime = 0.0f;
                t.springInit = false;
                /// @note Landing is a meeting (Grip.h): what went into the ground is lost, and its grip lets her legs carry her on along it toward what she
                ///       wants. Into an upward slope her speed goes on up it, onto a downward one the fall's share down it; on flat ground she is as she
                ///       was. The ground's own step takes her from there, from this.
                if (fv.groundNz > 0.1f) {
                    const ::hkVector4 v = c.m_outVelocity, surf = c.m_surfaceInfo.m_surfaceVelocity;
                    float             wx = 0.0f, wy = 0.0f;
                    DesiredHorizontal(c, wx, wy);
                    const hky::physics::Vec3 on = hky::locomotion::GripLand({ fv.groundNx, fv.groundNy, fv.groundNz }, { v(0) - surf(0), v(1) - surf(1), v(2) - surf(2) }, wx, wy);
                    const float              h = std::hypot(on.x, on.y), speed = std::sqrt(on.x * on.x + on.y * on.y + on.z * on.z);
                    if (h > 1.0e-3f) {
                        t.vx = on.x / h * speed, t.vy = on.y / h * speed, t.ax = t.ay = 0.0f, t.springInit = true;
                        t.toldX = v(0) - surf(0), t.toldY = v(1) - surf(1);
                        if (ch::IsPlayer(&c) && fv.groundNz < 0.97f && LogBudget())
                            LOG_INFO("grip: lands on {:.0f} deg ground at {:.0f}/s, {:.0f}/s into it; goes on at {:.0f}/s along it", std::acos(std::clamp(fv.groundNz, -1.0f, 1.0f)) * 57.29578f,
                                     std::sqrt(v(0) * v(0) + v(1) * v(1) + v(2) * v(2)) * kGameUnitsPerHavok,
                                     -(v(0) * fv.groundNx + v(1) * fv.groundNy + v(2) * fv.groundNz) * kGameUnitsPerHavok, speed * kGameUnitsPerHavok);
                    }
                }
                /// @note Her leap's step ends where she lands: the graph's sequence modifier hears it and tells its sender. On the game's thread,
                ///       as every event CB sends her graph from outside it.
                if (t.leapSent && ch::IsPlayer(&c))
                    CB::platform::thread::OnGameThread([] {
                        if (auto* player = RE::PlayerCharacter::GetSingleton()) CB::platform::physics::GameGraph(player).SendEvent("TR_StepDone");
                    });
                t.leapSent   = false;
                t.leaping    = t.leapHold = t.hanging = false;
                if (ch::IsPlayer(&c)) ch::hang::Leave(why);
                t.overFor    = 0.0f;
                t.pogoRate   = 0.0f;
                t.chargeLaunch = false;
                t.chargeApex   = false;
                t.chargeWord   = 0;
                t.toApex       = 0.0f;
            }
            t.mode    = to;
            t.entry   = AirEntry::None;
            t.airTime = 0.0f;
            if (t.windup >= 0.0f && ch::IsPlayer(&c)) ch::takeoff::End();
            t.windup  = -1.0f;
            Commit(c, ::HK_CHARACTER_ON_GROUND);
        }

        /// @brief The jump's vertical launch speed (Havok units/s): vanilla's full height (m_jumpHeight) under gravity.
        float LaunchSpeed(::bhkCharacterController& c)
        {
            float gx, gy, gz;
            WorldGravity(c, gx, gy, gz);
            const float g = std::sqrt(gx * gx + gy * gy + gz * gz) * c.m_gravity;
            return std::sqrt(std::fabs(c.m_jumpHeight) * 2.0f * g);
        }

        /// @brief G5: the jump's entry action, then the launch step's gravity (as vanilla Jumping simulates InAir at
        ///        once).
        /// @note The horizontal launch is the Grounded spring's commanded velocity (before the proxy slid it along a
        ///       wall); from the air (coyote, out of water) the body's own.
        /// @note From the ground the launch is ch::JumpLaunch: the ground velocity's slope part kept, the push straight up
        ///       uphill and along the normal downhill. From the air it is straight up.
        /// @param forgive the launch's fall forgiveness (game units, CharFall.h): the drop is counted from this far below
        ///                the apex. 0 is vanilla's.
        /// @param speedOverride the push off the ground (Havok units/s) in place of the jump's own; negative = the jump's
        void Launch(::bhkCharacterController& c, Track& t, AirEntry entry, const ch::FloorVerdict& fv, float dt, float forgive = 0.0f,
                    float speedOverride = -1.0f)
        {
            const ::hkVector4 v    = c.m_outVelocity;
            const ::hkVector4 surf = c.m_surfaceInfo.m_surfaceVelocity;
            float hx = v(0) - surf(0), hy = v(1) - surf(1);
            if (t.mode != Mode::Airborne && t.springInit) hx = t.vx, hy = t.vy;
            const float            speed  = speedOverride >= 0.0f ? speedOverride : LaunchSpeed(c);
            /// @note A charged launch goes straight up whatever the slope (BotW's updraft, not Sonic's).
            const ch::FloorVerdict ground = t.mode != Mode::Airborne && entry != AirEntry::Charged ? fv : ch::FloorVerdict{};
            float ox, oy, oz;
            ch::JumpLaunch(ground, hx, hy, speed, ox, oy, oz);
            /// @note The press-to-launch time measures the whole lead-in: the game's own (input to jump request) plus
            ///       CB's wind-up.
            const float sincePress = ch::IsPlayer(&c) ? JumpInput::Get().SincePress() : 1.0e9f;
            if (LogBudget())
                LOG_INFO("ground states: jump ({}) - ground velocity ({:.2f}, {:.2f}, slope {:.2f}) + push {:.2f} tilted {:.0f} deg forward -> "
                         "launch ({:.2f}, {:.2f}, {:.2f}), {}",
                         Name(entry), hx, hy, ch::SlopeRise(ground, hx, hy), speed,
                         std::atan2(std::sqrt((ox - hx) * (ox - hx) + (oy - hy) * (oy - hy)), oz - ch::SlopeRise(ground, hx, hy)) * 57.29578f, ox,
                         oy, oz, sincePress < 10.0f ? std::format("{:.3f} s after the press", sincePress) : std::string("no press seen"));
            if (ch::IsPlayer(&c)) ch::takeoff::End();
            t.windup = -1.0f;
            c.m_outVelocity.set(ox + surf(0), oy + surf(1), oz + surf(2), 0.0f);
            c.m_flags |= ch::kJumping;
            c.m_flags &= ~ch::kSupport;
            t.launchHeight = HeightGame(c);
            EnterAirborne(c, t, entry, fv, oz);
            RebaseFall(c, t, t.launchHeight, forgive, Name(entry));
            t.jumpHeight   = std::fabs(c.m_jumpHeight);
            AirStep(c, t, dt, false);
        }

        /// @brief The word a landing's charge can reach: the player, the charge jump on, Jump held, then charge::WordMax().
        ///        0 = no charge.
        int ChargeOnLanding(const ::bhkCharacterController& c)
        {
            return ch::IsPlayer(&c) && ch::charge::On() && JumpInput::Get().Held() ? ch::charge::WordMax() : 0;
        }

        void StartCharge(Track& t, int max)
        {
            t.charging     = true;
            t.chargeHold   = -1.0f;
            t.chargeTime   = 0.0f;
            t.chargeMeter  = 0.0f;
            t.chargeWord   = 0;
            t.chargeMax    = max;
            t.chargeLaunch = false;
            t.chargeApex   = false;
            t.windup       = -1.0f;
            ch::charge::Post(ch::charge::Signal::Start);
            if (LogBudget()) LOG_INFO("charge jump: Jump held since the landing - charging (up to word {})", max);
        }

        /// @brief One grounded step of a landing's held Jump, before its charge: released, it is nothing; held for the
        ///        delay, the charge starts.
        void WaitForCharge(const ::bhkCharacterController& c, Track& t, float dt)
        {
            if (t.chargeHold < 0.0f || t.charging) return;
            if (!JumpInput::Get().Held()) {
                t.chargeHold = -1.0f;
                return;
            }
            t.chargeHold += dt;
            if (t.chargeHold < ch::charge::Tune().delay) return;
            t.chargeHold = -1.0f;
            if (const int max = ChargeOnLanding(c); max > 0) StartCharge(t, max);
        }

        /// @brief One step of a charge: the meter and its locks. Returns whether Jump was released (the launch).
        bool StepCharge(Track& t, float dt)
        {
            const ch::charge::Tunables& k   = ch::charge::Tune();
            const int                   max = t.chargeMax;
            t.chargeTime += dt;
            t.chargeMeter = (std::min)(t.chargeTime / k.time, max >= 2 ? 1.0f : k.lock1);
            if (t.chargeWord < 1 && t.chargeMeter >= k.lock1) {
                t.chargeWord = 1;
                ch::charge::Post(ch::charge::Signal::Lock, 1);
                if (LogBudget()) LOG_INFO("charge jump: lock 1 (Nah) at {:.3f} s", t.chargeTime);
            }
            if (t.chargeWord < 2 && max >= 2 && t.chargeMeter >= 1.0f) {
                t.chargeWord = 2;
                ch::charge::Post(ch::charge::Signal::Lock, 2);
                if (LogBudget()) LOG_INFO("charge jump: lock 2 (Kest) at {:.3f} s", t.chargeTime);
            }
            return !JumpInput::Get().Held();
        }

        /// @brief The charge's release: straight up to the height the charge reached, the fall forgiven down to the launch
        ///        height (landing back where it started does no fall damage).
        /// @note  Kest's lock gives the full height. Before it, the Nah launch: half the height, holdMin of that released
        ///        at once, rising to all of it at the top of the hold (lock 1 without Kest, lock 2 with it).
        void ChargeLaunch(::bhkCharacterController& c, Track& t, const ch::FloorVerdict& fv, float dt)
        {
            const ch::charge::Tunables& k     = ch::charge::Tune();
            const float                 top   = t.chargeMax >= 2 ? 1.0f : k.lock1;
            const float                 hold  = std::clamp(t.chargeMeter / top, 0.0f, 1.0f);
            const float                 share = t.chargeWord >= 2 ? 1.0f : 0.5f * (k.holdMin + (1.0f - k.holdMin) * hold);
            const float                 scale = ch::charge::GraphScale();
            const float                 height = k.height * share * scale;
            float gx, gy, gz;
            WorldGravity(c, gx, gy, gz);
            const float g     = std::sqrt(gx * gx + gy * gy + gz * gz) * c.m_gravity;
            const float speed = std::sqrt(2.0f * g * (std::max)(0.0f, height) / kGameUnitsPerHavok);
            t.charging = false;
            t.toApex   = g > 0.0f ? speed / g : 0.0f;
            if (LogBudget())
                LOG_INFO("charge jump: released after {:.3f} s at meter {:.2f} (word {}) - {:.2f} of {:.0f} x graph scale {:.2f} = {:.0f} game "
                         "units, {:.2f} Havok units/s, {:.3f} s to the apex",
                         t.chargeTime, t.chargeMeter, t.chargeWord, share, k.height, scale, height, speed, t.toApex);
            ch::charge::Post(ch::charge::Signal::Launch, t.chargeWord);
            const int word = t.chargeWord;
            Launch(c, t, AirEntry::Charged, fv, dt, height, speed);
            t.chargeWord   = word;
            t.chargeLaunch = true;
            t.chargeApex   = false;
        }

        /// @brief Snaps the character down onto the walkable floor `dz` (negative, Havok units) below its feet (M8).
        void Stick(::bhkCharacterController& c, float dz)
        {
            ::hkVector4 pos;
            c.GetPositionImpl(pos, true);
            pos(2) += dz;
            c.SetPositionImpl(pos, true, false);
        }

        void SetSupportFrom(::bhkCharacterController& c, const ch::FloorVerdict& fv)
        {
            if (!fv.supportBody) return;
            ::hkpRigidBody* body = ::hkpGetRigidBody(fv.supportBody);
            if (body && body != c.m_supportBody.val()) c.SetSupportBody(body);
        }

        /// @brief Runs one managed step through the vanilla state now current (Swimming, Climbing, ...).
        void RunCurrentVanilla(::bhkCharacterController& c)
        {
            const ::hkpCharacterState* state = ::hkExtensionAccess<::hkpCharacterContext>::stateManager(c.m_context)->getState(c.m_context.getState());
            if (!state) return;
            const auto fn = reinterpret_cast<SimulateFn>((*reinterpret_cast<void* const* const*>(state))[kSimulateSlot]);
            fn(state, &c);
        }

        void PublishHud(::bhkCharacterController& c, const Track& t, const ch::Hull& hull, const ch::FloorVerdict& fv)
        {
            ch::hud::Controller h;
            const ch::FloorTunables tun;
            h.feet         = { hull.cx, hull.cy, hull.feetZ };
            h.radius       = hull.radius;
            h.height       = hull.topZ - hull.feetZ;
            h.mode         = t.hanging ? "Hanging" : Name(t.mode);
            h.entry        = Name(t.entry);
            h.verdict      = fv.ground;
            h.groundNz     = fv.groundNz;
            h.supportHits  = fv.supportHits;
            h.walkableHits = fv.walkableHits;
            h.support      = fv.support;
            if (t.sliding) h.slide = { t.vx, t.vy, 0.0f };
            h.jumpIn       = t.mode != Mode::Grounded ? -1.0f : t.gather ? t.gatherLeft : t.windup;
            h.airTime      = t.airTime;
            const ::hkVector4 v = c.m_outVelocity;
            h.velocity = { v(0), v(1), v(2) };
            const auto goes = t.momentum.Velocity(), weighs = t.momentum.Weight();
            h.momentum = { goes.x / kGameUnitsPerHavok, goes.y / kGameUnitsPerHavok, goes.z / kGameUnitsPerHavok };
            h.weight   = { weighs.x / hky::locomotion::kGravity, weighs.y / hky::locomotion::kGravity, weighs.z / hky::locomotion::kGravity };
            h.lean     = t.momentum.Lean();
            float dx, dy;
            DesiredHorizontal(c, dx, dy);
            h.desired = { dx, dy, 0.0f };
            const int perEnd = static_cast<int>(fv.hits.size());
            h.rayCount       = fv.longBody ? 2 * perEnd : perEnd;
            for (int i = 0; i < h.rayCount; i++) {
                const bool          hind = i >= perEnd;
                const int           k    = hind ? i - perEnd : i;
                const ch::FloorHit& hit  = hind ? fv.hindHits[k] : fv.hits[k];
                ch::hud::Ray&       r    = h.rays[i];
                float x, y;
                ch::FloorRayXY(hull, k, tun, x, y, hind);
                if (fv.longBody && k == 0) h.ends[h.endCount++] = { x, y, hull.feetZ };
                r.cast     = hit.cast;
                r.top      = { x, y, hull.feetZ + (std::max)(hull.radius, hull.lift) };
                r.bottom   = { x, y, hull.feetZ - c.m_stepHeight };
                r.hit      = hit.hit;
                r.hitZ     = hull.feetZ + hit.dz;
                r.walkable = hit.hit && hit.nz >= ch::WalkableZ(c) && hit.layer != ch::kCharControllerLayer;
                r.wall     = hit.hit && (hit.nz < tun.wallNormalZ || hit.layer == ch::kCharControllerLayer);
            }
            const ch::HullShape shape = ch::ReadHullShape(hull);
            h.capsuleCount            = (std::min)(shape.count, static_cast<int>(h.capsules.size()));
            for (int i = 0; i < h.capsuleCount; i++) {
                const ch::HullShape::Capsule& s = shape.capsules[i];
                h.capsules[i] = { { s.a[0], s.a[1], s.a[2] }, { s.b[0], s.b[1], s.b[2] }, s.radius };
            }
            h.otherShape = shape.other || shape.count > h.capsuleCount;
            static_assert(std::tuple_size_v<decltype(h.hullPoints)> >= ch::HullShape::kPoints && std::tuple_size_v<decltype(h.hullEdges)> >= ch::HullShape::kEdges);
            for (int i = 0; i < shape.pointCount; i++) h.hullPoints[i] = { shape.points[i][0], shape.points[i][1], shape.points[i][2] };
            for (int e = 0; e < shape.edgeCount; e++) h.hullEdges[e] = shape.edges[e];
            h.hullEdgeCount = shape.edgeCount;
            h.boxMin     = { shape.min[0], shape.min[1], shape.min[2] };
            h.boxMax     = { shape.max[0], shape.max[1], shape.max[2] };
            h.lift       = hull.lift;
            h.pogo       = t.mode == Mode::Grounded && t.pogoHeld && t.pogoRay >= 0 && t.pogoRay < h.rayCount;
            h.pogoRay    = h.pogo ? t.pogoRay : -1;
            h.pogoRate   = t.pogoApplied;
            ch::hud::Publish(h);
        }

        /// @brief The HUD's Parkour part from one step of the launch trigger: the ledge seen, and the solved arc flown
        ///        from its takeoff along the run (rising and falling as the plan does).
        void PublishParkour(const ch::Hull& hull, const ch::launch::Ahead& seen, const hky::locomotion::Route& route,
                            const hky::locomotion::Affordance* reach, float reachDistance, const hky::locomotion::EdgeSpot& reachSpot,
                            const hky::locomotion::LaunchTunables& tun, float hx,
                            float hy, float speed, bool held)
        {
            const hky::locomotion::LaunchPlan& plan = route.plan;
            constexpr float  k = kGameUnitsPerHavok;
            ch::hud::Parkour p;
            p.seen = seen.seen;
            if (seen.seen) {
                p.interactable = plan.found;
                p.refused      = *seen.refused ? seen.refused : plan.failed;
                p.frontLedge   = { seen.front[0] / k, seen.front[1] / k, seen.front[2] / k };
                p.backLedge    = { seen.back[0] / k, seen.back[1] / k, seen.back[2] / k };
                p.frontNormal  = { seen.normal[0], seen.normal[1], 0.0f };
                p.hasBack      = seen.hasBack;
                p.height = seen.height, p.depth = seen.depth, p.distance = seen.distance, p.aboveSlope = seen.aboveSlope;
            }
            p.launchIn   = route.pendingIn;
            p.autoLaunch = route.pendingIn >= 0.0f && !held;
            p.offers     = route.offers;
            if (reach) {
                p.haveReach     = true;
                /// @note A path longer than the HUD holds is shown from a few points before the nearest one on.
                int skip = 0;
                for (float s = 0.0f; static_cast<int>(reach->edge.size()) - skip > ch::hud::Parkour::kReachPoints; ++skip) {
                    s += std::hypot(reach->edge[skip + 1].at.x - reach->edge[skip].at.x, reach->edge[skip + 1].at.y - reach->edge[skip].at.y);
                    if (s > reachSpot.s - 200.0f) break;
                }
                for (std::size_t i = static_cast<std::size_t>(skip); i < reach->edge.size() && p.reachCount < ch::hud::Parkour::kReachPoints; ++i) {
                    const hky::physics::Vec3& e = reach->edge[i].at;
                    p.reachEdge[static_cast<std::size_t>(p.reachCount++)] = { e.x / k, e.y / k, e.z / k };
                }
                p.reachHeight   = reachSpot.at.z - hull.feetZ * k;
                p.reachDistance = reachDistance;
                p.reachFence    = reach->kind == hky::locomotion::AffordanceKind::Fence;
                const hky::physics::Vec3 hold = hky::locomotion::HoldPoint(*reach, reachSpot.at);
                p.handHold      = { hold.x / k, hold.y / k, hold.z / k };
                p.holdWeight    = ch::affordance::HoldWeight(reachDistance);
            }
            if (plan.found && seen.obstacle) {
                p.vz = plan.vz, p.apex = plan.apex, p.takeoff = plan.takeoff;
                const float h  = std::hypot(hx, hy);
                const float ux = hx / h, uy = hy / h;
                const float out = (seen.obstacle->distance - plan.takeoff) / k;
                const float x0 = hull.cx + ux * out, y0 = hull.cy + uy * out;
                const float up = plan.vz / tun.riseGravity;
                p.arcCount = ch::hud::Parkour::kArc;
                for (int i = 0; i < p.arcCount; i++) {
                    const float t = plan.airTime * static_cast<float>(i) / static_cast<float>(p.arcCount - 1);
                    const float z = t <= up ? plan.vz * t - 0.5f * tun.riseGravity * t * t
                                            : plan.apex - 0.5f * tun.fallGravity * (t - up) * (t - up);
                    const float run = speed * t / k;
                    p.arc[static_cast<std::size_t>(i)] = { x0 + ux * run, y0 + uy * run, hull.feetZ + z / k };
                }
            }
            ch::hud::Publish(p);
        }

        /// @brief The routed jump on the ground (traversal plan §1b): the traversal check along the run and the ring's
        ///        record in reach, then locomotion::RouteJump. Returns whether it ran the step (launched, or held a press
        ///        for the takeoff); false leaves the step to the ordinary ground path, a plain jump's wind-up included.
        /// @note The request is the game's (`want` Jumping, made only while kCanJump is set): the button is never read.
        /// @note Traversal routes are offered (the HUD shows them) but not taken: the state does not exist yet.
        /// @note A held press plays the wind-up's jump start (takeoff::Begin) and launches at the solved takeoff instead of
        ///       the clip's; an auto launch has no wind-up: the predictor flies it ahead (GroundNote::jumpIn), so the
        ///       pose search sees it coming.
        /// @note A solved launch never takes the variable jump's release: letting go would cut the arc under the top.
        bool SolvedLaunch(::bhkCharacterController& c, Track& t, const ch::Hull& hull, const ch::FloorVerdict& fv, int want, float dt)
        {
            namespace lc = hky::locomotion;
            t.launchIn          = -1.0f;
            const bool  pressed = want == ::HK_CHARACTER_JUMPING && t.windup < 0.0f && t.route.launch.waiting < 0.0f;
            float       hx = c.m_outVelocity(0), hy = c.m_outVelocity(1);
            if (t.springInit) hx = t.vx, hy = t.vy;
            const float speed  = std::hypot(hx, hy) * kGameUnitsPerHavok;
            lc::LaunchTunables tun = ch::launch::Tunables(c, hull, LaunchSpeed(c), JumpWindup(true));
            const ch::launch::Ahead seen = speed >= tun.minSpeed ? ch::launch::Probe(hull, fv, hx, hy) : ch::launch::Ahead{};
            const std::optional<lc::LaunchObstacle>& ahead = seen.obstacle;
            lc::Affordance reachRecord;
            float          reachDistance = 0.0f;
            lc::EdgeSpot   reachSpot;
            const RE::NiPointer<RE::Actor> actor = ch::ManagedActor(c);
            const float    facing  = actor ? actor->GetAngleZ() : std::atan2(hx, hy);
            /// @note The vault (the user's rule, 2026-12-21, in place of the sprint state's of 2026-12-12): at any gait, a fence she has
            ///       held the stick at a moment (CharIntent.h) is gone over by itself; else nothing leaves without a press. What is no
            ///       higher than her step her body walks up, and is never vaulted. Running along the fence the place query's reading
            ///       (ScoreFront) still says no, so what it shows is what happens.
            /// @note Its launch may be stronger than the jump's: a vault has the hands on the top to push off. With the jump's
            ///       own budget (76 high) every fence in Riverwood (74 to 93) was refused as too tall.
            const lc::PlaceTunables places;
            const float into  = seen.seen && speed > 1.0f ? -(hx * seen.normal[0] + hy * seen.normal[1]) / std::hypot(hx, hy) : 0.0f;
            float       push = into;
            if (ch::move::Snapshot snap; seen.seen && actor && ch::move::Current(actor->GetFormID(), snap) && snap.input.haveStick)
                push = -(snap.input.stickX * seen.normal[0] + snap.input.stickY * seen.normal[1]);
            const lc::FrontScore front = lc::ScoreFront(push, into, 1.0f, places);
            const float          at    = std::atan2(-seen.normal[0], -seen.normal[1]);
            const char* noVault = !seen.seen ? "" : seen.height <= c.m_stepHeight * kGameUnitsPerHavok ? "no higher than her step"
                                : !ch::intent::Meant(at) ? "the stick not held at it"
                                : front.over <= places.bar ? front.weak : front.over < front.onto ? "running along it" : "";
            const bool  vault = seen.seen && !*noVault;
            if (vault) tun.maxSpeed = (std::max)(tun.maxSpeed, std::sqrt(2.0f * tun.riseGravity * (places.classes.fence + tun.clearance + 4.0f)));
            tun.autoSpeed = vault && tun.autoSpeed > 0.0f ? tun.minSpeed : 0.0f;
            /// @note The HUD is shown what lies up to twice the reach away (red past it); a route takes only what is in reach.
            const bool     seenNear = ch::affordance::InReach(hull, facing, 2.0f * ch::affordance::kReach, reachRecord, reachDistance, reachSpot);
            const bool     inReach  = seenNear && reachDistance <= ch::affordance::kReach;
            const bool     wasWaiting = t.route.launch.waiting >= 0.0f;
            lc::RouteContext rc;
            rc.requested = pressed;
            rc.ahead     = ahead ? &*ahead : nullptr;
            rc.reach     = inReach ? &reachRecord : nullptr;
            rc.speed     = speed;
            const lc::Route route = lc::RouteJump(t.route, rc, tun, dt);
            const lc::LaunchPlan& plan = route.plan;
            /// @note A refused ledge is logged once (by its body and reason), with what it measured.
            if (seen.seen) {
                const char* why = seen.refused;
                if (!*why && !plan.found) why = plan.failed;
                if (*why && (seen.body != t.refusedBody || why != t.refusedWhy || noVault != t.refusedVault) && LogBudget())
                    LOG_INFO("solved launch: none - {:.0f} high ({:.0f} over the slope), {:.0f} deep, {:.0f} ahead at {:.0f}/s, ground n.z {:.2f}: {}; "
                             "vault {:.2f} (over {:.2f} goes; stick {:.2f}, run {:.2f} square): {}",
                             seen.height, seen.aboveSlope, seen.depth, seen.distance, speed, fv.groundNz, why, front.over, places.bar, push, into,
                             vault ? "meant" : noVault);
                if (*why) t.refusedBody = seen.body, t.refusedWhy = why, t.refusedVault = noVault;
            }
            if (ch::hud::On())
                PublishParkour(hull, seen, route, seenNear ? &reachRecord : nullptr, reachDistance, reachSpot, tun, hx, hy, speed, t.route.launch.waiting >= 0.0f);
            if (route.kind == lc::RouteKind::Launch) {
                if (LogBudget())
                    LOG_INFO("solved launch: {} - {:.0f} high, {:.0f} deep, {:.0f} ahead at {:.0f}/s: vz {:.0f} (the jump's {:.0f})",
                             route.autoRoute ? "auto" : "pressed", ahead->height, ahead->depth, ahead->distance, speed, route.vz, tun.maxSpeed);
                Launch(c, t, AirEntry::Jumped, fv, dt, 0.0f, route.vz / kGameUnitsPerHavok);
                return true;
            }
            if (route.kind == lc::RouteKind::Plain && wasWaiting) {
                if (LogBudget()) LOG_INFO("solved launch: the held press lost its obstacle - the plain jump");
                Launch(c, t, AirEntry::Jumped, fv, dt);
                return true;
            }
            if (route.kind != lc::RouteKind::None) return false;
            if (route.pendingIn >= 0.0f) t.launchIn = route.pendingIn, t.launchVz = route.pendingVz / kGameUnitsPerHavok;
            if (t.route.launch.waiting < 0.0f) return false;
            if (pressed) {
                ch::takeoff::Begin();
                if (LogBudget()) LOG_INFO("solved launch: press held {:.3f} s for the takeoff", route.pendingIn);
            }
            if (ch::Supported(fv)) SetSupportFrom(c, fv);
            GroundStep(c, t, fv, dt);
            return true;
        }

        /// @brief Leaves the ground by `leap`, as it was worked out.
        void LeapNow(::bhkCharacterController& c, Track& t, const ch::Hull& hull, const ch::FloorVerdict& fv, const ch::rail::Leap leap, float dt, const std::string& why)
        {
            const auto actor = ch::ManagedActor(c);
            if (LogBudget())
                LOG_INFO("parkour: {} ({}) - vz {:.0f}, {:.0f}/s along the ground, {:.2f} s in the air{}", leap.what, why, leap.vz, std::hypot(leap.vx, leap.vy), leap.airTime,
                         leap.aimed ? std::format(", to ({:.0f}, {:.0f})", leap.x, leap.y) : "");
            Launch(c, t, AirEntry::Jumped, fv, dt, 0.0f, leap.vz / kGameUnitsPerHavok);
            /// @note Launch leaves by the run and the ground's lean; a leap goes exactly where it was worked out to.
            float gx, gy, gz;
            WorldGravity(c, gx, gy, gz);
            const ::hkVector4 surf = c.m_surfaceInfo.m_surfaceVelocity;
            c.m_outVelocity.set(leap.vx / kGameUnitsPerHavok + surf(0), leap.vy / kGameUnitsPerHavok + surf(1),
                                leap.vz / kGameUnitsPerHavok + surf(2) + gz * c.m_gravity * dt, 0.0f);
            t.leaping = true, t.leapAimed = leap.aimed;
            t.wallX = leap.x / kGameUnitsPerHavok, t.wallY = leap.y / kGameUnitsPerHavok;
            t.leapX = leap.wall ? leap.footX / kGameUnitsPerHavok : t.wallX, t.leapY = leap.wall ? leap.footY / kGameUnitsPerHavok : t.wallY;
            t.leapLeft = leap.wall ? leap.toWall : leap.airTime, t.leapHold = leap.hold;
            t.wallIn = leap.wall ? leap.toWall : -1.0f, t.wallRest = leap.airTime - leap.toWall, t.wallTo = leap.z;
            if (leap.aimed || leap.hold) ch::travel::HerLeap({ leap.x, leap.y, leap.z }, leap.airTime);
            if (leap.hold) ch::hang::Approach(leap);
            if (leap.next) ch::hang::GoingOn(leap);
            if (actor) ch::rail::Flew(hull, leap, actor->GetAngleZ());
            if (leap.aimed && !leap.hold) ch::spots::Leapt(leap.what, leap.x, leap.y, leap.z);
            /// @note Her leap to a place goes to her graph as a one-step sequence on its traversal channel (8c-3 stage b): the graph learns where she
            ///        goes, how high and for how long, as an NPC's would. She still leaves here, as before: what the step's event drives comes later.
            t.leapSent = false;
            if (actor && actor->IsPlayerRef() && leap.aimed && !leap.hold) {
                namespace seq    = CB::feature::sequence;
                const char* kind = std::string_view(leap.what) == "down" ? "Drop" : "Leap";
                if (seq::Listening(actor.get(), "Traversal", kind)) {
                    hky::locomotion::SeqStep step;
                    step.kind   = kind;
                    /// @note Every field the step states is written, and one left out keeps what the last step wrote: a leap to a hold sets arrival 2
                    ///       (hanging), and the next leap to a place arrived at the catch with it (the 08:32 run: every jump ended in the hang).
                    step.fields = { { "target", std::array<float, 4>{ leap.x, leap.y, leap.z, 0.0f } }, { "rise", leap.z - actor->GetPositionZ() }, { "airTime", leap.airTime },
                                    { "arrival", std::int32_t{ 0 } }, { "from", std::int32_t{ 0 } }, { "hold", false }, { "free", false }, { "clip", std::int32_t{ 0 } } };
                    /// @note And as a path, from her feet to where she lands (warp-and-path.md step 1: a path through a POINTER variable).
                    const RE::NiPoint3 at = actor->GetPosition();
                    step.fields.emplace_back("path", std::make_shared<const hky::locomotion::Path>(
                                                         std::vector<hky::locomotion::PathPoint>{ { { at.x, at.y, at.z } }, { { leap.x, leap.y, leap.z } } }));
                    const std::string what = leap.what;
                    seq::Send(actor.get(), "Traversal", { 1, { std::move(step) }, [what](const hky::locomotion::SeqReply& r) {
                                                       if (LogBudget())
                                                           LOG_INFO("sequence: her {} {}{}", what, r.outcome == hky::locomotion::SeqReply::Outcome::Done ? "done" : "failed",
                                                                    r.why.empty() ? std::string() : std::format(" ({})", r.why));
                                                   } });
                    t.leapSent = true;
                } else if (LogBudget())
                    LOG_INFO("sequence: her {} not sent: her graph does not listen on 'Traversal' for {}", leap.what, kind);
            }
            t.leapOver = leap.over, t.overFor = 0.0f;
            t.overX = leap.overX * leap.overSpeed / kGameUnitsPerHavok, t.overY = leap.overY * leap.overSpeed / kGameUnitsPerHavok;
        }

        /// @brief The player's step on the new parkour (CharMoves.h, the debug choice): asked every step, on the ground too. Returns whether it
        ///        ran the step. @note Has: in the air to the engine, no gravity, no fall counted, any jump waiting dropped. Off: on at its
        ///        velocity, on her feet where it says she stands and there is floor, else falling from here.
        bool MovesStep(::bhkCharacterController& c, Track& t, const ch::Hull& hull, const ch::FloorVerdict& fv, float dt)
        {
            const ::hkVector4 v0 = c.m_outVelocity;
            const auto        mv = ch::moves::Step(c, hull, { v0(0) * kGameUnitsPerHavok, v0(1) * kGameUnitsPerHavok, v0(2) * kGameUnitsPerHavok },
                                                   t.mode != Mode::Airborne, dt);
            if (mv.does == ch::moves::Does::None) return false;
            const float vx = mv.velocity.x / kGameUnitsPerHavok, vy = mv.velocity.y / kGameUnitsPerHavok, vz = mv.velocity.z / kGameUnitsPerHavok;
            if (mv.does == ch::moves::Does::Has) {
                if (t.mode != Mode::Airborne) EnterAirborne(c, t, AirEntry::Launched, fv, 0.0f);
                if (t.windup >= 0.0f) ch::takeoff::End();
                t.windup = -1.0f, t.route.launch.waiting = -1.0f;
                DropGather(c, t);
                t.hanging = t.leaping = t.leapHold = false;
                c.m_flags &= ~ch::kJumping;
                c.m_outVelocity.set(vx, vy, vz, 0.0f);
                t.airTime = 0.0f, c.m_fallTime = 0.0f;
                RebaseFall(c, t, HeightGame(c), 0.0f, "on a move");
                return true;
            }
            if (mv.stands && ch::Supported(fv)) {
                EnterGrounded(c, t, Mode::Grounded, "off a move, on her feet", fv, 0.0f);
                SetSupportFrom(c, fv);
                /// @note As the ground step carries them: relative to the floor's own velocity, and with springInit, or it reads the last
                ///       catch-up velocity instead and she stops dead (the review).
                const ::hkVector4 surf = c.m_surfaceInfo.m_surfaceVelocity;
                t.vx = vx - surf(0), t.vy = vy - surf(1), t.ax = t.ay = 0.0f, t.springInit = true;
                GroundStep(c, t, fv, dt);
                return true;
            }
            if (t.mode != Mode::Airborne) EnterAirborne(c, t, AirEntry::Launched, fv, 0.0f);
            c.m_outVelocity.set(vx, vy, vz, 0.0f);
            t.airTime = 0.0f, c.m_fallTime = 0.0f;
            RebaseFall(c, t, HeightGame(c), 0.0f, "off a move");
            t.entry = AirEntry::Launched, t.ground = {}, t.ax = t.ay = 0.0f;
            AirStep(c, t, dt, false);
            return true;
        }

        /// @brief The player's step from the moment she has a hold (CharHang.h) until she is off it. Returns whether it ran the step.
        /// @note  No gravity and no fall: the hang says where her feet are, and the step's velocity takes them there. What she fell before the catch
        ///        is forgiven, and a fall after it counts from here.
        bool HangStep(::bhkCharacterController& c, Track& t, const ch::Hull& hull, const ch::FloorVerdict& fv, float dt)
        {
            namespace lc = hky::locomotion;
            /// @note On a dragon (CharDragon.h): its hold carries her, in the air to the engine with no fall counted, until she is off it.
            {
                const ::hkVector4 v0  = c.m_outVelocity;
                const auto        ride = ch::dragon::Step(c, hull, { v0(0) * kGameUnitsPerHavok, v0(1) * kGameUnitsPerHavok, v0(2) * kGameUnitsPerHavok },
                                                          t.mode == Mode::Airborne && !t.hanging && !(t.leaping && t.leapHold), dt);
                if (ride.does != ch::dragon::Does::None) {
                    /// @note A dragon caught her during a move: the move is over, or its hands stay on the old hold (CharHands reads them after).
                    if (ch::moves::On()) ch::moves::Lose("a dragon");
                    if (t.mode != Mode::Airborne) EnterAirborne(c, t, AirEntry::Launched, fv, 0.0f);
                    t.hanging = t.leaping = t.leapHold = false;
                    c.m_outVelocity.set(ride.velocity.x / kGameUnitsPerHavok, ride.velocity.y / kGameUnitsPerHavok, ride.velocity.z / kGameUnitsPerHavok, 0.0f);
                    t.airTime = 0.0f, c.m_fallTime = 0.0f;
                    RebaseFall(c, t, HeightGame(c), 0.0f, ride.does == ch::dragon::Does::Holds ? "on a dragon" : "off a dragon");
                    if (ride.does == ch::dragon::Does::Off) t.entry = AirEntry::Launched, t.ground = {}, t.ax = t.ay = 0.0f, AirStep(c, t, dt, false);
                    return true;
                }
            }
            /// @note The new parkour, next: with it chosen none of the old hang's catches below runs for her. Chosen mid-move, the old
            ///       rail, hang and opening let go of her once, or they went on holding her.
            {
                static bool wasNew = false;
                const bool  isNew  = ch::moves::New();
                if (isNew && !wasNew) {
                    ch::rail::Leave("the new parkour", 0.0f), ch::hang::Leave("the new parkour"), ch::through::Leave("the new parkour");
                    t.hanging = t.leaping = t.leapHold = false;
                }
                wasNew = isNew;
                if (isNew) return MovesStep(c, t, hull, fv, dt);
                /// @note The old parkour chosen during a move: asked once more, so it answers Off and tells her graph the move is over.
                if (ch::moves::On() && MovesStep(c, t, hull, fv, dt)) return true;
            }
            /// @note On the way down after a jump or off a wall, a hold of ours within reach is caught (traversal-cell-build.md step 4d).
            /// @note Careful off an edge (traversal-hfw.md P1.6): down to hang from it through the graph, the step she walked off on; or, the graph
            ///       not taking it, she falls and the edge is caught below (Grab, walked off included: the careful catch of the edge she left).
            if (t.mode == Mode::Airborne && !t.hanging && !(t.leaping && t.leapHold) && t.entry == AirEntry::WalkedOff && t.airTime <= dt * 1.5f) {
                const ::hkVector4 v = c.m_outVelocity;
                if (ch::hang::Down(hull, { v(0) * kGameUnitsPerHavok, v(1) * kGameUnitsPerHavok, v(2) * kGameUnitsPerHavok })) t.hanging = true, t.leaping = t.leapHold = false;
            }
            if (t.mode == Mode::Airborne && !t.hanging && !(t.leaping && t.leapHold) &&
                (t.entry == AirEntry::Jumped || t.entry == AirEntry::Launched || t.entry == AirEntry::WalkedOff)) {
                const ::hkVector4 v = c.m_outVelocity;
                if (ch::hang::Grab(hull, { v(0) * kGameUnitsPerHavok, v(1) * kGameUnitsPerHavok, v(2) * kGameUnitsPerHavok }, t.launchHeight, dt,
                                    t.entry != AirEntry::Launched)) {
                    t.hanging = true, t.leaping = t.leapHold = false;
                    /// @note A hold caught on the way down ends the step she fell by (a let go, a drop): it lands here, not on the ground.
                    if (std::exchange(t.leapSent, false))
                        CB::platform::thread::OnGameThread([] {
                            if (auto* player = RE::PlayerCharacter::GetSingleton()) CB::platform::physics::GameGraph(player).SendEvent("TR_StepDone");
                        });
                }
            }
            if (t.mode != Mode::Airborne || (!t.hanging && !(t.leaping && t.leapHold))) return false;
            if (!t.hanging) {
                const ::hkVector4 v = c.m_outVelocity;
                if (!ch::hang::Reached(hull, { v(0) * kGameUnitsPerHavok, v(1) * kGameUnitsPerHavok, v(2) * kGameUnitsPerHavok }, t.leapLeft + (t.wallIn >= 0.0f ? t.wallRest : 0.0f), dt)) {
                    if (!ch::hang::Busy()) t.leapHold = false;
                    return false;
                }
                t.hanging = true, t.leaping = t.leapHold = false;
            }
            /// @note Thrown off a dragon and caught by a ledge: the throw is over, with no landing to pay later.
            ch::dragon::Caught();
            hky::physics::Vec3 v;
            ch::rail::Leap     leap;
            const auto         set  = [&](float x, float y, float z) { c.m_outVelocity.set(x / kGameUnitsPerHavok, y / kGameUnitsPerHavok, z / kGameUnitsPerHavok, 0.0f); };
            /// @note On her way down to the hang the graph's warp carries her, from the top she walked off to the hang; held where she is till it does.
            {
                std::optional<hky::physics::Vec3> down;
                if (const auto actor = ch::ManagedActor(c))
                    down = CB::feature::warp::Follow(actor->GetFormID(), { hull.cx * kGameUnitsPerHavok, hull.cy * kGameUnitsPerHavok, hull.feetZ * kGameUnitsPerHavok }, dt);
                switch (ch::hang::DownStep(hull, down.has_value())) {
                case ch::hang::Downs::Going:
                    t.airTime = 0.0f, c.m_fallTime = 0.0f;
                    RebaseFall(c, t, HeightGame(c), 0.0f, "going down to a hang");
                    if (down) set(down->x, down->y, down->z);
                    else set(0.0f, 0.0f, 0.0f);
                    return true;
                case ch::hang::Downs::Hangs:
                    t.airTime = 0.0f, c.m_fallTime = 0.0f;
                    set(0.0f, 0.0f, 0.0f);
                    return true;
                case ch::hang::Downs::Falls:
                    t.hanging = false, t.ground = {}, t.ax = t.ay = 0.0f;
                    return false;
                case ch::hang::Downs::None: break;
                }
            }
            /// @note Only Sneak lets go of a hold (hang::Step; the user's pick, 2026-12-25): the careful trigger never does, held with the
            ///       stick away from the wall or with Sprint, nor held on into a hang from the careful way down. It stays caution: down over
            ///       an edge into a hang, down off a beam's side or end.
            auto               move = ch::hang::Step(hull, dt, v, leap);
            /// @note Her climb up through the graph (traversal-hfw.md P1.6): its warp carries her as an NPC's does, and lands her.
            std::optional<hky::physics::Vec3> follow;
            if (move != lc::HangMove::Drop && move != lc::HangMove::Leap)
                if (const auto actor = ch::ManagedActor(c))
                    follow = CB::feature::warp::Follow(actor->GetFormID(), { hull.cx * kGameUnitsPerHavok, hull.cy * kGameUnitsPerHavok, hull.feetZ * kGameUnitsPerHavok }, dt);
            if (move != lc::HangMove::Drop && move != lc::HangMove::Leap) move = ch::hang::Graph(move, follow.has_value());
            if (follow && move != lc::HangMove::Up) v = *follow;
            t.airTime = 0.0f, c.m_fallTime = 0.0f;
            RebaseFall(c, t, HeightGame(c), 0.0f, "hanging");
            switch (move) {
            case lc::HangMove::Up:
                set(0.0f, 0.0f, 0.0f);
                EnterGrounded(c, t, Mode::Grounded, "climbed up", fv, 0.0f);
                if (const auto actor = ch::ManagedActor(c)) ch::rail::Enter(hull, actor->GetAngleZ(), true);
                if (ch::Supported(fv)) SetSupportFrom(c, fv);
                GroundStep(c, t, fv, dt);
                break;
            case lc::HangMove::Leap:
                LeapNow(c, t, hull, fv, leap, dt, "from a hold");
                break;
            case lc::HangMove::Drop:
                ch::hang::Leave("let go", true);
                t.hanging = false, t.entry = AirEntry::Launched, t.ground = {}, t.ax = t.ay = 0.0f;
                /// @note Letting go is the graph's step as an NPC's is (traversal-hfw.md P1.6): Drop from a hang, its release clip played while she
                ///       falls, told done where she lands (EnterGrounded) as her leaps are.
                t.leapSent = false;
                if (const auto actor = ch::ManagedActor(c); actor && actor->IsPlayerRef() && CB::feature::sequence::Listening(actor.get(), "Traversal", "Drop")) {
                    const hky::physics::Vec3 feet{ hull.cx * kGameUnitsPerHavok, hull.cy * kGameUnitsPerHavok, hull.feetZ * kGameUnitsPerHavok };
                    hky::locomotion::SeqStep step;
                    step.kind   = "Drop";
                    step.fields = { { "target", std::array<float, 4>{ feet.x, feet.y, feet.z, 0.0f } }, { "rise", 0.0f }, { "arrival", std::int32_t{ 0 } },
                                    { "from", std::int32_t{ 2 } }, { "hold", false }, { "clip", std::int32_t{ 0 } } };
                    CB::feature::sequence::Send(actor.get(), "Traversal", { 1, { std::move(step) }, [](const hky::locomotion::SeqReply& r) {
                                                                               if (LogBudget())
                                                                                   LOG_INFO("sequence: her let go {}{}", r.outcome == hky::locomotion::SeqReply::Outcome::Done ? "done" : "failed",
                                                                                            r.why.empty() ? std::string() : std::format(" ({})", r.why));
                                                                           } });
                    t.leapSent = true;
                }
                set(0.0f, 0.0f, 0.0f);
                AirStep(c, t, dt, false);
                break;
            default:
                set(v.x, v.y, v.z);
                break;
            }
            return true;
        }

        /// @brief The player's step while she goes through an opening (CharThrough.h). Returns whether it ran the step.
        /// @note  As while she hangs: in the air to the engine, nothing pulling, and no fall in it. Out of the far side she falls from there.
        bool ThroughStep(::bhkCharacterController& c, Track& t, const ch::Hull& hull, const ch::FloorVerdict& fv, float dt)
        {
            if (ch::moves::New() || !ch::through::Busy()) return false;
            hky::physics::Vec3 v;
            const auto         does = ch::through::Step(hull, dt, v);
            if (t.mode != Mode::Airborne) EnterAirborne(c, t, AirEntry::Jumped, fv, 0.0f), c.m_flags |= ch::kJumping;
            t.leaping = t.leapHold = false;
            t.airTime = 0.0f, c.m_fallTime = 0.0f;
            RebaseFall(c, t, HeightGame(c), 0.0f, "through an opening");
            c.m_outVelocity.set(v.x / kGameUnitsPerHavok, v.y / kGameUnitsPerHavok, v.z / kGameUnitsPerHavok, 0.0f);
            t.hanging = does == ch::through::Does::Goes;
            if (t.hanging) return true;
            t.entry = AirEntry::Launched, t.ground = {}, t.ax = t.ay = 0.0f;
            AirStep(c, t, dt, false);
            return true;
        }

        /// @brief An NPC's step along its way (CharTravel.h), where that is not walking. Returns whether it ran the step.
        /// @note  In the air and hanging it is to the engine what the player is who hangs: InAir, with nothing pulling, and no fall in it.
        /// @brief The first airborne steps a warp carries, each told once: where the body was, where it goes, and the time left.
        void WarpTold(const char* name, const hky::physics::Vec3& feet, const CB::feature::warp::Warp& w, float left)
        {
            static std::atomic<int> told{ 0 };
            static std::mutex       lock;
            static double           lastUntil = 0.0;
            std::scoped_lock        held(lock);
            if (w.until == lastUntil || told.load() >= 20) return;
            lastUntil = w.until, ++told;
            LOG_INFO("warp: {} carried from ({:.0f}, {:.0f}, {:.0f}) to land on ({:.0f}, {:.0f}, {:.0f}) in {:.2f} s", name ? name : "", feet.x, feet.y, feet.z, w.target.x,
                     w.target.y, w.target.z, left);
        }

        bool TravelStep(::bhkCharacterController& c, Track& t, const ch::Hull& hull, ch::FloorVerdict& fv, float dt)
        {
            using Do = hky::locomotion::TravelStep::Do;
            hky::locomotion::TravelStep s;
            if (!ch::travel::Step(c, hull, dt, s)) {
                /// @note Let go up there: from here on it falls.
                if (t.hanging) t.hanging = false, t.entry = AirEntry::Launched, t.ground = {}, t.ax = t.ay = 0.0f;
                return false;
            }
            if (s.does != Do::Carry && s.does != Do::Wait) {
                if (t.hanging) {
                    t.hanging = false;
                    if (s.does == Do::Lost) t.entry = AirEntry::Launched, t.ground = {}, t.ax = t.ay = 0.0f, RebaseFall(c, t, HeightGame(c), 0.0f, "off the way");
                    else EnterGrounded(c, t, Mode::Grounded, "the way goes on over the floor", fv, 0.0f);
                }
                return false;
            }
            const ::hkVector4 surf = c.m_surfaceInfo.m_surfaceVelocity;
            /// @note Its graph's clip-shaped warp (traversal-hfw.md P1.2), or else its path (P1.3), when one runs: the body follows the clip it
            ///       plays, onto the step's target or along the path, in place of the way's own carrying, hanging or on the ground.
            const auto               actorNow = ch::ManagedActor(c);
            const hky::physics::Vec3 feetNow{ hull.cx * kGameUnitsPerHavok, hull.cy * kGameUnitsPerHavok, hull.feetZ * kGameUnitsPerHavok };
            std::optional<hky::physics::Vec3> follow = actorNow ? CB::feature::warp::Follow(actorNow->GetFormID(), feetNow, dt) : std::nullopt;
            if (!follow && actorNow) follow = CB::feature::path::Hold(actorNow->GetFormID(), feetNow, dt);
            const bool        goes = s.does == Do::Carry || follow.has_value();
            float vx = goes ? s.velocity.x / kGameUnitsPerHavok : 0.0f, vy = goes ? s.velocity.y / kGameUnitsPerHavok : 0.0f, vz = goes ? s.velocity.z / kGameUnitsPerHavok : 0.0f;
            if (follow) vx = follow->x / kGameUnitsPerHavok, vy = follow->y / kGameUnitsPerHavok, vz = follow->z / kGameUnitsPerHavok;
            if (s.air) {
                /// @note Its graph's warp, when one runs (warp-and-path.md 2a): the body lands where and when the graph says, on an arc
                ///       under the launch's gravity, in place of the way's own arc.
                if (const auto actor = follow ? nullptr : actorNow)
                    if (const std::optional<CB::feature::warp::Warp> w = CB::feature::warp::Fly(actor->GetFormID())) {
                        const double             left = w->until - std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
                        const hky::physics::Vec3 feet{ hull.cx * kGameUnitsPerHavok, hull.cy * kGameUnitsPerHavok, hull.feetZ * kGameUnitsPerHavok };
                        const hky::physics::Vec3 v = hky::locomotion::AirWarpVelocity(feet, w->target, static_cast<float>(left), ch::rail::Launch().riseGravity, dt);
                        vx = v.x / kGameUnitsPerHavok, vy = v.y / kGameUnitsPerHavok, vz = v.z / kGameUnitsPerHavok;
                        WarpTold(actor->GetName(), feet, *w, static_cast<float>(left));
                    }
                if (t.mode != Mode::Airborne) EnterAirborne(c, t, AirEntry::Jumped, fv, vz), c.m_flags |= ch::kJumping;
                t.hanging = true, t.airTime = 0.0f, c.m_fallTime = 0.0f;
                RebaseFall(c, t, HeightGame(c), 0.0f, "on a way");
                c.m_outVelocity.set(vx, vy, vz, 0.0f);
                return true;
            }
            t.hanging = false;
            /// @note The way says there is a floor: along a beam a few units wide the rays may all miss it.
            if (fv.ground == ch::Ground::Airborne) {
                fv.ground = ch::Ground::Grounded, fv.support = 1.0f, fv.groundNx = fv.groundNy = 0.0f, fv.groundNz = 1.0f, fv.supportHits = fv.walkableHits = 1;
                fv.hits[0] = { true, true, 0.0f, 0.0f, 0.0f, 1.0f, 0, nullptr };
            }
            if (t.mode == Mode::Airborne) EnterGrounded(c, t, Mode::Grounded, "the way has a floor", fv, 0.0f);
            if (ch::Supported(fv)) SetSupportFrom(c, fv);
            GroundStep(c, t, fv, dt, !goes);
            if (goes) {
                c.m_outVelocity.set(vx + surf(0), vy + surf(1), vz + surf(2), 0.0f);
                t.vx = t.toldX = vx, t.vy = t.toldY = vy, t.pogoApplied = 0.0f;
            }
            return true;
        }

        /// @brief The player's parkour on the ground (CharRail.h): onto the rail under her, and the next step off it, or Jump, or
        ///        up onto a fence. Returns whether it ran the step (she leapt).
        bool Parkour(::bhkCharacterController& c, Track& t, const ch::Hull& hull, const ch::FloorVerdict& fv, int want, float dt)
        {
            if (!ch::rail::On() || ch::moves::New() || !hull.valid) return false;
            ch::rail::SetLaunch(ch::launch::Tunables(c, hull, LaunchSpeed(c), JumpWindup(true)));
            const auto actor = ch::ManagedActor(c);
            if (!actor) return false;
            ch::rail::Enter(hull, actor->GetAngleZ(), false);
            const float vx = t.vx * kGameUnitsPerHavok, vy = t.vy * kGameUnitsPerHavok, speed = std::hypot(vx, vy), most = JumpWindup(true);
            const auto  wait = [&] {
                if (ch::Supported(fv)) SetSupportFrom(c, fv);
                GroundStep(c, t, fv, dt);
                return true;
            };
            if (t.gather) {
                /// @note She goes on as she was while she gathers, and leaves when the clip pushes off (CharJumpTakeoff), or from the end she comes to.
                t.gatherLeft -= dt, t.gatherTook += dt;
                if (t.gather->aimed || t.gather->hold) ch::travel::HerLeap({ t.gather->x, t.gather->y, t.gather->z }, 0.1f);
                if (!ch::hang::Reaim(hull, speed, *t.gather)) {
                    if (LogBudget()) LOG_INFO("parkour: too slow for the wall now ({:.0f}/s)", speed);
                    DropGather(c, t);
                    return false;
                }
                if (t.gatherRuns) {
                    /// @brief The longest she runs for it, and the stick this far off the way to it is another's (seconds, radians).
                    constexpr float kRuns = 2.0f, kOff = 0.9f;
                    const float     dx = t.gather->x - hull.cx * kGameUnitsPerHavok, dy = t.gather->y - hull.cy * kGameUnitsPerHavok, d = std::hypot(dx, dy);
                    float           stick = 0.0f;
                    bool            pushing = false;
                    ch::rail::Stick(pushing, stick);
                    if (!pushing || t.gatherTook > kRuns || std::fabs(hky::locomotion::HeadingDelta(stick, std::atan2(dx, dy))) > kOff) {
                        DropGather(c, t);
                        return false;
                    }
                    t.launchIn = (std::max)(0.0f, d - t.gather->goAt) / (std::max)(speed, 60.0f), t.launchVz = t.gather->vz / kGameUnitsPerHavok;
                    if (t.launchIn > most) return wait();
                    t.gatherRuns = false, t.gatherLeft = (std::max)(t.launchIn, 0.05f), t.gatherTook = 0.0f;
                    if (most > kWindupDone) ch::takeoff::Begin(), ch::rail::Gathering(true);
                    return wait();
                }
                /// @note Up a wall she leaves by where she is, not when the clip would: too soon and she is short of it.
                const bool ready = ch::takeoff::IsReady() && !t.gather->wall, end = ch::rail::AtEnd(hull, vx, vy, dt);
                if (ready || end || t.gatherLeft <= 0.0f) {
                    LeapNow(c, t, hull, fv, *t.gather, dt, std::format("{:.2f} s to wind up, {}", t.gatherTook, ready ? "by the clip" : end ? "at the end" : "the most there is"));
                    return true;
                }
                t.launchIn = t.gatherLeft, t.launchVz = t.gather->vz / kGameUnitsPerHavok;
                return wait();
            }
            ch::rail::Leap leap;
            auto           runsOn = ch::stride::Does::Nothing;
            /// @note On to what lies low in her way, and from one to the next, as she runs (the user's picture: a few rocks, and still sprinting after them).
            if (want != ::HK_CHARACTER_JUMPING && t.windup < 0.0f && t.route.launch.waiting < 0.0f && !ch::rail::Riding()) {
                float soon = 0.0f;
                runsOn     = ch::stride::Next(leap, soon);
                if (runsOn == ch::stride::Does::Leaves) {
                    LeapNow(c, t, hull, fv, leap, dt, "running over it");
                    return true;
                }
                if (runsOn == ch::stride::Does::Nears) {
                    /// @note The prediction flies it ahead, so the clip that leaves the ground is under way by then.
                    t.launchIn = soon, t.launchVz = leap.vz / kGameUnitsPerHavok;
                    return wait();
                }
                leap = {};
            }
            /// @note Straight at an opening she goes through it with no press, at any gait once the stick has been held at it a moment
            ///       (through::Offer; the user's, 2026-12-21, in place of the sprint state). Jump is for what is over her.
            if (want != ::HK_CHARACTER_JUMPING && t.windup < 0.0f) {
                float stick   = 0.0f;
                bool  pushing = false;
                ch::rail::Stick(pushing, stick);
                if (pushing && ch::through::Offer(hull, stick, speed)) {
                    ch::rail::Leave("through an opening", 0.6f);
                    return ThroughStep(c, t, hull, fv, dt);
                }
            }
            /// @note On a post with the stick held the leap on is taken as if Jump were pressed: a post does not rest her (the user's bound).
            const bool     bound   = want != ::HK_CHARACTER_JUMPING && t.windup < 0.0f && t.route.launch.waiting < 0.0f && ch::rail::Bounds();
            const bool     pressed = (want == ::HK_CHARACTER_JUMPING || bound) && t.windup < 0.0f && t.route.launch.waiting < 0.0f;
            if (bound && LogBudget()) LOG_INFO("parkour: a post, and the stick held: on from it");
            if (ch::rail::Riding()) {
                /// @note The prediction flies the next step ahead, as it does any launch decided on (GroundNote::jumpIn).
                float soon = -1.0f, rise = 0.0f;
                t.launchIn = -1.0f;
                if (ch::rail::StepSoon(hull, speed, c.m_stepHeight * kGameUnitsPerHavok, soon, rise)) t.launchIn = soon, t.launchVz = rise / kGameUnitsPerHavok;
            }
            /// @note A step she takes by herself is wound up for on the way to where it leaves from, so she does not stop there.
            constexpr float kLead = 0.25f, kGone = 0.6f;
            if (t.stepGather >= 0.0f && (t.stepGather += dt) > kGone) DropGather(c, t);
            else if (t.stepGather < 0.0f && most > kWindupDone && t.launchIn >= 0.0f && t.launchIn < kLead && ch::rail::Riding()) t.stepGather = 0.0f, ch::takeoff::Begin();

            bool goes = pressed && ch::rail::TakeJump(hull, vx, vy, leap);
            /// @note On what she only went up on to get higher: on from it at once.
            float heading = 0.0f, stickNow = 0.0f;
            bool  held    = false;
            ch::rail::Stick(held, stickNow);
            const bool onward = !pressed && ch::hang::GoesOn(hull, held, stickNow, heading);
            if (onward) {
                float score = 0.0f;
                goes = ch::hang::Offer(hull, heading, speed, leap, score, true);
                if (LogBudget()) LOG_INFO("parkour: on from there{}", goes ? "" : ", but it is out of reach now");
            }
            /// @note A post by the beam, and the stick held past it: up on to it without a press, as no more than a hop.
            bool hops = false;
            if (!pressed && !goes && ch::rail::Hops(hull, speed, heading)) {
                constexpr float kFar = 130.0f, kHigh = 75.0f, kOver = 12.0f;
                ch::rail::Leap  hop;
                float           score = 0.0f;
                const bool      any   = ch::hang::Offer(hull, heading, speed, hop, score, true);
                const float     away  = any ? std::hypot(hop.x - hull.cx * kGameUnitsPerHavok, hop.y - hull.cy * kGameUnitsPerHavok) : 0.0f, rise = any ? hop.z - hull.feetZ * kGameUnitsPerHavok : 0.0f;
                /// @note Never on to what her body steps up by itself (the user's, 2026-12-21).
                hops = any && hop.aimed && !hop.hold && !hop.wall && away < kFar && std::fabs(rise) < kHigh && rise > c.m_stepHeight * kGameUnitsPerHavok;
                if (hops) {
                    /// @note Up first and then over: the flattest way there from so near goes through its side.
                    const auto l = ch::rail::Launch();
                    hop.vz = (std::max)(hop.vz, (std::min)(l.maxSpeed, std::sqrt(2.0f * l.riseGravity * ((std::max)(rise, 0.0f) + l.clearance + kOver)))), hop.high = true;
                    ch::rail::Reaim(hull, speed, hop);
                    leap = hop, goes = true;
                }
                if (LogBudget()) LOG_INFO("parkour: something in the way along the beam: {}", hops ? std::format("a hop on to ({:.0f}, {:.0f}, {:.0f}), {:.0f} off and {:+.0f} high", hop.x, hop.y, hop.z, away, rise) : any ? std::format("{} {:.0f} off and {:+.0f} high is no hop", hop.what, away, rise) : std::string("nothing to hop on to"));
            }
            if (pressed) {
                /// @note Her hands' way on against her feet's, by the one score: up on a top where she gets onto it, else to hang from its lip.
                ch::rail::Leap hold;
                float          score = 0.0f, stick = 0.0f;
                bool           pushing = false;
                ch::rail::Stick(pushing, stick);
                /// @note The graph's answer, where it has one: it knows what a place leads to, and has the same list wherever she stands. The other's is for
                ///       what is not in the graph, and for the hop along a beam.
                const bool handsWin = ch::hang::Offer(hull, pushing ? stick : actor->GetAngleZ(), speed, hold, score);
                if (bound && LogBudget())
                    LOG_INFO("parkour: bound - feet {} ({:.2f}, {:.0f} away), the graph's way {} ({:.2f}, {}): {}", goes ? leap.what : "none", goes ? leap.score : 0.0f,
                             goes ? std::hypot(leap.x - hull.cx * kGameUnitsPerHavok, leap.y - hull.cy * kGameUnitsPerHavok) : 0.0f, handsWin ? hold.what : "none", handsWin ? score : 0.0f,
                             handsWin && hold.hold ? "hands" : "feet", handsWin ? "the graph's" : goes ? "feet" : "nothing");
                if (handsWin) leap = hold, goes = true;
            }
            if (goes) {
                /// @brief Off something she only came up on she does not stop to gather.
                /// @note Nor with a run behind her: each moment of it takes her nearer, and a leap reckoned from here comes out shorter and slower.
                constexpr float kOn = 0.12f, kRuns = 300.0f;
                const float     away  = std::hypot(leap.x - hull.cx * kGameUnitsPerHavok, leap.y - hull.cy * kGameUnitsPerHavok);
                const bool      runs  = leap.wall && away > leap.goAt + (std::max)(speed, 60.0f) * most;
                if (most <= kWindupDone && !runs) {
                    LeapNow(c, t, hull, fv, leap, dt, onward ? "on from it" : hops ? "a hop" : "pressed");
                    return true;
                }
                DropGather(c, t);
                /// @note To where she is near enough for a wall she runs on first, however long that is.
                const float still = leap.wall && !leap.here ? (std::max)(0.0f, away - leap.goAt) / (std::max)(speed, 60.0f) : 0.0f;
                t.gather = leap, t.gatherLeft = (std::max)(still, onward || hops || speed >= kRuns ? (std::min)(most, kOn) : most), t.gatherTook = 0.0f, t.gatherRuns = runs;
                if (runs) return wait();
                /// @note The jump start is played to push off by then (the node reads GroundNote::jumpIn), from this first step of it.
                t.launchIn = t.gatherLeft, t.launchVz = leap.vz / kGameUnitsPerHavok;
                ch::takeoff::Begin();
                ch::rail::Gathering(true);
                return wait();
            }
            if (!ch::rail::TakeStep(hull, speed, c.m_stepHeight * kGameUnitsPerHavok, leap)) return false;
            LeapNow(c, t, hull, fv, leap, dt, "the stick held at it");
            return true;
        }

        namespace lc = hky::locomotion;

        /// @brief Which plain walking step CbSimulate took (none: parkour, a charge, a rail, a hang, a travel).
        enum class Plain : std::uint8_t { None, Ground, Jump, Launch, Left, WalkedOff, Landed, Air };

        const char* Name(Plain p)
        {
            constexpr const char* kNames[] = { "-", "ground", "jump", "launch", "left", "walked off", "landed", "air" };
            return kNames[static_cast<int>(p)];
        }

        /// @brief The shadow check of the walk (walk-body.md): on each plain walking step of the player's, HKY's StepWalk runs
        ///        from a copy of this step's Track, on the same verdict, and what it makes is compared with what these ground
        ///        states made. An experiment in the debug list: it goes when it has read 0 over a round of play, and these
        ///        states' own walk with it, the game then calling StepWalk.
        /// @note  The player only: an NPC's ground step follows its path (travel::Pursue) on a speed read after TakeBody.
        /// @note  Read live: the entry is read again whenever the debug page saves a value (core::debug::Generation), so
        ///        ticking the box starts and stops the check. Each run counts afresh; its stop logs its counts.
        struct ShadowRun {
            std::mutex                 lock;
            std::atomic<std::uint64_t> generation{ ~std::uint64_t{} };
            std::atomic<bool>          on{ false };
            std::atomic<std::uint64_t> steps{ 0 }, misses{ 0 };
        };

        ShadowRun g_shadow;

        bool WalkShadowOn()
        {
            const std::uint64_t generation = core::debug::Generation();
            if (g_shadow.generation.load(std::memory_order_acquire) == generation) return g_shadow.on.load(std::memory_order_relaxed);
            std::scoped_lock guard(g_shadow.lock);
            if (g_shadow.generation.load(std::memory_order_relaxed) != generation) {
                const bool on  = core::debug::On("walk_shadow");
                const bool was = g_shadow.on.exchange(on, std::memory_order_relaxed);
                if (on && !was) {
                    g_shadow.steps.store(0, std::memory_order_relaxed);
                    g_shadow.misses.store(0, std::memory_order_relaxed);
                    LOG_INFO("walk shadow: started, comparing the player's plain walking steps with HKY's StepWalk");
                } else if (was && !on) {
                    LOG_INFO("walk shadow: stopped, {} plain steps compared, {} differed", g_shadow.steps.load(std::memory_order_relaxed),
                             g_shadow.misses.load(std::memory_order_relaxed));
                }
                g_shadow.generation.store(generation, std::memory_order_release);
            }
            return g_shadow.on.load(std::memory_order_relaxed);
        }

        hky::physics::Vec3 Vec(const ::hkVector4& v) { return { v(0), v(1), v(2) }; }

        /// @brief A walk's memory as these ground states hold it now. `pogoApplied` is the correction last step's velocity
        ///        carries, as it was before this step took it out.
        lc::WalkMemory MemoryOf(const ::bhkCharacterController& c, const Track& t, float pogoApplied)
        {
            lc::WalkMemory m;
            m.grounded    = t.mode == Mode::Grounded;
            m.walkedOff   = t.entry == AirEntry::WalkedOff && !(c.m_flags & ch::kJumping);
            m.airTime     = t.airTime;
            m.spring      = t.springInit;
            m.vx = t.vx, m.vy = t.vy, m.ax = t.ax, m.ay = t.ay;
            m.toldX = t.toldX, m.toldY = t.toldY;
            m.laidOn      = t.laidOn;
            m.grip        = t.grip;
            m.sliding     = t.sliding;
            m.pogoRate    = t.pogoRate;
            m.pogoApplied = pogoApplied;
            m.ground      = t.ground;
            /// @note As RaiseFallApex reads it: a fall start written outside CB is adopted.
            m.apex = t.fallOwned && c.m_fallStartHeight == t.fallWritten ? t.fallApex : c.m_fallStartHeight;
            return m;
        }

        lc::WalkRules RulesOf(const ::bhkCharacterController& c)
        {
            lc::WalkRules r;
            r.stepHeight = c.m_stepHeight;
            r.walkableZ  = ch::WalkableZ(c);
            r.jumpHeight = c.m_jumpHeight;
            static const float falling = IniFloat("fInAirFallingCharGravityMult:HAVOK", 1.35f);
            r.fallingGravity = falling;
            r.airControl     = 0.0f;
            if (c.m_acrobatics > 0.0f) {
                static const float base = GmstFloat("fJumpMoveBase", 0.0f);
                static const float mult = GmstFloat("fJumpMoveMult", 0.0f);
                r.airControl = (c.m_flags & kChaseOrRagdoll) ? 1.0f : c.m_acrobatics * mult + base;
            }
            r.coyoteTime     = kCoyoteTime;
            r.gripFade       = kGripFade;
            r.enterGap       = ch::FloorTunables{}.footTolerance;
            r.maxRise        = kStickMaxRise;
            r.characterLayer = ch::kCharControllerLayer;
            r.steep          = lc::SteepFace::Grip;
            return r;
        }

        /// @brief One step's shadow, taken before the ground states act.
        struct Shadow {
            lc::WalkMemory memory;
            lc::WalkRules  rules;
            lc::WalkAsk    ask;
            lc::WalkSense  sense;
            bool           rail = false;
        };

        bool Differs(float live, float walk) { return !(std::fabs(live - walk) <= 1.0e-5f * (std::max)(1.0f, std::fabs(live))); }

        /// @brief Runs StepWalk on the shadow and compares it with what this step's ground states left.
        void CompareShadow(const ::bhkCharacterController& c, const Track& t, Shadow& s, Plain plain, int want)
        {
            s.ask.jump   = plain == Plain::Jump;
            s.ask.launch = plain == Plain::Launch;
            s.ask.leave  = plain == Plain::Left;
            s.ask.land   = want == ::HK_CHARACTER_ON_GROUND;
            const lc::WalkStep out = lc::StepWalk(s.memory, s.rules, s.ask, s.sense);
            const ::hkVector4& v   = c.m_outVelocity;
            std::string        why;
            const auto field = [&](const char* name, float live, float walk) {
                if (Differs(live, walk)) why += std::format(" {} {:.6f}/{:.6f}", name, live, walk);
            };
            field("vx", v(0), out.velocity.x);
            field("vy", v(1), out.velocity.y);
            field("vz", v(2), out.velocity.z);
            if ((t.mode == Mode::Grounded) != s.memory.grounded) why += std::format(" grounded {}/{}", t.mode == Mode::Grounded, s.memory.grounded);
            if (t.sliding != s.memory.sliding) why += std::format(" sliding {}/{}", t.sliding, s.memory.sliding);
            field("springX", t.vx, s.memory.vx);
            field("springY", t.vy, s.memory.vy);
            field("grip", t.grip, s.memory.grip);
            field("pogo", t.pogoApplied, s.memory.pogoApplied);
            field("pogoRate", t.pogoRate, s.memory.pogoRate);
            field("airTime", t.airTime, s.memory.airTime);
            /// @note Only an air step reckons the fall: on the ground the live apex may still wait to adopt an outside write.
            if (out.airStep) field("apex", t.fallApex, s.memory.apex);
            /// @note A step shadowed before the box was cleared is not counted after the stop logged the run's counts.
            if (!g_shadow.on.load(std::memory_order_relaxed)) return;
            const std::uint64_t n      = g_shadow.steps.fetch_add(1, std::memory_order_relaxed) + 1;
            std::uint64_t       misses = g_shadow.misses.load(std::memory_order_relaxed);
            if (!why.empty()) {
                misses = g_shadow.misses.fetch_add(1, std::memory_order_relaxed) + 1;
                if (misses <= 20) LOG_WARN("walk shadow: step {} ({}, {}) differs:{}", n, Name(plain), lc::Name(out.event), why);
            }
            if ((n & (n - 1)) == 0) LOG_INFO("walk shadow: {} plain steps compared, {} differ", n, misses);
        }

        /// @brief CB's Simulate for the player in OnGround / Jumping / InAir.
        /// @note Contract outputs each step: m_outVelocity (Havok units, what the proxy integrates), the committed
        ///       state, kCanJump, kJumping, the support body when Grounded, the fall data (m_fallStartHeight,
        ///       m_fallTime, kHitFlags on landing).
        /// @warning kCanJump is written here, but the proxy's constraints callback during the integrate (Unk_0B) may
        ///          OR it in again for a supported, unchanged state; it never clears it.
        void CbSimulate(int id, ::bhkCharacterController& c)
        {
            Track&      t   = TrackFor(&c);
            const float dt  = c.m_stepInfo.m_deltaTime;
            if (ch::IsPlayer(&c)) JumpInput::Get().EnsureRegistered();
            const int   cur = static_cast<int>(c.m_context.getState());
            const int   previousState = t.init ? t.lastState : -1;

            const ::hkVector4 velocityIn = c.m_outVelocity;
            const float       pogoIn     = t.init && t.lastState == cur ? t.pogoApplied : 0.0f;
            /// @note The pogo's correction rate moved the feet last step and stops there: the velocity this step reads
            ///       is the body's own (Box3D's relax pass), so a stair never reads as a launch.
            if (t.init && t.lastState == cur && t.pogoApplied != 0.0f) c.m_outVelocity(2) -= t.pogoApplied;
            t.pogoApplied = 0.0f;

            if (!t.init || t.lastState != cur) {
                const Mode before = t.mode;
                t.mode       = cur == ::HK_CHARACTER_IN_AIR ? Mode::Airborne : Mode::Grounded;
                t.entry      = t.mode == Mode::Airborne ? AirEntry::Launched : AirEntry::None;
                t.springInit = false;
                t.sliding    = false;
                t.leaping    = t.leapHold = t.hanging = false;
                if (ch::IsPlayer(&c)) ch::rail::Leave("the engine took her", 0.0f), ch::hang::Leave("the engine took her"), ch::through::Leave("the engine took her");
                if (ch::IsPlayer(&c) && ch::moves::New()) ch::moves::Lose("the engine took her");
                if (t.windup >= 0.0f && ch::IsPlayer(&c)) ch::takeoff::End();
                DropGather(c, t);
                CancelCharge(t, "vanilla state resync");
                t.chargeLaunch = false;
                t.chargeApex   = false;
                t.windup     = -1.0f;
                if (t.route.launch.waiting >= 0.0f && ch::IsPlayer(&c)) ch::takeoff::End();
                t.route      = {};
                t.launchIn   = -1.0f;
                t.airTime    = 0.0f;
                t.pogoRate   = 0.0f;
                t.pogoHeld   = false;
                t.fallOwned  = false;
                t.ground     = {};
                t.ground.rising = t.mode == Mode::Airborne;
                if (LogBudget())
                    LOG_INFO("ground states: resync to vanilla state {} ({} -> {}{})", cur, Name(before), Name(t.mode), t.init ? "" : ", first step");
                t.init = true;
            }

            if (float forgive = 0.0f; TakeRebaseRequest(&c, forgive)) {
                if (t.mode == Mode::Airborne) RebaseFall(c, t, HeightGame(c), forgive, "requested");
                else if (LogBudget()) LOG_INFO("fall start: dropped a re-base request in {}", Name(t.mode));
            }

            int want = static_cast<int>(c.m_wantState);
            if (want == cur) want = ::HK_CHARACTER_MAX_STATE_ID;

            /// @note G2: states CB does not run are honoured at once and simulated by vanilla this step.
            if (want == ::HK_CHARACTER_CLIMBING || want == ::HK_CHARACTER_FLYING
                || (want >= ::HK_CHARACTER_USER_STATE_0 && want < ::HK_CHARACTER_MAX_STATE_ID)) {
                if (LogBudget()) LOG_INFO("ground states: {} -> vanilla state {} (requested)", Name(t.mode), want);
                /// @note Nothing of ours runs in those states (water, flying), and the resync comes only once she is out: a move or a ride
                ///       ends here, or her heading and hands stay on the hold while she swims (the review).
                if (ch::IsPlayer(&c)) {
                    if (ch::moves::New() && ch::moves::On()) ch::moves::Lose("a vanilla state");
                    if (ch::dragon::On()) ch::dragon::Lose(c, "a vanilla state");
                }
                if (t.mode == Mode::Airborne) c.m_fallTime = 0.0f;
                Commit(c, static_cast<::hkpCharacterStateType>(want));
                t.lastState = want;
                t.init      = false;
                if (want != ::HK_CHARACTER_FLYING) RunCurrentVanilla(c);
                return;
            }

            ch::Hull hull = ch::GetHull(c);
            /// @note Every step CB runs claims the floating shape (or a step's integrate lowers it), in the air as well:
            ///       the shape floats through a jump, so landing needs no re-raise.
            const bool pogo = ch::PogoOn() && hull.valid;
            if (pogo && ch::RaiseLift(c, hull) != hull.lift) hull = ch::GetHull(c);
            ch::FloorVerdict fv = hull.valid ? ch::QueryFloor(kFloorTag, c, hull) : ch::FloorVerdict{};
            /// @note On a rail the rail is the floor where the rays slip past it.
            if (fv.ground == ch::Ground::Airborne && ch::IsPlayer(&c)) {
                /// @note A thin top the rays miss: the new parkour's beam gives the floor (beams.md), in the air too, before MovesStep reads it,
                ///       so coming down from a hop onto a top a few units wide finds it. It answers in the air only coming down onto a thin top.
                ///       A grounded verdict as she rises off it is not landed on (DecideGround's rise). Else the rail's, on the ground only.
                /// @note In the air only while she isn't rising: just after a Jump off a beam moves still has it, and she'd count as landed at
                ///       once. moves holds the same check (the review).
                if (ch::moves::New()) {
                    if (hull.valid && (t.mode != Mode::Airborne || c.m_outVelocity(2) <= 0.0f)) ch::moves::BeamStand(hull, fv);
                } else if (t.mode != Mode::Airborne)
                    ch::rail::Stand(hull, fv);
            }
            const float        vz   = c.m_outVelocity(2);
            if (fv.ground != t.lastVerdict) {
                if (LogBudget())
                    LOG_INFO("ground states: verdict {} -> {} in {} (support {}/{} stickable {} stickDz {:.3f} n.z {:.3f} vz {:.2f})", ch::Name(t.lastVerdict),
                             ch::Name(fv.ground), Name(t.mode), fv.supportHits, fv.walkableHits, fv.stickable, fv.stickDz, fv.groundNz, vz);
                t.lastVerdict = fv.ground;
            }

            if (ch::IsPlayer(&c)) {
                const ::hkVector4 surf  = c.m_surfaceInfo.m_surfaceVelocity;
                const float       gx = (c.m_outVelocity(0) - surf(0)) * kGameUnitsPerHavok, gy = (c.m_outVelocity(1) - surf(1)) * kGameUnitsPerHavok;
                float             stick = 0.0f;
                bool              pushing = false;
                /// @note The stick as held, before anything steers it (CharStick.h), whichever parkour is on: the rail's own copy froze once the
                ///       new parkour stopped asking the rail.
                pushing = ch::stick::Held(stick);
                /// @note Led to an item, the stick is not hers: nothing is vaulted or leapt on the way for having been pointed at.
                if (ch::itemreach::Leads()) pushing = false;
                ch::intent::Note(pushing, stick, gx, gy);
                if (ch::rail::On() && !ch::moves::New()) ch::stride::Going(hull, gx, gy, pushing, stick, c.m_stepHeight * kGameUnitsPerHavok);
            }
            /// @note The walk assumes the pogo, which every ground state runs on a valid hull.
            const bool shadowed = WalkShadowOn() && pogo && ch::IsPlayer(&c);
            Shadow     shadow;
            Plain      plain = Plain::None;
            if (shadowed) {
                shadow.memory = MemoryOf(c, t, pogoIn);
                shadow.rules  = RulesOf(c);
                float dx = 0.0f, dy = 0.0f, gx, gy, gz;
                DesiredHorizontal(c, dx, dy);
                WorldGravity(c, gx, gy, gz);
                shadow.ask.want         = { dx, dy, 0.0f };
                shadow.ask.gravity      = { gx, gy, gz };
                shadow.ask.gravityScale = c.m_gravity;
                shadow.ask.dt           = dt;
                shadow.ask.feetUp       = HeightGame(c);
                shadow.ask.mayLand      = t.overFor <= 0.0f;
                ::hkVector4 body;
                c.GetLinearVelocityImpl(body);
                shadow.sense = { ch::SdkVerdict(fv), Vec(velocityIn), Vec(body), Vec(c.m_surfaceInfo.m_surfaceVelocity) };
                shadow.rail  = ch::rail::Riding();
            }
            if (hull.valid && ch::IsPlayer(&c) && (ThroughStep(c, t, hull, fv, dt) || HangStep(c, t, hull, fv, dt))) {
            } else if (hull.valid && ch::IsManagedNpc(&c) && TravelStep(c, t, hull, fv, dt)) {
            } else if (id == ::HK_CHARACTER_JUMPING || cur == ::HK_CHARACTER_JUMPING) {
                /// @note A Jumping state some vanilla state committed (Swimming's jump out of the water): launch.
                Launch(c, t, previousState == ::HK_CHARACTER_USER_STATE_0 ? AirEntry::OutOfWater : AirEntry::Jumped, fv, dt);
                plain = Plain::Launch;
            } else if (t.mode != Mode::Airborne) {
                bool grounded = true, left = false;
                if (want == ::HK_CHARACTER_IN_AIR) {
                    EnterAirborne(c, t, AirEntry::Launched, fv, vz);
                    grounded = false;
                    plain    = Plain::Left;
                } else if (!DecideGround(c, t, fv, vz, dt).grounded) {
                    /// @note Off what she stood on while she wound up: she leaps from here, as a jump does in its coyote time.
                    if (t.gather && hull.valid && ch::IsPlayer(&c)) {
                        ch::hang::Reaim(hull, std::hypot(t.vx, t.vy) * kGameUnitsPerHavok, *t.gather);
                        LeapNow(c, t, hull, fv, *t.gather, dt, "walked off, winding up");
                        left = true;
                    } else {
                        EnterAirborne(c, t, AirEntry::WalkedOff, fv, vz), plain = Plain::WalkedOff;
                        /// @note Jump pressed on the very step she walks off counts, as it does in the coyote time just after.
                        if (want == ::HK_CHARACTER_JUMPING && !t.charging && t.route.launch.waiting < 0.0f) {
                            if (LogBudget()) LOG_INFO("ground states: jump on the step she walked off - a coyote jump");
                            Launch(c, t, AirEntry::Jumped, fv, dt);
                            plain = Plain::Jump, left = true;
                        }
                    }
                    grounded = false;
                } else if (fv.ground != ch::Ground::Airborne) {
                    /// @note Any ground under the feet keeps the character Grounded; how much it holds them up is the
                    ///       verdict's support, which GroundStep reads.
                    t.riding = false;
                } else {
                    /// @note G4/M8: walked off support, ground within the probe: stick to it, however the solver pushes
                    ///       the hull up off it. Under the pogo the spring rides the feet down to it instead of a snap.
                    if ((!pogo || !t.riding) && LogBudget())
                        LOG_INFO("ground states: {} {:.3f} down in {} (vz {:.2f}, {:.2f} off the slope)", pogo ? "ride" : "stick", fv.stickDz,
                                 Name(t.mode), vz, RiseOffGround(t.lastGround, c.m_outVelocity(0), c.m_outVelocity(1), vz));
                    if (!pogo) Stick(c, fv.stickDz);
                    t.riding = pogo;
                    t.mode   = Mode::Grounded;
                }

                if (grounded) {
                    if (fv.ground == ch::Ground::Grounded) t.lastGround = fv;
                    const bool player = ch::IsPlayer(&c);
                    WaitForCharge(c, t, dt);
                    /// @note A charge holds the character still and takes no jump request until its release launches.
                    if (t.charging && StepCharge(t, dt)) {
                        ChargeLaunch(c, t, fv, dt);
                    } else if (t.charging) {
                        if (ch::Supported(fv)) SetSupportFrom(c, fv);
                        GroundStep(c, t, fv, dt, true);
                    } else if (player && Parkour(c, t, hull, fv, want, dt)) {
                    } else if (player && ch::launch::On() && hull.valid && !ch::moves::New() && !ch::rail::Riding() && SolvedLaunch(c, t, hull, fv, want, dt)) {
                    } else {
                        if (want == ::HK_CHARACTER_JUMPING && t.windup < 0.0f && t.route.launch.waiting < 0.0f) {
                            t.windup = JumpWindup(player);
                            if (player && t.windup > kWindupDone) ch::takeoff::Begin();
                            if (LogBudget()) LOG_INFO("ground states: jump requested - winding up {:.3f} s at most", t.windup);
                        }
                        const bool tookOff = player && t.windup > kWindupDone && ch::takeoff::IsReady();
                        if (tookOff && LogBudget()) LOG_INFO("ground states: the jump start took off - launching with {:.3f} s of wind-up left", t.windup);
                        if (t.windup >= 0.0f && (t.windup <= kWindupDone || tookOff)) {
                            Launch(c, t, AirEntry::Jumped, fv, dt);
                            plain = Plain::Jump;
                        } else {
                            if (ch::Supported(fv)) SetSupportFrom(c, fv);
                            GroundStep(c, t, fv, dt);
                            plain = Plain::Ground;
                            if (t.windup >= 0.0f) t.windup = (std::max)(0.0f, t.windup - dt);
                        }
                    }
                } else if (!left) {
                    AirStep(c, t, dt, true);
                }
            } else {
                const bool coyote = t.entry == AirEntry::WalkedOff && t.airTime <= kCoyoteTime && !(c.m_flags & ch::kJumping);
                const hky::locomotion::GroundDecision land = DecideGround(c, t, fv, vz, dt);
                if (land.grounded && t.overFor <= 0.0f) {
                    /// @note G3: lands with the floor within the foot tolerance unless a launch still rises off it, or held
                    ///       up within the step height (a hull caught on an edge); steep ground lands too, and slides.
                    if (fv.supportHits == 0 && !pogo) Stick(c, fv.stickDz);
                    EnterGrounded(c, t, Mode::Grounded, hky::locomotion::Name(land.change), fv, vz);
                    /// @note At once, not at the next reading: a run carries her off a fence's top in three steps.
                    if (ch::IsPlayer(&c) && !ch::moves::New()) {
                        ch::spots::Landed(hull, t.leapAimed);
                        if (const auto actor = ch::ManagedActor(c)) ch::rail::Enter(hull, actor->GetAngleZ(), true);
                    }
                    if (ChargeOnLanding(c) > 0) t.chargeHold = 0.0f;
                    if (ch::Supported(fv)) SetSupportFrom(c, fv);
                    if (!t.charging) plain = Plain::Landed;
                    GroundStep(c, t, fv, dt, t.charging);
                } else if (want == ::HK_CHARACTER_ON_GROUND && (fv.supportHits > 0 || fv.stickable)) {
                    /// @note G2: a forced OnGround only onto support within probe depth.
                    if (fv.supportHits == 0 && !pogo) Stick(c, fv.stickDz);
                    EnterGrounded(c, t, Mode::Grounded, "forced", fv, vz);
                    GroundStep(c, t, fv, dt);
                    plain = Plain::Landed;
                } else if ((want == ::HK_CHARACTER_JUMPING || t.windup >= 0.0f) && coyote) {
                    /// @note A wind-up the character walked off during launches at once, as a coyote jump.
                    if (LogBudget())
                        LOG_INFO("ground states: coyote jump {:.3f} s after walking off{}", t.airTime, t.windup >= 0.0f ? " (cut the wind-up short)" : "");
                    Launch(c, t, AirEntry::Jumped, fv, dt);
                    plain = Plain::Jump;
                } else {
                    if (want == ::HK_CHARACTER_ON_GROUND || want == ::HK_CHARACTER_JUMPING) {
                        if (LogBudget()) LOG_INFO("ground states: dropped request {} in Airborne ({})", want, Name(t.entry));
                    }
                    /// @note A leap steers her in the air (parkour): no plain step.
                    if (!t.leaping && !t.leapOver && t.wallIn < 0.0f) plain = Plain::Air;
                    AirStep(c, t, dt, true);
                    if (t.overFor <= 0.0f) ClampLanding(c, fv, dt);
                }
            }

            if (shadowed && plain != Plain::None && !shadow.rail && !ch::rail::Riding()) CompareShadow(c, t, shadow, plain, want);

            /// @note G2 contract: kCanJump from CB's rule (Grounded on walkable ground, or inside the coyote window).
            /// @note Walkable now, not the faded grip (Box3D's Jump needs onGround and walkable): steep ground never
            ///       lends a jump, or spamming it climbs a mountain face.
            const bool canJumpNow = (t.mode == Mode::Grounded && ch::Supported(fv))
                                 || (t.mode == Mode::Airborne && t.entry == AirEntry::WalkedOff && t.airTime <= kCoyoteTime
                                     && !(c.m_flags & ch::kJumping));
            if (canJumpNow) c.m_flags |= ch::kCanJump;
            else            c.m_flags &= ~ch::kCanJump;

            /// @note Grounded with no hits at the feet is the stick-to-floor case: it stands on the walkable floor it
            ///       was snapped to.
            ch::FloorVerdict decided = fv;
            if (t.mode == Mode::Airborne) {
                decided.ground  = ch::Ground::Airborne;
                decided.support = 0.0f;
            } else if (fv.ground == ch::Ground::Airborne) {
                decided.ground  = ch::Ground::Grounded;
                decided.support = 1.0f;
            }
            ch::PublishVerdict(c, decided);
            /// @note The floating shape touches no floor, so the proxy's own support check never finds one: under the
            ///       pogo kSupport is the decided verdict's, for every vanilla reader of it.
            if (pogo) {
                if (t.mode == Mode::Grounded && ch::Supported(decided)) c.m_flags |= ch::kSupport;
                else                                                    c.m_flags &= ~ch::kSupport;
            }
            /// @note Off the ground, or solved launches switched off: a press held for its takeoff is dropped.
            if (t.mode != Mode::Grounded || !ch::launch::On()) {
                if (t.route.launch.waiting >= 0.0f && ch::IsPlayer(&c)) ch::takeoff::End();
                t.route    = {};
                t.launchIn = -1.0f;
            }
            ch::GroundNote note;
            if (t.windup >= 0.0f && t.mode == Mode::Grounded) {
                note.jumpIn    = t.windup;
                note.jumpSpeed = LaunchSpeed(c);
            } else if (t.launchIn >= 0.0f && t.mode == Mode::Grounded) {
                note.jumpIn    = t.launchIn;
                note.jumpSpeed = t.launchVz;
            }
            if (t.mode == Mode::Grounded && t.pogoHeld) {
                note.pogo     = true;
                note.pogoRate = t.pogoApplied;
                note.pogoDz   = t.pogoDz;
            }
            if (hull.valid) t.momentum.Step({ hull.cx * kGameUnitsPerHavok, hull.cy * kGameUnitsPerHavok, hull.feetZ * kGameUnitsPerHavok }, dt);
            if (hull.valid) {
                const auto goes = t.momentum.Velocity();
                note.carries = true, note.inAir = t.mode != Mode::Grounded && !t.hanging && !(ch::IsPlayer(&c) && ch::moves::New() && ch::moves::On());
                note.goes    = { goes.x / kGameUnitsPerHavok, goes.y / kGameUnitsPerHavok, goes.z / kGameUnitsPerHavok };
            }
            ch::PublishGroundNote(c, note);
            if (ch::IsPlayer(&c) && ch::charge::On())
                ch::charge::Publish(t.charging ? t.chargeMeter : 0.0f, t.charging || t.chargeLaunch ? t.chargeWord : 0,
                                    t.charging || t.chargeLaunch ? t.chargeMax : 0, c.m_outVelocity(2) * kGameUnitsPerHavok,
                                    t.chargeApex, t.chargeLaunch ? t.toApex : 0.0f);
            if (ch::hud::On() && hull.valid && ch::IsControlled(&c)) PublishHud(c, t, hull, fv);
            t.lastState = static_cast<int>(c.m_context.getState());
        }

        /// @brief Whether CB's ground states run `controller` this step.
        bool CbRuns(::bhkCharacterController* controller)
        {
            if (!controller || !ch::IsManaged(*controller)) return false;
            /// @note The schema shim calls these through their pins; a runtime without one leaves the player to vanilla.
            static const bool pinned = eng::Available(eng::bhkWorld_GetGravity) && eng::Available(eng::hkpCharacterMovementUtil_CalculateMovement);
            if (!pinned) return false;
            if (controller->m_flags & kChaseOrRagdoll) {
                /// @note A ragdoll (knocked down, a death) on a dragon: she is off it now, not pulled back to it when she gets up.
                if (ch::IsPlayer(controller) && ch::dragon::On()) ch::dragon::Lose(*controller, "a ragdoll");
                if (ch::IsPlayer(controller) && ch::moves::New() && ch::moves::On()) ch::moves::Lose("a ragdoll");
                return false;
            }
            if (!controller->GetHavokWorld()) return false;
            /// @note On a dragon (CharDragon.h) she is ours, whatever the graph plays: the climb's clips, or Whirlwind Sprint's dash that pulls her on.
            if (ch::IsPlayer(controller) && ch::dragon::On()) return true;
            /// @note On a move of the new parkour likewise: its clips may move her root, and the move says where she goes.
            if (ch::IsPlayer(controller) && ch::moves::New() && ch::moves::On()) return true;
            /// @note While the graph moves the player, vanilla's OnGround takes the velocity the graph's motion asks for as
            ///       the step's; the Grounded spring (locomotion::kGroundHalflife) would lag it.
            const auto  actor = ch::ManagedActor(*controller);
            const char* flag  = actor ? ch::GraphMovesActor(actor.get()) : "";
            static std::atomic<const char*> lastFlag{ "" };
            if (!ch::IsManagedNpc(controller) && std::strcmp(lastFlag.exchange(flag, std::memory_order_relaxed), flag) != 0 && LogBudget())
                LOG_INFO("ground states: {}", *flag ? std::format("the graph moves the {} ({}) - vanilla's states run", ch::IsPlayer(controller) ? "player" : "ridden horse", flag)
                                                    : std::format("the graph hands the {} back", ch::IsPlayer(controller) ? "player" : "ridden horse"));
            return *flag == 0;
        }

        template <int Id>
        void WrapperSimulate(const void* /*self*/, ::bhkCharacterController* controller)
        {
            const Wrapper& w = g_wrappers[Id];
            if (ch::IsPlayer(controller)) {
                const std::uint64_t n = g_playerCalls[Id].fetch_add(1, std::memory_order_relaxed) + 1;
                if ((n & (n - 1)) == 0) LOG_INFO("state wrapper: player Simulate in state {} ran {} times through CB", Id, n);
                const int previous = g_lastPlayerState.exchange(Id, std::memory_order_relaxed);
                if (previous != Id) LOG_INFO("state wrapper: player state {} -> {}", previous, Id);
            }
            if (CbRuns(controller)) return CbSimulate(Id, *controller);
            if (ch::IsPlayer(controller) || ch::IsRiddenHorse(controller) || ch::WasManagedNpc(controller)) {
                /// @note The player (or the ridden horse, or an NPC) left CB's states for a step (chase/ragdoll, the graph moving it);
                ///       the next CB step resyncs.
                std::scoped_lock lock(g_trackLock);
                auto it = g_tracks.find(static_cast<const void*>(controller));
                if (it != g_tracks.end()) it->second.init = false;
            }
            w.vanillaSimulate(w.vanilla, controller);
        }

        constexpr std::array<SimulateFn, kWrapped> kWrapperSimulate = { &WrapperSimulate<0>, &WrapperSimulate<1>, &WrapperSimulate<2> };

        /// @pre `vanilla` is the manager's registered state for `id` (0 to 2).
        void Build(int id, const void* vanilla)
        {
            Wrapper& w = g_wrappers[id];
            const auto* vanillaTable = *static_cast<const void* const* const*>(vanilla);
            std::memcpy(w.bytes, vanilla, kStateSize[id]);
            for (int s = -1; s < kSlots; s++) w.vtable[s + 1] = vanillaTable[s];
            w.vanillaSimulate           = reinterpret_cast<SimulateFn>(vanillaTable[kSimulateSlot]);
            w.vtable[kSimulateSlot + 1] = reinterpret_cast<const void*>(kWrapperSimulate[id]);
            const void* table = w.vtable.data() + 1;
            std::memcpy(w.bytes, &table, sizeof table);
            const std::uint16_t memSizeAndFlags = 0;
            const std::int16_t  referenceCount  = 0x4000;
            std::memcpy(w.bytes + 0x08, &memSizeAndFlags, sizeof memSizeAndFlags);
            std::memcpy(w.bytes + 0x0a, &referenceCount, sizeof referenceCount);
            w.vanilla = vanilla;
            w.ready.store(true, std::memory_order_release);
            LOG_INFO("state wrapper: state {} wraps vanilla {:#x} (vtable {:#x}, Simulate {:#x})", id, reinterpret_cast<std::uintptr_t>(vanilla),
                     reinterpret_cast<std::uintptr_t>(vanillaTable), reinterpret_cast<std::uintptr_t>(vanillaTable[kSimulateSlot]));
        }

        ::hkpCharacterState* OnGetState(GetState::Next next, const ::hkpCharacterStateManager* manager, ::hkpCharacterStateType type)
        {
            ::hkpCharacterState* vanilla = next(manager, type);
            const int id = static_cast<int>(type);
            if (!vanilla || id < 0 || id >= kWrapped) return vanilla;
            Wrapper& w = g_wrappers[id];
            if (!w.ready.load(std::memory_order_acquire) || w.vanilla != vanilla) {
                std::scoped_lock lock(g_buildLock);
                if (!w.ready.load(std::memory_order_relaxed)) Build(id, vanilla);
                else if (w.vanilla != vanilla) {
                    LOG_WARN("state wrapper: state {} changed under the wrapper ({:#x} -> {:#x}); passing vanilla through", id,
                             reinterpret_cast<std::uintptr_t>(w.vanilla), reinterpret_cast<std::uintptr_t>(vanilla));
                    return vanilla;
                }
            }
            return reinterpret_cast<::hkpCharacterState*>(w.bytes);
        }

        [[maybe_unused]] const bool s_subscribed =
            GetState::Subscribe(&OnGetState, platform::hooks::Priority::Normal, "CharStateWrapper");

    }  // namespace

    bool controller::fall::Rebase(const ::bhkCharacterController& ctrl, float forgive)
    {
        if (!controller::IsManaged(ctrl)) return false;
        forgive = std::clamp(forgive, 0.0f, kForgiveAll);
        std::scoped_lock lock(g_rebaseLock);
        auto [it, added] = g_rebaseRequests.try_emplace(static_cast<const void*>(&ctrl), forgive);
        if (!added) it->second = (std::max)(it->second, forgive);
        g_rebasePending.store(true, std::memory_order_release);
        return true;
    }

}  // namespace CB::feature
