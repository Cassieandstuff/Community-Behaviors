#include "PCH.h"

#include "History.h"

#include "features/Advanced Controller/CharDragon.h"

#include <platform/hooks/VirtualSlot.h>
#include <platform/profile/Profile.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <format>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <unordered_map>
#include <vector>

/// @file
/// @brief Every actor's history behind History.h: the actor table, the graph-event hook, the hit sink and the moments'
///        edge watch.

namespace CB::feature::input {

    namespace {

        namespace hooks = platform::hooks;
        namespace loco  = hky::locomotion;

        const MomentId kLand        = RegisterMoment("Land");
        const MomentId kJump        = RegisterMoment("Jump");
        const MomentId kAttackStart = RegisterMoment("AttackStart");
        const MomentId kAttackEnd   = RegisterMoment("AttackEnd");
        const MomentId kBlock       = RegisterMoment("Block");
        const MomentId kStagger     = RegisterMoment("Stagger");
        const MomentId kHit         = RegisterMoment("Hit");
        const MomentId kHitConfirm  = RegisterMoment("HitConfirm");

        /// @brief The graph events recorded for every actor, each a moment of its own name: the swing, the hit frame
        ///        and the attack's end give an NPC's attacks with no input at all (vanilla-attacks.md).
        /// @note  A list in code for now; the plan's ini list waits for moments that register after static init.
        constexpr const char* kGraphEvents[] = { "weaponSwing", "weaponLeftSwing", "preHitFrame", "HitFrame",
                                                 "attackStop",  "bashRelease",     "PowerAttack_Start_end" };
        constexpr int         kGraphEventCount = static_cast<int>(std::size(kGraphEvents));

        const std::array<MomentId, kGraphEventCount> kGraphMoments = [] {
            std::array<MomentId, kGraphEventCount> ids{};
            for (int i = 0; i < kGraphEventCount; ++i) ids[i] = RegisterMoment(kGraphEvents[i]);
            return ids;
        }();

        /// @brief The moves a graph is asked for by an event sent to it (pose-node's event channels, the user's R1): each is recorded as Asked
        ///        under the moment of its own name when her graph takes the event. The node that answers records Taken itself.
        /// @note  The same names CharMotionMatching registers (kMoveEvents): registering a name again gives the same id.
        constexpr const char* kMoveEvents[]  = { "reach", "leap", "catch", "grab", "climb", "vault", "letGo", "through", "attack", "powerAttack" };
        constexpr int         kMoveEventCount = static_cast<int>(std::size(kMoveEvents));

        const std::array<MomentId, kMoveEventCount> kMoveMoments = [] {
            std::array<MomentId, kMoveEventCount> ids{};
            for (int i = 0; i < kMoveEventCount; ++i) ids[i] = RegisterMoment(kMoveEvents[i]);
            return ids;
        }();

        /// @brief Game seconds an ask waits for its Taken before it is recorded Expired: the node stops listening by then.
        constexpr double kAskWindow = 0.2;

        /// @brief Asks sent to one actor's graph in one frame, waiting for an answer. One question: a Taken of any of them settles all.
        struct Waiting {
            RE::FormID            actor = 0;
            double                time  = 0.0;
            std::uint64_t         frame = 0;
            std::vector<MomentId> kinds;   ///< in the order they were sent
        };
        std::mutex           g_waitLock;
        std::vector<Waiting> g_waiting;

        /// @brief Only a real fall lands (CharMotionMatching's kLandMinAir): a kerb or a stair touches down unmarked.
        constexpr float  kLandMinAir    = 0.3f;
        /// @brief Game seconds an unloaded actor's history is kept after its last entry.
        constexpr double kKeepUnloaded  = 10.0;
        constexpr double kPruneInterval = 2.0;
        constexpr double kRateInterval  = 1.0;

        struct Edges {
            bool  primed     = false;   ///< the first look only learns the state: an actor met mid-attack marks nothing
            bool  air        = false;
            float airFor     = 0.0f;
            bool  jumping    = false;
            bool  attacking  = false;
            bool  blocking   = false;
            bool  staggering = false;
        };

        struct Slot {
            std::mutex          lock;
            loco::ActionHistory history;
            double              lastRecord = 0.0;   ///< under `lock`
            Edges               edges;              ///< the main thread's
        };

        std::shared_mutex                                      g_tableLock;
        std::unordered_map<RE::FormID, std::shared_ptr<Slot>> g_table;
        std::atomic<bool>                                      g_fullLogged{ false };

