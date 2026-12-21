#include "PCH.h"

#include "features/Sequence/SequenceModifier.h"

#include "features/Advanced Controller/CharGraph.h"
#include "features/Advanced Controller/CharPoseSearchSchema.h"
#include "features/Path/PathObject.h"

#include <platform/classes/ClassRegistry.h>
#include <Behavior/Behavior/Character/hkbCharacter.h>
#include <Behavior/Behavior/BehaviorGraph/hkbBehaviorGraphData.h>
#include <Behavior/Behavior/BehaviorGraph/hkbBehaviorGraphStringData.h>
#include <Behavior/Behavior/Event/hkbEventQueue.h>
#include <Behavior/Behavior/Utils/hkbSymbolIdMap.h>
#include <platform/game/Character.h>
#include <platform/profile/Hitch.h>

#include <atomic>
#include <chrono>
#include <cstring>
#include <new>
#include <string>
#include <vector>

namespace CB::feature::sequence {

    namespace {

        namespace lc = hky::locomotion;

        constexpr const char* kClassName = "CBSequenceModifier";

        void Finish(void* object)
        {
            if (object) new (object) SequenceModifier(::hkFinishLoadedObjectFlag{});
        }
        void Cleanup(void* object) { static_cast<SequenceModifier*>(object)->~SequenceModifier(); }
        /// @note As the exe's own type infos take it: a finish constructor run on a scratch buffer, its vtable read off.
        const void* Vtable()
        {
            alignas(SequenceModifier) unsigned char scratch[sizeof(SequenceModifier)] = {};
            Finish(scratch);
            return *reinterpret_cast<const void* const*>(scratch);
        }
        /// @note Registered whatever the flags: a behavior holding this class must load, and an unregistered class name loads with a null vtable.
        [[maybe_unused]] const bool s_declared = platform::classes::Declare({ kClassName, sizeof(SequenceModifier), &Finish, &Cleanup, &Vtable });

        /// @brief One modifier's playing (each actor's graph has its own clone, so its own): the player, and the events it heard
        ///        since its last update.
        struct Runtime {
            lc::SequencePlayer       player;
            std::vector<std::string> heard;
            std::string              channel;
            bool                     told = false;   ///< its listening was logged (the player's)
        };

        /// @brief The mailbox's key for a graph: the address of the actor's own graph instance. A modifier has its graph in every call
        ///        (the context's character is embedded in it), so it never asks whose it is; a sender has the actor, and its active graph.
        std::uint64_t KeyOf(const ::hkbCharacter* character) { return reinterpret_cast<std::uintptr_t>(platform::game::GraphOf(character)); }

        std::uint64_t KeyOf(const RE::Actor* actor)
        {
            RE::BSTSmartPointer<RE::BSAnimationGraphManager> manager;
            if (!actor || !const_cast<RE::Actor*>(actor)->GetAnimationGraphManager(manager) || !manager || manager->graphs.empty()) return 0;
            const std::uint32_t active = manager->GetRuntimeData().activeGraph;
            return reinterpret_cast<std::uintptr_t>(manager->graphs[active < manager->graphs.size() ? active : 0].get());
        }

        lc::SequenceMailbox& Box()
        {
            static lc::SequenceMailbox box;
            return box;
        }

        double Now() { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); }

        std::string Text(const ::hkStringPtr& s) { return s.cString() ? s.cString() : std::string(); }

        lc::SeqConfig ConfigOf(const SequenceModifier& m)
        {
            lc::SeqConfig c;
            c.clock = m.m_clock == 1 ? lc::SeqClock::Time : lc::SeqClock::Steps;
            for (int i = 0; i < m.m_kinds.getSize(); ++i) c.kindEvents[Text(m.m_kinds[i].m_kind)] = Text(m.m_kinds[i].m_event);
            for (int i = 0; i < m.m_fields.getSize(); ++i) c.fieldVariables[Text(m.m_fields[i].m_field)] = Text(m.m_fields[i].m_variable);
            c.doneEvent = Text(m.m_doneEvent);
            c.failEvent = Text(m.m_failEvent);
            return c;
        }

        std::vector<std::string> KindsOf(const SequenceModifier& m)
        {
            std::vector<std::string> out;
            for (int i = 0; i < m.m_kinds.getSize(); ++i) out.push_back(Text(m.m_kinds[i].m_kind));
            return out;
        }

        /// @brief The graph `context` updates, and its event names: a modifier in a referenced behavior has that behavior's ids.
        const ::hkbBehaviorGraphStringData* NamesOf(const ::hkbContext& context, const ::hkbBehaviorGraph*& graph)
        {
            graph = context.m_behavior ? context.m_behavior : (context.m_character ? context.m_character->m_behaviorGraph.val() : nullptr);
            const ::hkbBehaviorGraphData* data = graph ? graph->m_data.val() : nullptr;
            return data ? data->m_stringData.val() : nullptr;
        }

