#include "PCH.h"

#include "features/Warp/WarpModifier.h"

#include "features/Advanced Controller/CharGraph.h"
#include "features/Advanced Controller/CharMotionMatching.h"
#include "features/Advanced Controller/CharPoseSearchSchema.h"

#include <hky/locomotion/Launch.h>
#include <hky/locomotion/WarpHold.h>
#include <platform/classes/ClassRegistry.h>
#include <platform/game/Character.h>
#include <Behavior/Behavior/BehaviorGraph/hkbBehaviorGraph.h>
#include <Behavior/Behavior/BehaviorGraph/hkbBehaviorGraphData.h>
#include <Behavior/Behavior/BehaviorGraph/hkbBehaviorGraphStringData.h>
#include <Behavior/Behavior/Character/hkbCharacter.h>
#include <Behavior/Behavior/Event/hkbEventQueue.h>
#include <Behavior/Behavior/Utils/hkbSymbolIdMap.h>

#include <atomic>
#include <new>
#include <string>

namespace CB::feature::warp {

    namespace {

        namespace lc = hky::locomotion;

        constexpr const char* kClassName = "CBWarpModifier";

        void Finish(void* object)
        {
            if (object) new (object) WarpModifier(::hkFinishLoadedObjectFlag{});
        }
        void Cleanup(void* object) { static_cast<WarpModifier*>(object)->~WarpModifier(); }
        const void* Vtable()
        {
            alignas(WarpModifier) unsigned char scratch[sizeof(WarpModifier)] = {};
            Finish(scratch);
            return *reinterpret_cast<const void* const*>(scratch);
        }
        /// @note Registered whatever the flags: a behavior holding this class must load.
        [[maybe_unused]] const bool s_declared = platform::classes::Declare({ kClassName, sizeof(WarpModifier), &Finish, &Cleanup, &Vtable });

        /// @brief The actors warped now: taken and let go by the graph's thread, carried by the physics step.
        lc::WarpRides& Rides()
        {
            static auto* r = new lc::WarpRides;
            return *r;
        }

        std::string Text(const ::hkStringPtr& s) { return s.cString() ? s.cString() : ""; }

        const ::hkbBehaviorGraphStringData* NamesOf(const ::hkbContext& context, const ::hkbBehaviorGraph*& graph)
        {
            graph = context.m_behavior ? context.m_behavior : (context.m_character ? context.m_character->m_behaviorGraph.val() : nullptr);
            const ::hkbBehaviorGraphData* data = graph ? graph->m_data.val() : nullptr;
            return data ? data->m_stringData.val() : nullptr;
        }

        /// @brief Puts the event `name` into the queue `context`'s node runs with (as CBSequenceModifier raises its kinds' events).
        bool Raise(const ::hkbContext& context, const std::string& name)
        {
            if (name.empty()) return true;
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

        lc::WarpHold& HoldOf(void*& runtime)
        {
            if (!runtime) runtime = new lc::WarpHold;
            return *static_cast<lc::WarpHold*>(runtime);
        }

        /// @brief The first warps, told once each: enough for a session's climbing (the user's runs), not a flood.
        constexpr int    kTold = 400;
        std::atomic<int> g_told{ 0 };
        bool             Tells() { return g_told.fetch_add(1) < kTold; }

    }  // namespace

    std::optional<hky::physics::Vec3> Step(std::uint32_t form, const hky::physics::Vec3& feet, float dt, std::optional<float> gravity)
    {
        if (Rides().See(form).state == lc::WarpRides::State::None) return std::nullopt;
        const auto carry = Rides().Step(form, feet, dt, CB::feature::controller::motion::Plays(form, false), gravity);
        if (!carry) return std::nullopt;
        /// @note An arc's only: a clip's warp was told as it was taken.
        if (carry->first && gravity && Tells()) {
            const auto* actor = RE::TESForm::LookupByID<RE::Actor>(form);
            LOG_INFO("warp: {} carried from ({:.0f}, {:.0f}, {:.0f}) to land on ({:.0f}, {:.0f}, {:.0f}) in {:.2f} s", actor ? actor->GetName() : "", feet.x, feet.y, feet.z,
                     carry->to.x, carry->to.y, carry->to.z, carry->left + dt);
        }
        return carry->velocity;
    }

    std::optional<float> Facing(std::uint32_t form) { return Rides().Facing(form); }

    bool RaiseEvent(const ::hkbContext& context, const std::string& name) { return Raise(context, name); }

    bool Carries(std::uint32_t form) { return Rides().See(form).state == lc::WarpRides::State::Carries; }

    /// @note Bit 2 of m_userData: it has no modify of its own, and is passed over there.
    /// @warning The string members are finish-constructed too: default-constructed, they would zero what the graph just loaded.
    WarpModifier::WarpModifier(::hkFinishLoadedObjectFlag flag)
    :   hkbModifier(flag), m_startEvent(flag), m_doneEvent(flag), m_failEvent(flag)
    {
        m_userData |= 2;
        m_runtime = nullptr;
    }

    WarpModifier::WarpModifier(const WarpModifier& other)
    :   hkbModifier(other),
        m_target(other.m_target),
        m_facing(other.m_facing),
        m_useFacing(other.m_useFacing),
        m_followClip(other.m_followClip),
        m_window(other.m_window),
        m_maxSpeed(other.m_maxSpeed),
        m_startEvent(other.m_startEvent),
        m_doneEvent(other.m_doneEvent),
        m_failEvent(other.m_failEvent),
        m_left(0.0f),
        m_active(false),
        m_runtime(nullptr)
    {
        m_userData |= 2;
    }