        std::atomic<std::uint64_t> g_recorded{ 0 };
        std::atomic<float>         g_rate{ 0.0f };
        std::atomic<int>           g_actors{ 0 };
        /// @brief The player's edges: the player's history is the timeline's, not a slot.
        Edges                      g_playerEdges;

        bool IsPlayer(const RE::Actor* actor) { return actor == RE::PlayerCharacter::GetSingleton(); }

        std::shared_ptr<Slot> Find(RE::FormID id)
        {
            std::shared_lock lock(g_tableLock);
            const auto       it = g_table.find(id);
            return it == g_table.end() ? nullptr : it->second;
        }

        std::shared_ptr<Slot> FindOrAdd(RE::FormID id)
        {
            if (auto slot = Find(id)) return slot;
            std::unique_lock lock(g_tableLock);
            auto&            slot = g_table[id];
            if (!slot) {
                if (static_cast<int>(g_table.size()) > kMaxActors) {
                    g_table.erase(id);
                    if (!g_fullLogged.exchange(true)) LOG_WARN("action history: {} actors already kept; no more are recorded until some unload", kMaxActors);
                    return nullptr;
                }
                slot             = std::make_shared<Slot>();
                slot->lastRecord = GameClock();
            }
            return slot;
        }

        /// @brief The moment `tag` is recorded as, or kNoMoment.
        /// @note  By the string pool's entry, as the engine itself routes a graph event: one pointer compare per listed
        ///        name, nothing built per event (every footstep comes through here). The names are interned on first use;
        ///        the pool is up by the first graph event.
        MomentId GraphMomentOf(const RE::BSFixedString& tag)
        {
            static const std::array<RE::BSFixedString, kGraphEventCount> names = [] {
                std::array<RE::BSFixedString, kGraphEventCount> n;
                for (int i = 0; i < kGraphEventCount; ++i) n[i] = RE::BSFixedString(kGraphEvents[i]);
                return n;
            }();
            const char* data = tag.c_str();
            if (!data) return kNoMoment;
            for (int i = 0; i < kGraphEventCount; ++i)
                if (names[i].c_str() == data) return kGraphMoments[i];
            return kNoMoment;
        }

        using GraphEventSig = RE::BSEventNotifyControl(RE::BSTEventSink<RE::BSAnimationGraphEvent>*, const RE::BSAnimationGraphEvent*,
                                                       RE::BSTEventSource<RE::BSAnimationGraphEvent>*);

        /// @brief Actor::ProcessEvent(BSAnimationGraphEvent): every actor hears its own graph's events through its
        ///        TESObjectREFR sink (+0x30). Slot 1 after the destructor.
        /// @note  AE 1.6.1170: VTABLE_Character's third table (its locator's offset 0x30) and VTABLE_PlayerCharacter's
        ///        both hold 0x1406b2000 there, which passes this - 0x30 on as the actor and plays the footsteps.
        struct NpcGraphEventSlot {
            static constexpr const char* name = "Character::ProcessEvent(BSAnimationGraphEvent)";
            static REL::VariantID        Table() { return RE::VTABLE_Character[2]; }
            static std::size_t           Index() { return 1; }
        };
        struct PlayerGraphEventSlot {
            static constexpr const char* name = "PlayerCharacter::ProcessEvent(BSAnimationGraphEvent)";
            static REL::VariantID        Table() { return RE::VTABLE_PlayerCharacter[2]; }
            static std::size_t           Index() { return 1; }
        };
        using NpcGraphEvent    = hooks::VirtualSlot<NpcGraphEventSlot, GraphEventSig>;
        using PlayerGraphEvent = hooks::VirtualSlot<PlayerGraphEventSlot, GraphEventSig>;

        template <class Hook>
        RE::BSEventNotifyControl OnGraphEvent(typename Hook::Next next, RE::BSTEventSink<RE::BSAnimationGraphEvent>* sink,
                                              const RE::BSAnimationGraphEvent* e, RE::BSTEventSource<RE::BSAnimationGraphEvent>* source)
        {
            if (e && e->holder)
                if (const MomentId id = GraphMomentOf(e->tag); id != kNoMoment) RecordFor(e->holder->As<RE::Actor>(), id, loco::HistoryPhase::Event);
            return next(sink, e, source);
        }

