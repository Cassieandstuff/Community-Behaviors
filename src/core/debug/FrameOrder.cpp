#include "PCH.h"

#include <platform/classes/ClassRegistry.h>
#include <platform/game/Character.h>
#include <platform/game/Movement.h>
#include <platform/hooks/Override.h>
#include <platform/hooks/VirtualSlot.h>

#include <Common/Base/hkBase.h>
#include <BSHavok/bhkCharProxyController.h>
#include <Behavior/Behavior/BehaviorGraph/hkbBehaviorGraph.h>
#include <Behavior/Behavior/BehaviorGraph/hkbBehaviorGraphData.h>
#include <Behavior/Behavior/BehaviorGraph/hkbBehaviorGraphStringData.h>
#include <Behavior/Behavior/BehaviorGraph/hkbNodeInfo.h>
#include <Behavior/Behavior/Character/hkbCharacter.h>
#include <Behavior/Behavior/Context/hkbContext.h>
#include <Behavior/Behavior/Event/hkbEvent.h>
#include <Behavior/Behavior/Utils/hkbSymbolIdMap.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstring>
#include <format>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <vector>

/// @file
/// @brief The frame-order log (debug list `logs.frame-order`): for a short while after the game is entered, the order of
///        one actor's steps in a frame, the threads they run on, whether two of one actor's steps overlap, and whether an
///        attack's event reaches CB's pose search nodes inside the send. Then one summary in the plugin's log, and it
///        stops. Step 1 of the movement record (Assets/Notes/dragonbreak/review/plans/movement-record.md).
/// @note  It only watches: every subscriber calls `next` with what it was given, and off (the default) none is installed.
/// @note  Simulate is not hooked: bhkCharacterController::UpdatePhysics runs CheckSupportImpl, the state's Simulate and
///        Unk_0B (the integrate) in that order in each pass of its step loop (the SDK's bhkCharacterController.cpp), so
///        one pass is one S and one I here, with the Simulate between them.

namespace CB::core::debug {

    namespace {

        namespace game  = CB::platform::game;
        namespace hooks = CB::platform::hooks;

        constexpr const char* kFlag    = "logs.frame-order";
        constexpr double      kSeconds = 20.0;   ///< how long it records, from the player's first frame
        constexpr int         kActors  = 6;      ///< the player and the first five others the game moves
        constexpr float       kLong    = 0.05f;  ///< a frame this long or longer: the body may take two steps
        constexpr std::size_t kEvents  = 48;     ///< attack events kept for the summary

        enum Step : int { kDecide, kSupport, kIntegrate, kGraph, kGenerate, kPose, kSteps };
        constexpr std::array<char, kSteps>        kLetter{ 'D', 'S', 'I', 'U', 'G', 'P' };
        constexpr std::array<const char*, kSteps> kStepName{ "ComputeFrameMovement", "CheckSupport", "Integrate", "the root graph's update",
                                                             "the root graph's generate", "the pose finished" };

        /// @brief One actor's record. Its numbers are written under `lock`; `inside` and `owner` find overlaps without it.
        struct Slot {
            std::atomic<RE::Actor*>  actor{ nullptr };
            std::atomic<const void*> controller{ nullptr };
            std::mutex               lock;
            std::string              name;
            bool                     player = false;
            std::string              pattern;   ///< this frame's letters, from its D
            float                    dt     = 0.0f;
            int                      steps  = 0;   ///< integrates this frame
            int                      frames = 0;
            std::map<std::string, int> patterns;
            std::map<int, int>         stepsShort, stepsLong;   ///< integrates per frame: how many frames
            std::array<std::set<int>, kSteps> threads;
            std::array<int, kSteps>           calls{}, withDecide{};
            int                               decideThread = 0;
            std::map<std::string, int>        overlaps, nested;
            std::atomic<int>                  inside{ 0 };
            std::atomic<DWORD>                owner{ 0 };
            std::atomic<int>                  ownerStep{ -1 };
        };