        /// @brief Puts the event `name` into the queue `context`'s node runs with, as a clip's trigger does (CharMotionMatching's Raise,
        ///        here from the graph the modifier is in).
        /// @note  The queue holds external ids: the graph's own map turns its internal id into one.
        bool Raise(const ::hkbContext& context, const std::string& name)
        {
            const ::hkbBehaviorGraph*           graph = nullptr;
            const ::hkbBehaviorGraphStringData* names = NamesOf(context, graph);
            ::hkbEventQueue*                    queue = context.m_character ? context.getEventQueue() : nullptr;
            if (!names || !queue) return false;
            int id = -1;
            for (int i = 0; i < names->m_eventNames.getSize() && id < 0; ++i)
                if (const char* n = names->m_eventNames[i].cString(); n && name == n) id = i;
            if (id < 0) return false;
            if (const ::hkbSymbolIdMap* map = graph->m_eventIdMap.val()) id = map->m_internalToExternalMap[id];
            queue->enqueue(::hkbEvent(id, nullptr, nullptr));
            return true;
        }

        void Apply(const ::hkbContext& context, RE::Actor* actor, const lc::SeqOut& out)
        {
            namespace ch = CB::feature::controller;
            for (const auto& [variable, value] : out.sets) {
                if (const auto* f = std::get_if<float>(&value)) ch::SetGraphFloat(actor, variable, *f);
                else if (const auto* i = std::get_if<std::int32_t>(&value)) ch::SetGraphInt(actor, variable, *i);
                else if (const auto* b = std::get_if<bool>(&value)) ch::SetGraphBool(actor, variable, *b);
                else if (const auto* v = std::get_if<std::array<float, 4>>(&value)) ch::SetGraphPoint(actor, variable, RE::NiPoint3{ (*v)[0], (*v)[1], (*v)[2] });
                else if (const auto* p = std::get_if<std::shared_ptr<const lc::Path>>(&value)) {
                    /// @note A path is the graph's object, in its POINTER variable: no game call sets one (CB::feature::path::Write).
                    if (!CB::feature::path::Write(context, variable, *p)) LOG_WARN("sequence: {} has no POINTER variable '{}' for a path", actor->GetName(), variable);
                }
            }
            static std::atomic<int> raised{ 0 };
            for (const std::string& e : out.events) {
                if (!Raise(context, e)) LOG_WARN("sequence: {} has no event '{}' to raise", actor->GetName(), e);
                else if (raised.fetch_add(1, std::memory_order_relaxed) < 600) LOG_INFO("sequence: {} raises '{}'", actor->GetName(), e);
            }
        }

    }  // namespace

    /// @note Bit 2 of m_userData: it has no modify of its own, and is passed over there.
    /// @warning Every string and array member is finish-constructed too: default-constructed, they would zero what the graph just loaded
    ///          (as they did: the first build listened on '' for no kind).
    SequenceModifier::SequenceModifier(::hkFinishLoadedObjectFlag flag)
    :   hkbModifier(flag), m_channel(flag), m_kinds(flag), m_fields(flag), m_doneEvent(flag), m_failEvent(flag)
    {
        m_userData |= 2;
        m_runtime = nullptr;
    }

    SequenceModifier::SequenceModifier(const SequenceModifier& other)
    :   hkbModifier(other),
        m_channel(other.m_channel),
        m_doneEvent(other.m_doneEvent),
        m_failEvent(other.m_failEvent),
        m_clock(other.m_clock),
        m_step(-1),
        m_steps(0),
        m_active(false),
        m_runtime(nullptr)
    {
        m_kinds  = other.m_kinds;
        m_fields = other.m_fields;
        m_userData |= 2;
    }

    SequenceModifier::~SequenceModifier() { delete static_cast<Runtime*>(m_runtime); }

    const ::hkClass* SequenceModifier::getClassType() const
    {
        static const auto* const cls = static_cast<const ::hkClass*>(platform::classes::ClassOf(kClassName));
        return cls;
    }

    void SequenceModifier::activate(const ::hkbContext& context)
    {
        if (!m_runtime) m_runtime = new Runtime{ lc::SequencePlayer(ConfigOf(*this)), {}, Text(m_channel) };
        auto* rt = static_cast<Runtime*>(m_runtime);
        if (const std::uint64_t key = KeyOf(context.m_character); key && !rt->channel.empty()) Box().Listen(key, rt->channel, KindsOf(*this), Now());
    }

    void SequenceModifier::handleEvent(const ::hkbContext& context, const ::hkbEvent e)
    {
        auto* rt = static_cast<Runtime*>(m_runtime);
        if (!rt) return;
        const ::hkbBehaviorGraph*           graph = nullptr;
        const ::hkbBehaviorGraphStringData* names = NamesOf(context, graph);
        const int                           id    = e.getId();
        if (!names || id < 0 || id >= names->m_eventNames.getSize()) return;
        const char* n = names->m_eventNames[id].cString();
        if (!n) return;
        /// @note Only what ends a step is kept: the player reads nothing else.
        if (Text(m_doneEvent) == n || Text(m_failEvent) == n) rt->heard.emplace_back(n);
    }

    void SequenceModifier::update(const ::hkbContext& context, ::hkReal timestep)
    {
        CB_HITCH("SequenceModifier::update");
        if (!m_runtime) m_runtime = new Runtime{ lc::SequencePlayer(ConfigOf(*this)), {}, Text(m_channel) };
        auto*               rt  = static_cast<Runtime*>(m_runtime);
        const std::uint64_t key = KeyOf(context.m_character);
        if (!rt || !key) return;
        /// @note The actor only to write its variables, as every CB modifier does, and to say whose it is in the log.
        RE::Actor* actor = platform::game::ActorOf(context.m_character);
        if (!actor) return;
        if (!rt->told && actor->IsPlayerRef()) {
            rt->told = true;
            LOG_INFO("sequence: '{}' listens on '{}' ({} kind(s)) in her graph", Text(m_name), rt->channel, m_kinds.getSize());
        }
        /// @note Heard every update: a graph that stops updating (unloaded, far off) stops listening after a second.
        if (!rt->channel.empty()) Box().Listen(key, rt->channel, KindsOf(*this), Now());

        lc::SeqOut out;
        if (!rt->channel.empty())
            if (auto packet = Box().Take(key, rt->channel)) {
                static std::atomic<int> took{ 0 };
                if (actor->IsPlayerRef() || took.fetch_add(1, std::memory_order_relaxed) < 300)
                    LOG_INFO("sequence: '{}' takes {} step(s) for {}, the first a {}", Text(m_name), packet->steps.size(), actor->GetName(),
                             packet->steps.empty() ? std::string("-") : packet->steps.front().kind);
                rt->player.Start(std::move(*packet), out);
            }
        rt->player.Update(timestep, rt->heard, out);
        rt->heard.clear();
        Apply(context, actor, out);

        m_step   = rt->player.Step();
        m_steps  = rt->player.Steps();
        m_active = rt->player.Active();
        /// @note CB's class registration states no output role, so Havok copies no member back.
        namespace ch = CB::feature::controller;
        if (const std::string v = ch::motion::BoundVariable(context, *this, "step"); !v.empty()) ch::SetGraphInt(actor, v, m_step);
        if (const std::string v = ch::motion::BoundVariable(context, *this, "steps"); !v.empty()) ch::SetGraphInt(actor, v, m_steps);
        if (const std::string v = ch::motion::BoundVariable(context, *this, "active"); !v.empty()) ch::SetGraphBool(actor, v, m_active);
    }

    void SequenceModifier::deactivate(const ::hkbContext& context)
    {
        auto* rt = static_cast<Runtime*>(m_runtime);
        if (!rt) return;
        /// @note The graph left this modifier: what plays ends, failed, and its graph no longer listens here.
        rt->player.Stop("stopped");
        if (const std::uint64_t key = KeyOf(context.m_character); key && !rt->channel.empty()) Box().Unlisten(key, rt->channel);
        rt->heard.clear();
        m_step = -1, m_steps = 0, m_active = false;
    }

    bool SequenceModifier::isValid(::hkStringPtr&) const { return true; }

    ::hkbNode* SequenceModifier::cloneNode(::hkbBehaviorGraph&) const { return new SequenceModifier(*this); }

    void Send(const RE::Actor* actor, std::string_view channel, hky::locomotion::SeqPacket packet)
    {
        const std::uint64_t key = KeyOf(actor);
        if (!key) {
            if (packet.reply) packet.reply({ lc::SeqReply::Outcome::Failed, -1, "no graph" });
            return;
        }
        Box().Post(key, std::string(channel), std::move(packet));
    }

    bool Listening(const RE::Actor* actor, std::string_view channel, std::string_view kind)
    {
        const std::uint64_t key = KeyOf(actor);
        return key && Box().Listening(key, std::string(channel), std::string(kind), Now());
    }

}  // namespace CB::feature::sequence
