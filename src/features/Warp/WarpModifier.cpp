#include "PCH.h"

#include "features/Warp/WarpModifier.h"

#include "features/Advanced Controller/CharGraph.h"
#include "features/Advanced Controller/CharMotionMatching.h"
#include "features/Advanced Controller/CharPoseSearchSchema.h"

#include <hky/locomotion/Launch.h>
#include <hky/locomotion/Warp.h>
#include <platform/classes/ClassRegistry.h>
#include <platform/game/Character.h>
#include <Behavior/Behavior/BehaviorGraph/hkbBehaviorGraph.h>
#include <Behavior/Behavior/BehaviorGraph/hkbBehaviorGraphData.h>
#include <Behavior/Behavior/BehaviorGraph/hkbBehaviorGraphStringData.h>
#include <Behavior/Behavior/Character/hkbCharacter.h>
#include <Behavior/Behavior/Event/hkbEventQueue.h>
#include <Behavior/Behavior/Utils/hkbSymbolIdMap.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <format>
#include <cmath>
#include <mutex>
#include <new>
#include <string>
#include <unordered_map>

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

        double Now() { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); }

        /// @brief A clip-shaped warp's playback (`followClip`): the clip it follows, warped onto its target.
        struct Following {
            std::string                                     clip;
            std::shared_ptr<const lc::WarpClip>             motion;   ///< owns what `warper` reads
            lc::Warper                                      warper;
            double                                          end = 0.0;   ///< the window's end, seconds of the clip
            bool                                            lost = false;   ///< the clip stopped playing before the end
        };
        /// @brief The warps running, by actor: written by the graph's thread, read by the physics step.
        struct Board {
            std::mutex                                   lock;
            std::unordered_map<std::uint32_t, Warp>      of;
            std::unordered_map<std::uint32_t, Following> following;
        };
        Board& B()
        {
            static Board* b = new Board;
            return *b;
        }
        void Publish(std::uint32_t form, const Warp& w)
        {
            Board&           b = B();
            std::scoped_lock held(b.lock);
            b.of[form] = w;
        }
        void Withdraw(std::uint32_t form)
        {
            Board&           b = B();
            std::scoped_lock held(b.lock);
            b.of.erase(form), b.following.erase(form);
        }
        void PublishFollowing(std::uint32_t form, const Warp& w, Following f)
        {
            Board&           b = B();
            std::scoped_lock held(b.lock);
            b.of[form] = w, b.following[form] = std::move(f);
        }
        /// @brief Whether `form`'s clip-shaped warp lost its clip before landing.
        bool Lost(std::uint32_t form)
        {
            Board&           b = B();
            std::scoped_lock held(b.lock);
            const auto       it = b.following.find(form);
            return it != b.following.end() && it->second.lost;
        }
        /// @brief Its warp as it stands now, for the modifier: begun or not.
        std::optional<Warp> Seen(std::uint32_t form)
        {
            Board&           b = B();
            std::scoped_lock held(b.lock);
            const auto       it = b.of.find(form);
            return it == b.of.end() ? std::nullopt : std::optional<Warp>(it->second);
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

        /// @brief One modifier's warp: asked for (the start event heard, its bound members not copied yet), or running.
        struct Runtime {
            bool          asked = false, running = false;
            double        askedAt = 0.0;
            /// @brief `followClip`: what its actor played as it was asked, and when: the step's state plays its own clip a moment later.
            std::string   clipAsked;
            double        heardAt = 0.0;
            float         window  = 0.0f;
            std::uint32_t form    = 0;
        };
        /// @brief A warp asked for that the body never flew is let go this long after its window would have ended.
        constexpr double kNeverFlew = 3.0;

        /// @brief The first warps, told once each: enough for a session's climbing (the user's runs), not a flood.
        constexpr int    kTold = 400;
        std::atomic<int> g_told{ 0 };

    }  // namespace

    std::optional<Warp> Fly(std::uint32_t form)
    {
        Board&           b = B();
        std::scoped_lock held(b.lock);
        const auto       it = b.of.find(form);
        if (it == b.of.end() || b.following.contains(form)) return std::nullopt;
        const double now = Now();
        if (it->second.until <= 0.0) it->second.until = now + it->second.window;
        if (it->second.until <= now) return std::nullopt;
        return it->second;
    }

    std::optional<hky::physics::Vec3> Follow(std::uint32_t form, const hky::physics::Vec3& feet, float dt)
    {
        namespace mo = CB::feature::controller::motion;
        mo::Playing playing;
        const bool  plays = mo::PlayingOf(form, playing);
        Board&           b = B();
        std::scoped_lock held(b.lock);
        const auto       f = b.following.find(form);
        const auto       w = b.of.find(form);
        if (f == b.following.end() || w == b.of.end() || f->second.lost || !(dt > 0.0f)) return std::nullopt;
        Following& on = f->second;
        const double now = Now();
        /// @note The graph has gone on to another clip: the warp has nothing to follow, and the step failed.
        if (!plays || playing.clip != on.clip) {
            on.lost = true, w->second.until = now;
            return std::nullopt;
        }
        const double time = (std::min)(playing.time, on.end);
        const lc::WarpPoint root = on.warper.Advance(time);
        if (time >= on.end - 1.0e-4) w->second.until = now;
        else w->second.until = now + (on.end - time) / (std::max)(playing.rate, 0.05f);
        return hky::physics::Vec3{ (root.x - feet.x) / dt, (root.y - feet.y) / dt, (root.z - feet.z) / dt };
    }

    bool RaiseEvent(const ::hkbContext& context, const std::string& name) { return Raise(context, name); }

    bool Carries(std::uint32_t form)
    {
        Board&           b = B();
        std::scoped_lock held(b.lock);
        const auto       it = b.of.find(form);
        return it != b.of.end() && it->second.until > 0.0 && it->second.until > Now();
    }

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
        if (auto* rt = static_cast<Runtime*>(m_runtime); rt && rt->running) Withdraw(rt->form);
        delete static_cast<Runtime*>(m_runtime);
    }

    const ::hkClass* WarpModifier::getClassType() const
    {
        static const auto* const cls = static_cast<const ::hkClass*>(platform::classes::ClassOf(kClassName));
        return cls;
    }

    void WarpModifier::activate(const ::hkbContext&)
    {
        if (!m_runtime) m_runtime = new Runtime;
        /// @note With no start event it begins as it is activated (a state that is the warp).
        if (Text(m_startEvent).empty()) static_cast<Runtime*>(m_runtime)->asked = true;
    }

    void WarpModifier::handleEvent(const ::hkbContext& context, const ::hkbEvent e)
    {
        auto* rt = static_cast<Runtime*>(m_runtime);
        if (!rt || Text(m_startEvent).empty()) return;
        const ::hkbBehaviorGraph*           graph = nullptr;
        const ::hkbBehaviorGraphStringData* names = NamesOf(context, graph);
        const int                           id    = e.getId();
        if (!names || id < 0 || id >= names->m_eventNames.getSize()) return;
        if (const char* n = names->m_eventNames[id].cString(); n && Text(m_startEvent) == n) {
            rt->asked = true, rt->heardAt = Now(), rt->clipAsked.clear();
            namespace mo = CB::feature::controller::motion;
            mo::Playing playing;
            if (const RE::Actor* actor = platform::game::ActorOf(context.m_character); actor && mo::PlayingOf(actor->GetFormID(), playing)) rt->clipAsked = playing.clip;
        }
    }

    /// @note Asked on its event, begun at the next update: the variables the sender set with the event reach the bound members
    ///       only when this node's bindings are copied, at its update.
    void WarpModifier::update(const ::hkbContext& context, ::hkReal)
    {
        if (!m_runtime) m_runtime = new Runtime;
        auto*      rt    = static_cast<Runtime*>(m_runtime);
        RE::Actor* actor = platform::game::ActorOf(context.m_character);
        if (!actor) return;
        const double now = Now();
        /// @brief How long a clip warp waits for its state's clip to show, before it follows whatever plays.
        constexpr double kClipShows = 0.3;
        namespace mo = CB::feature::controller::motion;
        mo::Playing showing;
        const bool  shows = rt->asked && m_followClip && mo::PlayingOf(actor->GetFormID(), showing);
        /// @note It waits for a step state's own clip: what the locomotion's search or the state she leaves shows is no step's.
        const bool  waits = rt->asked && m_followClip && (!shows || showing.clip == rt->clipAsked || !showing.traversal) && now - rt->heardAt < kClipShows;
        if (rt->asked && m_followClip && !waits) {
            rt->asked = false;
            if (rt->running) Withdraw(rt->form), rt->running = false;
            const std::string why = BeginFollowing(*actor, now);
            if (!why.empty()) {
                if (g_told.fetch_add(1) < kTold) LOG_INFO("warp: '{}' refuses {} a clip's warp onto ({:.0f}, {:.0f}, {:.0f}): {}", Text(m_name), actor->GetName(), m_target(0), m_target(1), m_target(2), why);
                Raise(context, Text(m_failEvent));
            } else rt->running = true, rt->askedAt = now, rt->window = m_window, rt->form = actor->GetFormID();
        }
        if (rt->asked && !m_followClip) {
            rt->asked = false;
            const RE::NiPoint3       p  = actor->GetPosition();
            const hky::physics::Vec3 at{ p.x, p.y, p.z }, to{ m_target(0), m_target(1), m_target(2) };
            const hky::physics::Vec3 v  = lc::AirWarpVelocity(at, to, m_window, lc::LaunchTunables{}.riseGravity, 0.0f);
            const float              speed = std::sqrt(v.x * v.x + v.y * v.y + v.z * v.z);
            if (m_window <= 0.0f || (m_maxSpeed > 0.0f && speed > m_maxSpeed)) {
                if (g_told.fetch_add(1) < kTold)
                    LOG_INFO("warp: '{}' refuses {} a landing at ({:.0f}, {:.0f}, {:.0f}) in {:.2f} s: a launch of {:.0f} (most {:.0f})", Text(m_name),
                             actor->GetName(), to.x, to.y, to.z, m_window, speed, m_maxSpeed);
                if (rt->running) Withdraw(rt->form), rt->running = false;
                Raise(context, Text(m_failEvent));
            } else {
                rt->running = true, rt->askedAt = now, rt->window = m_window, rt->form = actor->GetFormID();
                Publish(rt->form, { to, m_useFacing ? std::optional<float>(m_facing) : std::nullopt, m_window, 0.0 });
                if (g_told.fetch_add(1) < kTold)
                    LOG_INFO("warp: '{}' lands {} on ({:.0f}, {:.0f}, {:.0f}) in {:.2f} s, {:.0f} away, a launch of {:.0f}", Text(m_name), actor->GetName(), to.x,
                             to.y, to.z, m_window, std::hypot(to.x - at.x, to.y - at.y, to.z - at.z), speed);
            }
        }
        float left = 0.0f;
        if (rt->running) {
            const std::optional<Warp> w = Seen(rt->form);
            if (!w) rt->running = false;
            else if (w->until > 0.0 && now >= w->until) {
                rt->running = false;
                const bool lost = Lost(rt->form);
                Withdraw(rt->form);
                if (lost && g_told.fetch_add(1) < kTold) LOG_INFO("warp: '{}' loses {}'s clip before it lands", Text(m_name), actor->GetName());
                Raise(context, Text(lost ? m_failEvent : m_doneEvent));
            } else if (w->until <= 0.0 && now - rt->askedAt > rt->window + kNeverFlew) {
                rt->running = false;
                Withdraw(rt->form);
                if (g_told.fetch_add(1) < kTold) LOG_INFO("warp: '{}' lets {}'s warp go: the body never left the ground", Text(m_name), actor->GetName());
            } else left = w->until > 0.0 ? static_cast<float>(w->until - now) : rt->window;
        }
        m_left   = left;
        m_active = rt->running;
        /// @note CB's class registration states no output role, so Havok copies no member back.
        namespace ch = CB::feature::controller;
        if (const std::string v = ch::motion::BoundVariable(context, *this, "left"); !v.empty()) ch::SetGraphFloat(actor, v, m_left);
        if (const std::string v = ch::motion::BoundVariable(context, *this, "active"); !v.empty()) ch::SetGraphBool(actor, v, m_active);
    }

    void WarpModifier::deactivate(const ::hkbContext&)
    {
        auto* rt = static_cast<Runtime*>(m_runtime);
        if (!rt) return;
        if (rt->running) Withdraw(rt->form);
        rt->running = rt->asked = false;
        m_left = 0.0f, m_active = false;
    }

    std::string WarpModifier::BeginFollowing(RE::Actor& actor, double now)
    {
        namespace mo = CB::feature::controller::motion;
        mo::Playing         playing;
        const std::uint32_t form = actor.GetFormID();
        if (!mo::PlayingOf(form, playing)) {
            mo::Playing last;
            return mo::PlayingOf(form, last, 1.0e9) ? std::format("it plays no clip of a pose search node (the last, '{}', {:.2f} s ago)", last.clip, last.ago)
                                                    : std::string("the pose search node she is in shows no clip (its search found none)");
        }
        if (!playing.traversal) return std::format("she plays '{}', no step state's clip", playing.clip);
        const auto motion = mo::ClipMotionOf(playing.clip);
        if (!motion) return std::format("no motion for '{}'", playing.clip);
        const double length = static_cast<double>(motion->rootPositions.size() / 3 - 1) * motion->dt;
        const double start  = std::clamp(playing.time, 0.0, length);
        const double end    = m_window > 0.0f ? (std::min)(start + m_window, length) : length;
        if (end <= start + 1.0e-3) return std::format("'{}' is at its end", playing.clip);
        const float        rate    = (std::max)(playing.rate, 0.05f);
        const RE::NiPoint3 p       = actor.GetPosition();
        const float        heading = actor.GetAngleZ();
        Following f;
        f.clip   = playing.clip, f.end = end;
        f.motion = std::make_shared<const lc::WarpClip>(lc::WithPointWindow(*motion, static_cast<float>(start), static_cast<float>(end), 1.0f));
        lc::WarpTargets to;
        to.havePoint = true, to.point = { m_target(0), m_target(1), m_target(2) };
        /// @note With no facing asked it ends as the clip itself turns.
        to.pointYaw = m_useFacing ? m_facing : heading + lc::ClipYawAt(*f.motion, end) - lc::ClipYawAt(*f.motion, start);
        /// @note Refused where the warp would add more than `maxSpeed` to the clip's own going: where the clip alone lands, against the target.
        lc::Warper alone;
        alone.Begin(*f.motion, start, p.x, p.y, p.z, heading, {});
        const lc::WarpPoint own     = alone.Advance(end);
        const double        seconds = (end - start) / rate;
        const float         added   = static_cast<float>(std::hypot(to.point.x - own.x, to.point.y - own.y, to.point.z - own.z) / seconds);
        if (m_maxSpeed > 0.0f && added > m_maxSpeed) return std::format("it would add {:.0f}/s to '{}' (most {:.0f})", added, playing.clip, m_maxSpeed);
        f.warper.Begin(*f.motion, start, p.x, p.y, p.z, heading, to);
        PublishFollowing(form, { { to.point.x, to.point.y, to.point.z }, m_useFacing ? std::optional<float>(m_facing) : std::nullopt, static_cast<float>(seconds), now + seconds },
                         std::move(f));
        if (g_told.fetch_add(1) < kTold)
            LOG_INFO("warp: '{}' follows {}'s '{}' from {:.2f} to {:.2f} s onto ({:.0f}, {:.0f}, {:.0f}), adding {:.0f}/s to it", Text(m_name), actor.GetName(), playing.clip,
                     start, end, to.point.x, to.point.y, to.point.z, added);
        return {};
    }

    ::hkbNode* WarpModifier::cloneNode(::hkbBehaviorGraph&) const { return new WarpModifier(*this); }

}  // namespace CB::feature::warp