        /// @brief An attack event at the root graph's event pass, or a send of one.
        struct AttackEvent {
            std::string actor, name;
            bool        send = false;        ///< a NotifyAnimationGraph we saw (else a delivery at the root)
            bool        inSend = false;      ///< a delivery made while that actor's send was on this thread
            bool        inGraph = false;     ///< a delivery made inside the graph's own update or generate on this thread
            bool        taken = false;       ///< the send's answer
            int         delivered = 0;       ///< deliveries at the root inside the send
            std::array<int, 3> heard{};      ///< by our class: active, not ignoring events, and the event in its map
        };

        std::atomic<int>                      g_state{ 0 };   ///< 0 waiting, 1 recording, 2 done
        std::chrono::steady_clock::time_point g_start;
        std::array<Slot, kActors>             g_slots;
        std::atomic<int>                      g_used{ 0 };
        std::mutex                            g_eventsLock, g_threadsLock;
        std::vector<AttackEvent>              g_events;
        int                                   g_eventsDropped = 0;
        std::map<DWORD, int>                  g_threads;   ///< a thread's number in the summary, in the order first seen

        constexpr std::array<const char*, 3> kOurs{ "CBPoseSearchQueryModifier", "CBDynamicClipGenerator", "CBClipClusterGenerator" };

        thread_local int          t_graph = 0;          ///< root update or generate running on this thread
        thread_local AttackEvent* t_send  = nullptr;    ///< the attack send running on this thread
        thread_local RE::Actor*   t_sender = nullptr;

        int ThreadNumber(DWORD id)
        {
            std::scoped_lock l(g_threadsLock);
            const auto [it, added] = g_threads.try_emplace(id, static_cast<int>(g_threads.size()) + 1);
            return it->second;
        }

        std::string NameOf(RE::Actor* actor)
        {
            const char* name = actor ? actor->GetName() : nullptr;
            return std::format("{:08X} {}", actor ? actor->GetFormID() : 0u, name && *name ? name : "?");
        }

        bool Recording() { return g_state.load(std::memory_order_acquire) == 1; }

        Slot* FindActor(const RE::Actor* actor)
        {
            if (!actor) return nullptr;
            for (Slot& s : g_slots)
                if (s.actor.load(std::memory_order_acquire) == actor) return &s;
            return nullptr;
        }

        Slot* FindController(const void* controller)
        {
            if (!controller) return nullptr;
            for (Slot& s : g_slots)
                if (s.controller.load(std::memory_order_acquire) == controller) return &s;
            return nullptr;
        }

        /// @brief The slot for an actor the game moves, claimed while there is room.
        Slot* Claim(RE::Actor* actor, bool player)
        {
            if (Slot* s = FindActor(actor)) return s;
            if (!player && !actor->Is(RE::FormType::ActorCharacter)) return nullptr;
            const int at = g_used.fetch_add(1, std::memory_order_acq_rel);
            if (at >= kActors) return nullptr;
            Slot& s = g_slots[static_cast<std::size_t>(at)];
            {
                std::scoped_lock l(s.lock);
                s.name   = NameOf(actor);
                s.player = player;
            }
            s.controller.store(actor->GetCharController(), std::memory_order_release);
            s.actor.store(actor, std::memory_order_release);
            return &s;
        }

        /// @brief Closes the frame in `s.pattern`. @pre s.lock held.
        void CloseFrame(Slot& s)
        {
            if (s.pattern.empty()) return;
            ++s.patterns[s.pattern];
            ++(s.dt >= kLong ? s.stepsLong : s.stepsShort)[s.steps];
            ++s.frames;
            s.pattern.clear();
            s.steps = 0;
        }

        void Note(Slot& s, Step step, float dt = 0.0f)
        {
            const int thread = ThreadNumber(GetCurrentThreadId());
            std::scoped_lock l(s.lock);
            if (step == kDecide) {
                CloseFrame(s);
                s.dt           = dt;
                s.decideThread = thread;
            }
            if (step == kIntegrate) ++s.steps;
            if ((step == kDecide || !s.pattern.empty()) && s.pattern.size() < 48) s.pattern.push_back(kLetter[step]);
            s.threads[step].insert(thread);
            ++s.calls[step];
            if (thread == s.decideThread) ++s.withDecide[step];
        }

