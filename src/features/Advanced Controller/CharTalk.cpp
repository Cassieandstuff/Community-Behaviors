#include "PCH.h"

#include "CharTalk.h"

#include <core/debug/Settings.h>
#include <hky/locomotion/TalkFacing.h>

#include <atomic>
#include <cmath>
#include <mutex>
#include <unordered_map>

namespace CB::feature::controller::talk {

    namespace {

        namespace loco = hky::locomotion;

        /// @brief What the game says about `npc`'s talk this frame.
        /// @note  Read from fields whose meaning while one walks is unproven (nav-ai N2a): the log is how it is learnt.
        struct Signals {
            bool       menu      = false;   ///< the dialogue menu is open and its speaker is this NPC
            bool       lastSpoke = false;   ///< the menu's last speaker: "used if the menu closed but the NPC is still talking"
            bool       toPC      = false;   ///< HighProcessData::talkingToPC
            RE::FormID headTrack = 0;       ///< the dialogue head-track target, when it is tracked
            RE::FormID item      = 0;       ///< Actor::dialogueItemTarget
            float      voice     = 0.0f;    ///< Actor::voiceTimer

            /// @note `item` alone is not talk: the game keeps the last line's target long after its voice ends (seen in game,
            ///       2026-12-21), so it counts only while voiced, which `voice` already covers.
            bool Any() const { return menu || lastSpoke || toPC || headTrack || voice > 0.0f; }
            bool operator==(const Signals& o) const
            {
                return menu == o.menu && lastSpoke == o.lastSpoke && toPC == o.toPC && headTrack == o.headTrack && item == o.item &&
                       (voice > 0.0f) == (o.voice > 0.0f);
            }
        };

        struct Talker {
            Signals         seen;
            RE::FormID      listener = 0;
            loco::TalkFacing facing;
        };
        /// @note Each NPC's frame runs on one movement job at a time: the lock guards the table, not the entries (map nodes are
        ///       stable). Pruned when an NPC has nothing to say, so it holds only those talking.
        struct TalkerTable {
            std::mutex                             lock;
            std::unordered_map<RE::FormID, Talker> byActor;
        };
        TalkerTable      g_talkers;
        std::atomic<int> g_logs{ 0 };
        /// @brief The most change lines one game session logs.
        constexpr int kMaxLogs = 400;
        /// @brief The references the signals name, held for this frame.
        struct Named {
            RE::NiPointer<RE::TESObjectREFR> headTrack, item;
        };

        RE::FormID IdOf(const RE::NiPointer<RE::TESObjectREFR>& ref) { return ref ? ref->GetFormID() : 0; }

        Signals Read(RE::Actor& npc, Named& named)
        {
            Signals s;
            if (auto* topics = RE::MenuTopicManager::GetSingleton()) {
                /// @note TESObjectREFR's handle, not Actor's ActorHandle: the menu keeps ObjectRefHandles.
                const RE::ObjectRefHandle self = static_cast<RE::TESObjectREFR&>(npc).GetHandle();
                s.menu      = topics->menuOpen && topics->speaker == self;
                s.lastSpoke = topics->lastSpeaker == self;
            }
            const auto& data = npc.GetActorRuntimeData();
            named.item       = data.dialogueItemTarget.get();
            s.item           = IdOf(named.item);
            s.voice          = data.voiceTimer;
            if (const auto* high = data.currentProcess ? data.currentProcess->high : nullptr) {
                constexpr auto kDialogue = RE::HighProcessData::HEAD_TRACK_TYPES::kDialogue;
                s.toPC                   = high->talkingToPC;
                if (high->headTracked[kDialogue]) {
                    named.headTrack = high->headTrackTarget[kDialogue].get();
                    s.headTrack     = IdOf(named.headTrack);
                }
            }
            return s;
        }

        /// @brief Whom the signals name as the listener, and which said so; null for none.
        /// @note  The head-track target first: it is the engine's own choice of whom a speaker looks at. The player when the
        ///        dialogue is with her. The dialogue item's target only while a line is being voiced, and the menu's last
        ///        speaker too: both may outlast the talk.
        RE::TESObjectREFR* ListenerOf(const Signals& s, const Named& named, const RE::Actor& self, const char*& why)
        {
            if (named.headTrack && named.headTrack.get() != &self) return why = "head track", named.headTrack.get();
            if (s.menu || s.toPC || (s.lastSpoke && s.voice > 0.0f)) return why = "the player's dialogue", RE::PlayerCharacter::GetSingleton();
            if (named.item && named.item.get() != &self && s.voice > 0.0f) return why = "the line's target", named.item.get();
            return why = "none", nullptr;
        }

    }  // namespace

    std::optional<float> Facing(RE::Actor& npc, float vx, float vy, float dt)
    {
        static const bool walkTalk = core::debug::FlagOn("char_npc_walk_talk");
        static const bool logs     = core::debug::FlagOn("char_npc_talk_log");
        if (!walkTalk && !logs) return std::nullopt;

        const RE::FormID self    = npc.GetFormID();
        Named            named;
        const Signals    signals = Read(npc, named);
        Talker*          talker  = nullptr;
        {
            std::scoped_lock guard(g_talkers.lock);
            if (!signals.Any()) {
                if (const auto it = g_talkers.byActor.find(self); it != g_talkers.byActor.end()) {
                    if (logs && g_logs.fetch_add(1, std::memory_order_relaxed) < kMaxLogs)
                        LOG_INFO("talk: {} ({:08X}) stopped talking, moving {:.0f}", npc.GetName(), self, std::hypot(vx, vy));
                    g_talkers.byActor.erase(it);
                }
                return std::nullopt;
            }
            talker = &g_talkers.byActor[self];
        }

        const char*              why      = "";
        RE::TESObjectREFR* const ref      = ListenerOf(signals, named, npc, why);
        const RE::FormID         listener = ref ? ref->GetFormID() : 0;
        if (listener != talker->listener) talker->facing.Reset();
        if (logs && !(signals == talker->seen) && g_logs.fetch_add(1, std::memory_order_relaxed) < kMaxLogs) {
            LOG_INFO("talk: {} ({:08X}) moving {:.0f}: menu {}, last speaker {}, to the player {}, head track {:08X}, line's target {:08X}, "
                     "voice {:.2f}; listener {:08X} by {}",
                     npc.GetName(), self, std::hypot(vx, vy), signals.menu, signals.lastSpoke, signals.toPC, signals.headTrack, signals.item,
                     signals.voice, listener, why);
        }
        talker->seen     = signals;
        talker->listener = listener;
        if (!walkTalk || !ref) return std::nullopt;

        RE::NiPoint3 lv;
        ref->GetLinearVelocity(lv);
        const RE::NiPoint3 at = npc.GetPosition(), there = ref->GetPosition();

        loco::TalkFacingInput in;
        in.x = at.x, in.y = at.y, in.vx = vx, in.vy = vy;
        in.listenerX = there.x, in.listenerY = there.y, in.listenerVx = lv.x, in.listenerVy = lv.y;
        const loco::TalkFacingResult r = talker->facing.Step(in, dt);
        return r.facing;
    }

}  // namespace CB::feature::controller::talk
