#include "PCH.h"

#include "CharThrough.h"
#include "CharGraph.h"
#include "CharIntent.h"
#include "CharMotionMatching.h"
#include "CharNodes.h"
#include "CharRail.h"
#include "CharTravel.h"

#include <platform/profile/Hitch.h>
#include <core/debug/DebugFlags.h>
#include <core/debug/Settings.h>
#include <hky/locomotion/Through.h>

#include <platform/game/Movement.h>
#include <platform/hooks/Override.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <future>
#include <limits>
#include <mutex>

namespace CB::feature::controller::through {

    namespace {
        namespace ph   = hky::physics;
        namespace lc   = hky::locomotion;
        namespace game = CB::platform::game;
        using Frame    = platform::hooks::Override<&game::MovementControllerNPC_ComputeFrameMovement>;

        constexpr float k = ph::kHavokToGame;
        constexpr const char* kClip = "animations\\Parkour\\Through\\pencil_roll.hkx";
        /// @brief Her collision in there, and how fast she gets that small (units, units/s). The roll is 52 high at the most.
        constexpr float kRadius = 18.0f, kHeight = 54.0f, kRate = 900.0f;
        /// @brief Out of the far side the clip goes on while she falls, getting up (seconds).
        constexpr float kGetsUp = 0.18f;