        /// @brief Marks `step` running for `s`'s actor; counts it beside one already running there.
        void Enter(Slot& s, Step step)
        {
            const DWORD me  = GetCurrentThreadId();
            const int   was = s.inside.fetch_add(1, std::memory_order_acq_rel);
            if (was > 0) {
                const int   other = s.ownerStep.load(std::memory_order_acquire);
                const bool  apart = s.owner.load(std::memory_order_acquire) != me;
                std::string pair  = std::format("{} while {}", kLetter[step], other >= 0 ? kLetter[static_cast<std::size_t>(other)] : '?');
                std::scoped_lock l(s.lock);
                ++(apart ? s.overlaps : s.nested)[pair];
                return;
            }
            s.owner.store(me, std::memory_order_release);
            s.ownerStep.store(step, std::memory_order_release);
        }

        void Leave(Slot& s)
        {
            if (s.inside.fetch_sub(1, std::memory_order_acq_rel) == 1) s.ownerStep.store(-1, std::memory_order_release);
        }

        struct Watch {
            Slot* slot;
            Watch(Slot* s, Step step) : slot(s)
            {
                if (slot) Enter(*slot, step);
            }
            ~Watch()
            {
                if (slot) Leave(*slot);
            }
            Watch(const Watch&)            = delete;
            Watch& operator=(const Watch&) = delete;
        };

        std::string Counts(const std::map<int, int>& m, const char* unit)
        {
            std::string out;
            for (const auto& [k, n] : m) out += std::format("{}{} {} x {}", out.empty() ? "" : ", ", k, unit, n);
            return out.empty() ? "none" : out;
        }

        void Write()
        {
            LOG_INFO("frame order: {:.0f} s from the player's first frame, {} actor(s) (the movement record, step 1)", kSeconds,
                     std::min(g_used.load(), kActors));
            LOG_INFO("frame order: D = ComputeFrameMovement, S = CheckSupport (then the state's Simulate, in the same pass of the controller's step "
                     "loop), I = Integrate, U = the root graph's update begins, G = its generate begins, P = the pose is finished (generate "
                     "returned, after Hand IK, Limb Hold and Root Offset). A frame runs from one D to the next.");
            for (Slot& s : g_slots) {
                if (!s.actor.load()) continue;
                std::scoped_lock l(s.lock);
                LOG_INFO("frame order: {} ({}): {} frames", s.name, s.player ? "the player" : "another actor", s.frames);
                std::vector<std::pair<int, std::string>> byCount;
                for (const auto& [p, n] : s.patterns) byCount.emplace_back(n, p);
                std::sort(byCount.rbegin(), byCount.rend());
                for (std::size_t i = 0; i < byCount.size() && i < 8; ++i)
                    LOG_INFO("frame order:   {} x {}", byCount[i].second, byCount[i].first);
                if (byCount.size() > 8) LOG_INFO("frame order:   and {} other orders", byCount.size() - 8);
                LOG_INFO("frame order:   integrates a frame, frames under {} s: {}; {} s or longer: {}", kLong, Counts(s.stepsShort, "step(s)"), kLong,
                         Counts(s.stepsLong, "step(s)"));
                for (int k = 0; k < kSteps; ++k) {
                    std::string on;
                    for (const int t : s.threads[static_cast<std::size_t>(k)]) on += std::format("{}{}", on.empty() ? "" : ", ", t);
                    LOG_INFO("frame order:   {} ({}): {} calls on thread(s) {}; {} on the thread of that frame's D", kLetter[static_cast<std::size_t>(k)],
                             kStepName[static_cast<std::size_t>(k)], s.calls[static_cast<std::size_t>(k)], on.empty() ? "none" : on,
                             s.withDecide[static_cast<std::size_t>(k)]);
                }
                std::string apart, within;
                for (const auto& [p, n] : s.overlaps) apart += std::format("{}{} x {}", apart.empty() ? "" : ", ", p, n);
                for (const auto& [p, n] : s.nested) within += std::format("{}{} x {}", within.empty() ? "" : ", ", p, n);
                LOG_INFO("frame order:   two steps at once on different threads: {}; one inside another on the same thread: {}", apart.empty() ? "never" : apart,
                         within.empty() ? "never" : within);
            }
            std::scoped_lock l(g_eventsLock);
            LOG_INFO("frame order: attack events ({} kept, {} more not kept); 'heard' counts CB's {}, {}, {} active, listening, with the event in "
                     "their map, when the root graph passed the event on",
                     g_events.size(), g_eventsDropped, kOurs[0], kOurs[1], kOurs[2]);
            for (const AttackEvent& e : g_events) {
                if (e.send)
                    LOG_INFO("frame order:   send {} to {}: {}; passed on at the root inside the send {} time(s); heard {}/{}/{}", e.name, e.actor,
                             e.taken ? "taken" : "not taken", e.delivered, e.heard[0], e.heard[1], e.heard[2]);
                else
                    LOG_INFO("frame order:   at the root, outside a send seen here: {} to {}; {}; heard {}/{}/{}", e.name, e.actor,
                             e.inGraph ? "inside the graph's own update (a queued event)" : "outside the graph's update", e.heard[0], e.heard[1],
                             e.heard[2]);
            }
            LOG_INFO("frame order: done; it records nothing more until the game is started again");
        }