        /// @brief The move `tag` asks for, or kNoMoment. By the string pool's entry, as GraphMomentOf.
        MomentId MoveMomentOf(const RE::BSFixedString& tag)
        {
            static const std::array<RE::BSFixedString, kMoveEventCount> names = [] {
                std::array<RE::BSFixedString, kMoveEventCount> n;
                for (int i = 0; i < kMoveEventCount; ++i) n[i] = RE::BSFixedString(kMoveEvents[i]);
                return n;
            }();
            const char* data = tag.c_str();
            if (!data) return kNoMoment;
            for (int i = 0; i < kMoveEventCount; ++i)
                if (names[i].c_str() == data) return kMoveMoments[i];
            return kNoMoment;
        }

        using SendSig = bool(RE::IAnimationGraphManagerHolder*, const RE::BSFixedString&);

        /// @brief IAnimationGraphManagerHolder::NotifyAnimationGraph, the one way an event is sent to an actor's graph from outside it
        ///        (CB's GameGraph, Papyrus, the engine). Slot 1 after the destructor.
        /// @note  CommonLib: TESObjectREFR's holder sits at +0x38, the fourth of the Character's and PlayerCharacter's tables
        ///        (the third is the graph-event sink at +0x30, above).
        struct NpcSendSlot {
            static constexpr const char* name = "Character::NotifyAnimationGraph";
            static REL::VariantID        Table() { return RE::VTABLE_Character[3]; }
            static std::size_t           Index() { return 1; }
        };
        struct PlayerSendSlot {
            static constexpr const char* name = "PlayerCharacter::NotifyAnimationGraph";
            static REL::VariantID        Table() { return RE::VTABLE_PlayerCharacter[3]; }
            static std::size_t           Index() { return 1; }
        };
        using NpcSend    = hooks::VirtualSlot<NpcSendSlot, SendSig>;
        using PlayerSend = hooks::VirtualSlot<PlayerSendSlot, SendSig>;

        /// @note Recorded whatever the send returns: it says whether a transition fired (hkbContext::m_eventTriggeredTransition), not whether
        ///       the graph heard it, and the pose search node hears through this history, not through a transition.
        /// @note An ask still waiting for the same actor is not recorded again: a sender that tries each frame (CharThrough) asks once, and
        ///       keeps the first ask's time, so it still expires after kAskWindow. The node reads the place live from its variable.
        template <class Hook>
        bool OnSend(typename Hook::Next next, RE::IAnimationGraphManagerHolder* holder, const RE::BSFixedString& name)
        {
            /// @note Whirlwind Sprint onto a dragon: the pull takes the dash's place (CharDragon.h). Answered as taken, so the idle tree
            ///       tries no other release idle.
            if (holder && reinterpret_cast<const RE::TESObjectREFR*>(reinterpret_cast<const char*>(holder) - 0x38)->IsPlayerRef() &&
                controller::dragon::TakesShout(name.c_str()))
                return true;
            const bool     heard = next(holder, name);
            const MomentId id    = holder ? MoveMomentOf(name) : kNoMoment;
            if (id == kNoMoment) return heard;
            const auto* ref   = reinterpret_cast<const RE::TESObjectREFR*>(reinterpret_cast<const char*>(holder) - 0x38);
            const auto* actor = ref->As<RE::Actor>();
            if (!actor) return heard;
            const RE::FormID    who   = actor->GetFormID();
            const std::uint64_t frame = GameFrame();
            {
                std::scoped_lock lock(g_waitLock);
                const bool       waits = std::any_of(g_waiting.begin(), g_waiting.end(), [&](const Waiting& w) {
                    return w.actor == who && std::find(w.kinds.begin(), w.kinds.end(), id) != w.kinds.end();
                });
                if (waits) return heard;
                const auto same = std::find_if(g_waiting.begin(), g_waiting.end(), [&](const Waiting& w) { return w.actor == who && w.frame == frame; });
                if (same == g_waiting.end()) g_waiting.push_back({ who, GameClock(), frame, { id } });
                else same->kinds.push_back(id);
            }
            RecordFor(actor, id, loco::HistoryPhase::Asked);
            return heard;
        }

        [[maybe_unused]] const bool s_npcSends    = NpcSend::Subscribe(&OnSend<NpcSend>, hooks::Priority::Normal, "Action history", "adv_input");
        [[maybe_unused]] const bool s_playerSends = PlayerSend::Subscribe(&OnSend<PlayerSend>, hooks::Priority::Normal, "Action history", "adv_input");