        struct State {
            std::mutex                   lock;
            lc::ThroughClip              clip;
            std::future<lc::ThroughClip> reading;
            double                       readAt = -1.0e9, outAt = -1.0e9, since = 0.0;
            lc::Through                  way;
            bool                         goes = false;
            double                       triedAt = -1.0e9;   ///< the last one that was blocked
        };
        /// @note Never freed: a clip still being read at exit has somewhere to end.
        State& S()
        {
            static State* s = new State;
            return *s;
        }
        std::atomic<bool>  g_busy{ false };
        std::atomic<bool>& OnFlag()
        {
            static std::atomic<bool> on{ core::debug::FlagOn("char_through") };
            return on;
        }
        double   Now() { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
        ph::Vec3 Feet(const Hull& h) { return { h.cx * k, h.cy * k, h.feetZ * k }; }

        /// @pre The lock is held.
        void End(State& s, const char* why)
        {
            if (!s.goes) return;
            s.goes = false;
            g_busy.store(false, std::memory_order_release);
            LOG_INFO("through: {} after {:.2f} s", why, Now() - s.since);
        }

        /// @brief Reads the clip's root once, off the game's threads.
        /// @pre   The lock is held.
        void ReadClip(State& s)
        {
            if (s.clip.Valid()) return;
            if (s.reading.valid()) {
                if (s.reading.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return;
                s.clip = s.reading.get();
                if (s.clip.Valid()) LOG_INFO("through: the roll is {:.2f} s long, its edge {:.0f} ahead and {:.0f} up", s.clip.Length(), s.clip.edgeY, s.clip.edgeZ);
                return;
            }
            /// @note Before the load order is read there is none: asked for again a little later, not every frame.
            if (Now() - s.readAt < 5.0) return;
            s.readAt  = Now();
            s.reading = std::async(std::launch::async, [] {
                const HANDLE self = GetCurrentThread();
                const int    was  = GetThreadPriority(self);
                SetThreadPriority(self, THREAD_PRIORITY_BELOW_NORMAL);
                const ::CB::platform::profile::hitch::Busy hitchBusy("through: clip reading");
                lc::ThroughClip c;
                if (!motion::RootPathOf(kClip, c.root, c.dt, c.edgeY, c.edgeZ)) c = {};
                SetThreadPriority(self, was);
                return c;
            });
        }

        RE::Actor* PlayerOf(RE::MovementControllerNPC* controller)
        {
            auto* player = RE::PlayerCharacter::GetSingleton();
            if (!player) return nullptr;
            const auto& mc = player->GetActorRuntimeData().movementController;
            return mc && static_cast<void*>(mc.get()) == controller ? player : nullptr;
        }

        void OnFrame(Frame::Next next, RE::MovementControllerNPC* controller, float deltaTime, game::MovementFrame* out)
        {
            next(controller, deltaTime, out);
            RE::Actor* player = out ? PlayerOf(controller) : nullptr;
            if (!player || deltaTime <= 0.0f || !On()) return;
            static bool told = false, small_ = false;
            bool        plays = false, goes = false;
            float       at    = 0.0f;
            {
                State&           s = S();
                std::scoped_lock lock(s.lock);
                ReadClip(s);
                if (s.clip.Valid()) {
                    const float gone = static_cast<float>(Now() - s.outAt);
                    goes  = s.goes;
                    plays = goes || gone < kGetsUp;
                    at    = std::clamp((s.way.Time() + (goes ? 0.0f : gone)) / s.clip.Length(), 0.0f, 1.0f);
                }
            }
            if (plays) SetGraphFloat(player, "TR_ThroughTime", at);
            /// @note The shape's resting values belong to the graph: what it held before the roll is put back, and she grows to it as there is room (CharPogo).
            if (goes != small_) {
                static float radius = 0.0f, height = 0.0f, rate = 0.0f;
                small_ = goes;
                if (goes) GetGraphFloat(player, "CS_Radius", radius), GetGraphFloat(player, "CS_Height", height), GetGraphFloat(player, "CS_Rate", rate);
                SetGraphFloat(player, "CS_Rate", goes ? kRate : rate), SetGraphFloat(player, "CS_Radius", goes ? kRadius : radius), SetGraphFloat(player, "CS_Height", goes ? kHeight : height);
            }
            if (plays == told) return;
            const bool heard = platform::physics::GameGraph(player).SendEvent(plays ? "TR_Through" : "TR_HangEnd");
            /// @note Told again until it is: it comes right behind the sprint's stop, while the graph goes over from one entry of the locomotion to the next,
            ///       and nothing there heard it (2026-12-15: all seven rolls went unplayed).
            static int lines = 0, deaf = 0;
            deaf = heard ? 0 : deaf + 1;
            if (plays && !heard) {
                if (deaf == 1 && lines++ < 40) LOG_INFO("through: the graph does not hear yet that she rolls");
                return;
            }
            told = plays;
            if (lines++ < 40) LOG_INFO("through: the graph is told {}{}", plays ? "she rolls" : "it is over", heard ? "" : " - and did not take it");
        }
        [[maybe_unused]] const bool s_subscribed = Frame::Subscribe(&OnFrame, platform::hooks::Priority::Normal, "CharThrough");
    }

    bool On() { return OnFlag().load(std::memory_order_relaxed); }
    void SetOn(bool on)
    {
        if (OnFlag().exchange(on, std::memory_order_relaxed) == on) return;
        core::debug::SetValue("Character", "bThrough", on ? "true" : "false");
        LOG_INFO("config: going through openings is {}", on ? "on" : "off");
    }

    bool Offer(const Hull& hull, float heading, float speed)
    {
        /// @brief Slower than this she is not running at it; and not at once again at one that stopped her (units/s, seconds).
        constexpr float  kRuns  = 200.0f;
        constexpr double kAgain = 1.5;
        if (!On() || !hull.valid || speed < kRuns) return false;
        const auto known = nodes::Known();
        if (!known) return false;
        State&           s = S();
        std::scoped_lock lock(s.lock);
        if (!s.clip.Valid() || s.goes || Now() - s.triedAt < kAgain) return false;
        static thread_local std::vector<ph::Vec3> others;
        travel::Taken(move::kPlayerId, others);
        const ph::Vec3 feet = Feet(hull);
        const auto     open = lc::FindOpening(known->field, known->graph, feet, heading, lc::ThroughFrom(speed), others);
        if (!open) return false;
        /// @note Only what the stick has been held at a moment, straight in through it (the user's, 2026-12-21: at any gait, not the sprint state).
        if (!intent::Meant(std::atan2(-open->in.nx, -open->in.ny))) return false;
        s.way.Begin(*open, s.clip, feet, speed);
        s.goes = true, s.since = Now(), s.outAt = -1.0e9;
        g_busy.store(true, std::memory_order_release);
        LOG_INFO("through: at {:.0f}/s over the edge at ({:.0f}, {:.0f}, {:.0f}), {:.0f} up: {:.0f} through, {:.0f} of room over what lies {:.0f} high, {:.0f} down on the far side", speed,
                 open->in.at.x, open->in.at.y, open->in.at.z, open->in.drop, open->deep, open->room, open->rise, open->below);
        return true;
    }

    Does Step(const Hull& hull, float dt, ph::Vec3& velocity)
    {
        State&           s = S();
        std::scoped_lock lock(s.lock);
        velocity = {};
        if (!s.goes) return Does::Blocked;
        switch (s.way.Step(s.clip, Feet(hull), dt, velocity)) {
        case lc::Through::Does::Out:
            s.outAt = Now();
            End(s, "out of the far side");
            return Does::Out;
        case lc::Through::Does::Blocked: {
            const ph::Vec3 f = Feet(hull);
            LOG_INFO("through: something is in the way at ({:.0f}, {:.0f}, {:.0f}), {:.2f} into the roll", f.x, f.y, f.z, s.way.Time());
            s.triedAt = Now(), velocity = {};
            End(s, "stopped");
            return Does::Blocked;
        }
        default: return Does::Goes;
        }
    }

    bool Busy() { return g_busy.load(std::memory_order_acquire); }

    void Leave(const char* why)
    {
        if (!Busy()) return;
        State&           s = S();
        std::scoped_lock lock(s.lock);
        End(s, why);
    }

    void Steer(move::State& state, move::Input& in)
    {
        if (!Busy()) return;
        State&           s = S();
        std::scoped_lock lock(s.lock);
        if (!s.goes) return;
        const ph::Vec3 v = s.way.Leaves();
        state.vx = v.x, state.vy = v.y, state.desiredYaw = std::numeric_limits<float>::quiet_NaN();
        in.mode = move::Mode::Orient, in.haveStick = in.haveTarget = in.turnInPlace = in.carve = in.snap = false, in.stickRate = 0.0f;
    }

    void Face(move::State& state, float heading, float dt)
    {
        constexpr float kTurn = 12.0f;
        if (!Busy()) return;
        State&           s = S();
        std::scoped_lock lock(s.lock);
        if (!s.goes) return;
        state.yaw     = heading + std::clamp(lc::HeadingDelta(s.way.Heading(), heading), -kTurn * dt, kTurn * dt);
        state.yawRate = 0.0f;
    }

}  // namespace CB::feature::controller::through