        /// @brief Starts on the player's first frame and ends kSeconds later, writing the summary once.
        void Clock(RE::Actor* actor)
        {
            const bool player = actor == RE::PlayerCharacter::GetSingleton();
            int        state  = g_state.load(std::memory_order_acquire);
            if (state == 0 && player) {
                g_start = std::chrono::steady_clock::now();
                int expected = 0;
                if (g_state.compare_exchange_strong(expected, 1, std::memory_order_acq_rel)) LOG_INFO("frame order: recording for {:.0f} s", kSeconds);
                state = g_state.load(std::memory_order_acquire);
            }
            if (state != 1 || !player) return;
            if (std::chrono::duration<double>(std::chrono::steady_clock::now() - g_start).count() < kSeconds) return;
            int expected = 1;
            if (g_state.compare_exchange_strong(expected, 2, std::memory_order_acq_rel)) Write();
        }

        using Frame = hooks::Override<&game::MovementControllerNPC_ComputeFrameMovement>;

        void OnFrame(Frame::Next next, RE::MovementControllerNPC* controller, float deltaTime, game::MovementFrame* out)
        {
            RE::Actor* actor = controller ? controller->actor : nullptr;
            if (actor) Clock(actor);
            Slot* s = actor && Recording() ? Claim(actor, actor == RE::PlayerCharacter::GetSingleton()) : nullptr;
            if (s) {
                s->controller.store(actor->GetCharController(), std::memory_order_release);
                Note(*s, kDecide, deltaTime);
            }
            const Watch w(s, kDecide);
            next(controller, deltaTime, out);
        }

        using Support = hooks::Override<&::bhkCharProxyController::CheckSupportImpl>;

        void OnSupport(Support::Next next, ::bhkCharacterController* self)
        {
            Slot* s = Recording() ? FindController(self) : nullptr;
            if (s) Note(*s, kSupport);
            const Watch w(s, kSupport);
            next(self);
        }

        using Integrate = hooks::Override<&::bhkCharProxyController::Unk_0B>;

        bool OnIntegrate(Integrate::Next next, ::bhkCharacterController* self)
        {
            Slot* s = Recording() ? FindController(self) : nullptr;
            if (s) Note(*s, kIntegrate);
            const Watch w(s, kIntegrate);
            return next(self);
        }

        /// @return the slot of the actor whose root graph `self` is, null for a nested behavior's graph or an untracked actor.
        Slot* RootSlot(const ::hkbBehaviorGraph* self, const ::hkbContext& context)
        {
            const ::hkbCharacter* character = context.m_character;
            if (!character || character->m_behaviorGraph.val() != self) return nullptr;
            return FindActor(game::ActorOf(character));
        }

        using GraphUpdate = hooks::Override<static_cast<void (::hkbBehaviorGraph::*)(const ::hkbContext&, ::hkReal)>(&::hkbBehaviorGraph::update)>;