        /// @brief Settles the waiting asks: a Taken of any of a frame's asks since it was sent answers them all; past kAskWindow unanswered,
        ///        each is recorded Expired, in the order sent.
        /// @pre   Main thread.
        void ExpireAsks(double now)
        {
            std::vector<Waiting> due;
            {
                std::scoped_lock lock(g_waitLock);
                if (g_waiting.empty()) return;
                due.swap(g_waiting);
            }
            std::vector<Waiting> keep;
            for (Waiting& w : due) {
                const auto* actor = RE::TESForm::LookupByID<RE::Actor>(w.actor);
                if (!actor) continue;
                bool taken = false;
                ReadHistory(actor, [&](const loco::ActionHistory& h, double at) {
                    for (const MomentId k : w.kinds)
                        if (h.Since(k, loco::HistoryPhase::Taken, at, 1.0e9f) <= static_cast<float>(at - w.time) + 1.0e-4f) taken = true;
                });
                if (taken) continue;
                if (now - w.time < kAskWindow) {
                    keep.push_back(std::move(w));
                    continue;
                }
                for (const MomentId k : w.kinds) RecordFor(actor, k, loco::HistoryPhase::Expired, kWindowRanOut);
            }
            if (keep.empty()) return;
            std::scoped_lock lock(g_waitLock);
            g_waiting.insert(g_waiting.begin(), std::make_move_iterator(keep.begin()), std::make_move_iterator(keep.end()));
        }

        [[maybe_unused]] const bool s_npcEvents =
            NpcGraphEvent::Subscribe(&OnGraphEvent<NpcGraphEvent>, hooks::Priority::Normal, "Action history", "adv_input");
        [[maybe_unused]] const bool s_playerEvents =
            PlayerGraphEvent::Subscribe(&OnGraphEvent<PlayerGraphEvent>, hooks::Priority::Normal, "Action history", "adv_input");

        /// @brief Hit for the one hit, HitConfirm for the one who hit, any actor; the detail is the hit's flags.
        struct HitSink final : RE::BSTEventSink<RE::TESHitEvent> {
            RE::BSEventNotifyControl ProcessEvent(const RE::TESHitEvent* event, RE::BSTEventSource<RE::TESHitEvent>*) override
            {
                if (!event) return RE::BSEventNotifyControl::kContinue;
                const int flags = static_cast<int>(event->flags.underlying());
                if (const auto* target = event->target.get()) RecordFor(target->As<RE::Actor>(), kHit, loco::HistoryPhase::Event, flags);
                if (const auto* cause = event->cause.get()) RecordFor(cause->As<RE::Actor>(), kHitConfirm, loco::HistoryPhase::Event, flags);
                return RE::BSEventNotifyControl::kContinue;
            }
        };

        void WatchHits()
        {
            static HitSink sink;
            static bool    added = false;
            if (added) return;
            if (auto* holder = RE::ScriptEventSourceHolder::GetSingleton()) {
                holder->AddEventSink<RE::TESHitEvent>(&sink);
                added = true;
            }
        }

        bool GraphBool(RE::Actor* actor, const RE::BSFixedString& name)
        {
            bool v = false;
            return actor->GetGraphVariableBool(name, v) && v;
        }

        /// @brief Records the moments on their rising edges.
        void WatchEdges(RE::Actor* actor, Edges& edges, float dt)
        {
            static const RE::BSFixedString isBlocking("IsBlocking");
            static const RE::BSFixedString isStaggering("IsStaggering");
            const bool                     record = edges.primed;
            auto                           mark   = [&](MomentId id) {
                if (record) RecordFor(actor, id, loco::HistoryPhase::Event);
            };

            const auto* cc    = actor->GetCharController();
            const auto  state = cc ? cc->context.currentState : RE::hkpCharacterStateType::kOnGround;
            /// @note CB's own launch commits InAir and marks the controller's kJumping flag, never the Jumping state.
            const bool jumping = cc && (state == RE::hkpCharacterStateType::kJumping || cc->flags.any(RE::CHARACTER_FLAGS::kJumping));
            const bool air     = jumping || state == RE::hkpCharacterStateType::kInAir;
            if (jumping && !edges.jumping) mark(kJump);
            if (air) edges.airFor += dt;
            else {
                if (edges.air && edges.airFor >= kLandMinAir) mark(kLand);
                edges.airFor = 0.0f;
            }
            edges.jumping = jumping;
            edges.air     = air;

            const bool attacking = actor->AsActorState()->GetAttackState() != RE::ATTACK_STATE_ENUM::kNone;
            if (attacking && !edges.attacking) mark(kAttackStart);
            if (!attacking && edges.attacking) mark(kAttackEnd);
            edges.attacking = attacking;

            const bool blocking = GraphBool(actor, isBlocking);
            if (blocking && !edges.blocking) mark(kBlock);
            edges.blocking = blocking;

            const bool staggering = GraphBool(actor, isStaggering);
            if (staggering && !edges.staggering) mark(kStagger);
            edges.staggering = staggering;

            edges.primed = true;
        }

