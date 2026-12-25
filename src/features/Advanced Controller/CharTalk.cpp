#include "PCH.h"

#include "CharTalk.h"

#include <core/debug/Settings.h>
#include <hky/locomotion/Footing.h>
#include <hky/locomotion/TalkFacing.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <mutex>
#include <unordered_map>

namespace CB::feature::controller::talk {

    namespace {

        namespace loco = hky::locomotion;

        /// @brief Seconds after its last word a talker stays turned: the pauses between a scene's lines are up to 2 s (its timers).
        constexpr double kPause = 3.0;
        /// @brief Seconds without a frame after which a talker's turn starts afresh: it stood, or the engine had it.
        constexpr double kStale = 0.5;
        /// @brief Seconds between the log's lines on one turned talker, and the most lines one game session logs.
        constexpr double kLogEvery = 1.0;
        constexpr int    kMaxLogs  = 400;

        struct Talker {
            loco::TalkFacing facing;
            double           spoke  = -1.0e9;   ///< when a line of its was last voiced
            double           at     = -1.0e9;   ///< its last frame here
            double           logged = -1.0e9;
            loco::TalkMode   mode   = loco::TalkMode::Way;
        };
        /// @note Each NPC's frame runs on one movement job at a time: the lock guards the table, not the entries (map nodes are
        ///       stable). An entry goes once its NPC has nobody to look at and faces its way.
        struct TalkerTable {
            std::mutex                             lock;
            std::unordered_map<RE::FormID, Talker> byActor;

            Talker* Find(RE::FormID id)
            {
                std::scoped_lock guard(lock);
                const auto       it = byActor.find(id);
                return it == byActor.end() ? nullptr : &it->second;
            }
            Talker& Of(RE::FormID id)
            {
                std::scoped_lock guard(lock);
                return byActor[id];
            }
            void Drop(RE::FormID id)
            {
                std::scoped_lock guard(lock);
                byActor.erase(id);
            }
        };
        TalkerTable      g_talkers;
        std::atomic<int> g_logs{ 0 };

        double Now() { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); }

        /// @brief Whom a running scene has `npc` look at; null outside one, or while the scene names nobody.
        /// @note  Actors only: a script may have a talker look at a mountain, and that is for the head alone.
        RE::NiPointer<RE::TESObjectREFR> SceneListenerOf(RE::Actor& npc)
        {
            const auto* process = npc.GetActorRuntimeData().currentProcess;
            const auto* high    = process ? process->high : nullptr;
            constexpr auto kScript = RE::HighProcessData::HEAD_TRACK_TYPES::kScript;
            if (!high || !high->headTracked[kScript]) return nullptr;
            const RE::BGSScene* const scene = npc.GetCurrentScene();
            if (!scene || !scene->isPlaying) return nullptr;
            RE::NiPointer<RE::TESObjectREFR> target = high->headTrackTarget[kScript].get();
            if (!target || target.get() == &npc || !target->Is(RE::FormType::ActorCharacter)) return nullptr;
            return target;
        }

        const char* NameOf(loco::TalkMode m)
        {
            constexpr const char* kNames[] = { "facing its way", "turned to its listener", "turning back", "standing" };
            return kNames[static_cast<int>(m) & 3];
        }

    }  // namespace

    std::optional<Turn> Turning(RE::Actor& npc, float heading, float vx, float vy, float dt)
    {
        const RE::FormID                       self     = npc.GetFormID();
        const RE::NiPointer<RE::TESObjectREFR> listener = SceneListenerOf(npc);
        Talker*                                talker   = listener ? &g_talkers.Of(self) : g_talkers.Find(self);
        if (!talker) return std::nullopt;

        const double now = Now();
        if (now - talker->at > kStale) talker->facing.Reset();
        talker->at        = now;
        const float voice = npc.GetActorRuntimeData().voiceTimer;
        if (voice > 0.0f) talker->spoke = now;

        const RE::NiPoint3    at = npc.GetPosition();
        loco::TalkFacingInput in;
        in.x = at.x, in.y = at.y, in.vx = vx, in.vy = vy;
        in.heading = heading;
        if (listener && now - talker->spoke < kPause) {
            RE::NiPoint3 lv;
            listener->GetLinearVelocity(lv);
            const RE::NiPoint3 there = listener->GetPosition();
            in.haveListener          = true;
            in.listenerX = there.x, in.listenerY = there.y, in.listenerVx = lv.x, in.listenerVy = lv.y;
        }
        const loco::TalkFacingResult r = talker->facing.Step(in, dt);

        /// @note The speed is logged beside the turn: whether the engine's path follower slows an NPC turned off its path shows here.
        static const bool logs = core::debug::On("logs.npc-talk");
        if (logs && (r.mode != talker->mode || (r.facing && now - talker->logged > kLogEvery)) &&
            g_logs.fetch_add(1, std::memory_order_relaxed) < kMaxLogs) {
            constexpr float kDegrees = 57.29578f;
            LOG_INFO("talk: {} ({:08X}) {}: listener {:08X} at {:.0f} off its way, body {:.0f} off it, speed {:.0f}, voice {:.1f}", npc.GetName(), self,
                     NameOf(r.mode), listener ? listener->GetFormID() : 0, r.gap * kDegrees,
                     loco::HeadingDelta(heading, std::atan2(vx, vy)) * kDegrees, std::hypot(vx, vy), voice);
            talker->logged = now;
        }
        talker->mode = r.mode;
        if (!r.facing) {
            if (!listener) g_talkers.Drop(self);
            return std::nullopt;
        }
        return Turn{ *r.facing, r.goal };
    }

    std::optional<float> Facing(RE::Actor& npc, float vx, float vy, float dt)
    {
        const std::optional<Turn> turn = Turning(npc, npc.GetHeading(false), vx, vy, dt);
        return turn ? std::optional<float>(turn->facing) : std::nullopt;
    }

}  // namespace CB::feature::controller::talk