        void OnGraphUpdate(GraphUpdate::Next next, ::hkbBehaviorGraph* self, const ::hkbContext& context, ::hkReal timestep)
        {
            Slot* s = Recording() ? RootSlot(self, context) : nullptr;
            if (s) Note(*s, kGraph);
            const Watch w(s, kGraph);
            ++t_graph;
            next(self, context, timestep);
            --t_graph;
        }

        using RootGenerate = hooks::Override<static_cast<void (::hkbBehaviorGraph::*)(const ::hkbContext&, ::hkbGeneratorOutput&, bool, ::hkReal, bool)>(
            &::hkbBehaviorGraph::generate)>;

        void OnRootGenerate(RootGenerate::Next next, ::hkbBehaviorGraph* self, const ::hkbContext& context, ::hkbGeneratorOutput& output, bool setCharacterPose,
                            ::hkReal timeOffset, bool doUpdateActiveNodesFirst)
        {
            Slot* s = Recording() ? RootSlot(self, context) : nullptr;
            if (s) Note(*s, kGenerate);
            {
                const Watch w(s, kGenerate);
                ++t_graph;
                next(self, context, output, setCharacterPose, timeOffset, doUpdateActiveNodesFirst);
                --t_graph;
            }
            if (s) Note(*s, kPose);
        }

        /// @return the internal id `map` gives external `id`, or -1; a missing map leaves it as it is.
        /// @note  Searched in the internal-to-external list rather than the hash map: the two are each other's inverse,
        ///        and the list needs nothing but hkArray.
        int Internal(const ::hkbSymbolIdMap* map, int id)
        {
            if (!map || id < 0) return id;
            for (int i = 0; i < map->m_internalToExternalMap.getSize(); ++i)
                if (map->m_internalToExternalMap[i] == id) return i;
            return -1;
        }

        const char* EventName(const ::hkbBehaviorGraph& graph, int id)
        {
            const int internal = Internal(graph.m_eventIdMap.val(), id);
            const auto* data    = graph.m_data.val();
            const auto* strings = data ? data->m_stringData.val() : nullptr;
            if (!strings || internal < 0 || internal >= strings->m_eventNames.getSize()) return nullptr;
            return strings->m_eventNames[internal].cString();
        }

        /// @note Vanilla's attack events all begin so ("attackStart", "attackPowerStartForward", ...); compared as spelled.
        bool IsAttack(const char* name) { return name && std::strncmp(name, "attack", 6) == 0; }

        /// @brief Which of CB's pose search nodes the root's event pass will hand event `id` to, mirroring its tests.
        std::array<int, 3> Heard(const ::hkbBehaviorGraph& graph, int id)
        {
            std::array<int, 3>                       out{};
            static std::array<const ::hkClass*, 3> classes{};
            for (std::size_t c = 0; c < kOurs.size(); ++c)
                if (!classes[c]) classes[c] = static_cast<const ::hkClass*>(platform::classes::ClassOf(kOurs[c]));
            if (!graph.m_activeNodes) return out;
            for (int i = 0; i < graph.m_activeNodes->getSize(); ++i) {
                const ::hkbNodeInfo& info = (*graph.m_activeNodes)[i];
                if (info.m_ignoreEvents || !info.m_nodeClone || !info.m_behavior) continue;
                const ::hkClass* cls = info.m_nodeClone->getClassType();
                for (std::size_t c = 0; c < kOurs.size(); ++c)
                    if (cls && cls == classes[c] && Internal(info.m_behavior->m_eventIdMap.val(), id) != -1) ++out[c];
            }
            return out;
        }

        void Keep(AttackEvent e)
        {
            std::scoped_lock l(g_eventsLock);
            if (g_events.size() < kEvents) g_events.push_back(std::move(e));
            else ++g_eventsDropped;
        }

        using RootEvent = hooks::Override<static_cast<void (::hkbBehaviorGraph::*)(const ::hkbContext&, ::hkbEvent)>(&::hkbBehaviorGraph::handleEventInternal)>;