        /// @brief Drops the histories of actors gone or unloaded for kKeepUnloaded.
        void Prune(double now)
        {
            std::vector<RE::FormID> gone;
            {
                std::shared_lock lock(g_tableLock);
                for (const auto& [id, slot] : g_table) {
                    const auto* actor = RE::TESForm::LookupByID<RE::Actor>(id);
                    if (actor && actor->Is3DLoaded()) continue;
                    std::scoped_lock slotLock(slot->lock);
                    if (now - slot->lastRecord > kKeepUnloaded) gone.push_back(id);
                }
            }
            std::unique_lock lock(g_tableLock);
            for (const RE::FormID id : gone) g_table.erase(id);
            if (!gone.empty()) g_fullLogged.store(false);
            g_actors.store(static_cast<int>(g_table.size()), std::memory_order_relaxed);
        }

        void MeasureRate(double now)
        {
            static double        since = now;
            static std::uint64_t from  = g_recorded.load(std::memory_order_relaxed);
            if (now - since < kRateInterval) return;
            const std::uint64_t to   = g_recorded.load(std::memory_order_relaxed);
            const float         rate = static_cast<float>(static_cast<double>(to - from) / (now - since));
            g_rate.store(rate, std::memory_order_relaxed);
            CB_PLOT("action history entries/s", rate);
            since = now;
            from  = to;
        }

    }  // namespace

    void RecordFor(const RE::Actor* actor, MomentId id, loco::HistoryPhase phase, int detail, float heading)
    {
        if (!actor || id < 0 || id >= loco::ActionHistory::kKinds) return;
        if (IsPlayer(actor)) return RecordAction(id, phase, detail, heading);
        const auto slot = FindOrAdd(actor->GetFormID());
        if (!slot) return;
        loco::HistoryEntry e;
        e.kind    = id;
        e.phase   = phase;
        e.time    = GameClock();
        e.frame   = GameFrame();
        e.detail  = detail;
        e.heading = heading;
        {
            std::scoped_lock lock(slot->lock);
            slot->history.Record(e);
            slot->lastRecord = e.time;
        }
        CountRecord();
    }

    bool ReadHistory(const RE::Actor* actor, const std::function<void(const loco::ActionHistory&, double now)>& read)
    {
        if (!actor) return false;
        if (IsPlayer(actor)) {
            ReadPlayerHistory(read);
            return true;
        }
        const auto slot = Find(actor->GetFormID());
        if (!slot) return false;
        std::scoped_lock lock(slot->lock);
        read(slot->history, GameClock());
        return true;
    }

    std::string ActorHistoryStatus()
    {
        return std::format("{} actors besides the player, {:.0f} entries/s", g_actors.load(std::memory_order_relaxed),
                           g_rate.load(std::memory_order_relaxed));
    }

    void CountRecord() { g_recorded.fetch_add(1, std::memory_order_relaxed); }

    void WatchActors(float dt)
    {
        CB_ZONE(zone, "Action history: actors");
        WatchHits();
        if (auto* player = RE::PlayerCharacter::GetSingleton(); player && player->Is3DLoaded()) WatchEdges(player, g_playerEdges, dt);
        if (auto* lists = RE::ProcessLists::GetSingleton()) {
            for (const RE::ActorHandle& handle : lists->highActorHandles) {
                const auto actor = handle.get();
                if (!actor || !actor->Is3DLoaded()) continue;
                if (const auto slot = FindOrAdd(actor->GetFormID())) WatchEdges(actor.get(), slot->edges, dt);
            }
        }
        const double  now       = GameClock();
        ExpireAsks(now);
        static double nextPrune = 0.0;
        if (now >= nextPrune) {
            nextPrune = now + kPruneInterval;
            Prune(now);
        }
        MeasureRate(now);
    }

}  // namespace CB::feature::input