    WarpModifier::~WarpModifier()
    {
        auto* hold = static_cast<lc::WarpHold*>(m_runtime);
        if (hold) hold->Leave(Rides());
        delete hold;
    }

    const ::hkClass* WarpModifier::getClassType() const
    {
        static const auto* const cls = static_cast<const ::hkClass*>(platform::classes::ClassOf(kClassName));
        return cls;
    }

    void WarpModifier::activate(const ::hkbContext&)
    {
        lc::WarpHold& hold = HoldOf(m_runtime);
        /// @note With no start event it begins as it is activated (a state that is the warp).
        if (Text(m_startEvent).empty()) hold.Ask({});
    }

    void WarpModifier::handleEvent(const ::hkbContext& context, const ::hkbEvent e)
    {
        const std::string start = Text(m_startEvent);
        if (!m_runtime || start.empty()) return;
        const ::hkbBehaviorGraph*           graph = nullptr;
        const ::hkbBehaviorGraphStringData* names = NamesOf(context, graph);
        const int                           id    = e.getId();
        if (!names || id < 0 || id >= names->m_eventNames.getSize()) return;
        const char* n = names->m_eventNames[id].cString();
        if (!n || start != n) return;
        const RE::Actor* actor = platform::game::ActorOf(context.m_character);
        HoldOf(m_runtime).Ask(actor ? CB::feature::controller::motion::Plays(actor->GetFormID(), false) : lc::ClipNow{});
    }

    void WarpModifier::update(const ::hkbContext& context, ::hkReal timestep)
    {
        namespace ch = CB::feature::controller;
        lc::WarpHold& hold  = HoldOf(m_runtime);
        RE::Actor*    actor = platform::game::ActorOf(context.m_character);
        if (!actor) return;
        const RE::NiPoint3 p = actor->GetPosition();
        lc::WarpHold::In   in;
        in.body       = actor->GetFormID();
        in.goal       = { { m_target(0), m_target(1), m_target(2) }, m_useFacing ? std::optional<float>(m_facing) : std::nullopt };
        in.followClip = m_followClip, in.window = m_window, in.most = m_maxSpeed;
        in.feet = { p.x, p.y, p.z }, in.heading = actor->GetAngleZ(), in.gravity = lc::LaunchTunables{}.riseGravity, in.dt = timestep;
        lc::ClipNow plays;
        if (hold.Asked() && m_followClip) {
            /// @note A clip that is no step's is not taken, and not measured either.
            plays = ch::motion::Plays(in.body, false);
            if (plays.traversal) plays.motion = ch::motion::ClipMotionOf(plays.clip);
        }
        const lc::WarpHold::Out  said = hold.Update(Rides(), in, plays);
        const lc::WarpRides::Followed& f  = said.followed;
        const hky::physics::Vec3&      to = in.goal.at;
        using Said = lc::WarpHold::Out::Said;
        if (said.said != Said::Nothing && said.said != Said::Done && Tells()) {
            const std::string name = Text(m_name);
            const char*       who  = actor->GetName();
            switch (said.said) {
            case Said::Took:
                if (m_followClip)
                    LOG_INFO("warp: '{}' follows {}'s '{}' from {:.2f} to {:.2f} s onto ({:.0f}, {:.0f}, {:.0f}), adding {:.0f}/s to it", name, who, plays.clip, f.from, f.to, to.x, to.y, to.z, said.speed);
                else
                    LOG_INFO("warp: '{}' lands {} on ({:.0f}, {:.0f}, {:.0f}) in {:.2f} s, a launch of {:.0f}", name, who, to.x, to.y, to.z, in.window, said.speed);
                break;
            case Said::Refused: LOG_INFO("warp: '{}' refuses {} a landing at ({:.0f}, {:.0f}, {:.0f}): {}", name, who, to.x, to.y, to.z, f.why); break;
            case Said::Lost: LOG_INFO("warp: '{}' loses {}'s clip before it lands", name, who); break;
            case Said::Unasked: LOG_INFO("warp: '{}' lets {}'s warp go: no step asked for it, so the body was moved some other way", name, who); break;
            case Said::Dropped: LOG_INFO("warp: '{}' lets {}'s warp go: the body is not moved by it any more", name, who); break;
            default: break;
            }
        }
        if (said.said == Said::Done) Raise(context, Text(m_doneEvent));
        else if (said.said == Said::Refused || said.said == Said::Lost) Raise(context, Text(m_failEvent));
        m_left   = said.left;
        m_active = said.active;
        /// @note CB's class registration states no output role, so Havok copies no member back.
        if (const std::string v = ch::motion::BoundVariable(context, *this, "left"); !v.empty()) ch::SetGraphFloat(actor, v, m_left);
        if (const std::string v = ch::motion::BoundVariable(context, *this, "active"); !v.empty()) ch::SetGraphBool(actor, v, m_active);
    }

    void WarpModifier::deactivate(const ::hkbContext&)
    {
        if (m_runtime) HoldOf(m_runtime).Leave(Rides());
        m_left = 0.0f, m_active = false;
    }

    ::hkbNode* WarpModifier::cloneNode(::hkbBehaviorGraph&) const { return new WarpModifier(*this); }

}  // namespace CB::feature::warp