        void OnRootEvent(RootEvent::Next next, ::hkbBehaviorGraph* self, const ::hkbContext& context, ::hkbEvent e)
        {
            const ::hkbCharacter* character = context.m_character;
            if (!Recording() || !character || character->m_behaviorGraph.val() != self) return next(self, context, e);
            const char* name = EventName(*self, e.getId());
            if (!IsAttack(name)) return next(self, context, e);
            RE::Actor*               actor = game::ActorOf(character);
            const std::array<int, 3> heard = Heard(*self, e.getId());
            if (t_send && t_sender == actor) {
                ++t_send->delivered;
                for (std::size_t c = 0; c < heard.size(); ++c) t_send->heard[c] += heard[c];
            } else {
                AttackEvent a;
                a.actor   = NameOf(actor);
                a.name    = name;
                a.inGraph = t_graph > 0;
                a.heard   = heard;
                Keep(std::move(a));
            }
            next(self, context, e);
        }

        /// @brief IAnimationGraphManagerHolder::NotifyAnimationGraph (slot 1) of the characters' and the player's vtables.
        struct NotifyCharacterSlot {
            static constexpr const char* name = "Character::NotifyAnimationGraph";
            static REL::VariantID        Table() { return RE::VTABLE_Character[3]; }
            static std::size_t           Index() { return 1; }
        };
        struct NotifyPlayerSlot {
            static constexpr const char* name = "PlayerCharacter::NotifyAnimationGraph";
            static REL::VariantID        Table() { return RE::VTABLE_PlayerCharacter[3]; }
            static std::size_t           Index() { return 1; }
        };
        using NotifySig       = bool(RE::IAnimationGraphManagerHolder*, const RE::BSFixedString&);
        using NotifyCharacter = hooks::VirtualSlot<NotifyCharacterSlot, NotifySig>;
        using NotifyPlayer    = hooks::VirtualSlot<NotifyPlayerSlot, NotifySig>;

        template <class Hook>
        bool OnNotify(typename Hook::Next next, RE::IAnimationGraphManagerHolder* holder, const RE::BSFixedString& event)
        {
            if (!Recording() || !holder || !IsAttack(event.c_str())) return next(holder, event);
            auto*       actor = static_cast<RE::Actor*>(static_cast<RE::TESObjectREFR*>(holder));
            AttackEvent a;
            a.send  = true;
            a.actor = NameOf(actor);
            a.name  = event.c_str();
            AttackEvent* const outerSend   = t_send;
            RE::Actor* const   outerSender = t_sender;
            t_send   = &a;
            t_sender = actor;
            const bool taken = next(holder, event);
            t_send   = outerSend;
            t_sender = outerSender;
            a.taken  = taken;
            Keep(std::move(a));
            return taken;
        }

        [[maybe_unused]] const bool s_frame     = Frame::Subscribe(&OnFrame, hooks::Priority::First, "FrameOrder", kFlag);
        [[maybe_unused]] const bool s_support   = Support::Subscribe(&OnSupport, hooks::Priority::First, "FrameOrder", kFlag);
        [[maybe_unused]] const bool s_integrate = Integrate::Subscribe(&OnIntegrate, hooks::Priority::First, "FrameOrder", kFlag);
        [[maybe_unused]] const bool s_update    = GraphUpdate::Subscribe(&OnGraphUpdate, hooks::Priority::First, "FrameOrder", kFlag);
        [[maybe_unused]] const bool s_generate  = RootGenerate::Subscribe(&OnRootGenerate, hooks::Priority::First, "FrameOrder", kFlag);
        [[maybe_unused]] const bool s_event     = RootEvent::Subscribe(&OnRootEvent, hooks::Priority::First, "FrameOrder", kFlag);
        [[maybe_unused]] const bool s_notifyNpc = NotifyCharacter::Subscribe(&OnNotify<NotifyCharacter>, hooks::Priority::First, "FrameOrder", kFlag);
        [[maybe_unused]] const bool s_notifyPc  = NotifyPlayer::Subscribe(&OnNotify<NotifyPlayer>, hooks::Priority::First, "FrameOrder", kFlag);

    }  // namespace

}  // namespace CB::core::debug
