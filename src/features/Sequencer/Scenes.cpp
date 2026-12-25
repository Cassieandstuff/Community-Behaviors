#include "PCH.h"

#include "Scenes.h"

#include "features/Sequence/SequenceModifier.h"

#include <platform/game/Character.h>
#include <platform/thread/Thread.h>

#include <hky/relay/ClipCluster.h>

#include <algorithm>
#include <chrono>
#include <mutex>
#include <unordered_map>

namespace CB::feature::sequencer {

    namespace {

        namespace loc = hky::locomotion;
        using Clock   = std::chrono::steady_clock;

        /// @brief How long a scene waits for every participant's cluster to activate and sample its mark before it is
        ///        aborted: a graph that took the enter event but never reached its cluster would hold the rest forever.
        constexpr auto kJoinTimeout = std::chrono::seconds(5);
        /// @brief How long past the get-to-mark time the walk may take before the clips are released anyway: a
        ///        participant held off its mark (a collision the engine resolves after us) must not stall the scene.
        constexpr float kWalkGrace = 2.0f;

        struct Member {
            RE::ObjectRefHandle handle;
            RE::FormID          id     = 0;
            std::string         role;
            bool                lead   = false;
            bool                synced = false;   ///< StartScene put this actor under animation; the end gives it back
            bool                graphless = false;   ///< SceneMember::placed: joined and marked from the start, never notified
            bool                joined = false;
            bool                marked = false;
            bool                left   = false;
            loc::Bone           startWS, mark;
            loc::MarkWalk       walk;
            std::optional<loc::Bone> pose;
        };

        struct Scene {
            std::vector<Member> members;
            std::string         doneEvent, abortEvent;
            Clock::time_point   started;
            RE::FormID          clock    = 0;      ///< whose steps time the walk: the lead, or the first member with a graph
            float               walked   = 0.0f;   ///< seconds since the marks were placed, by `clock`'s steps
            bool                aligned  = false;
            bool                released = false;
            bool                ending   = false;
            float               clipTime = 0.0f;   ///< `clock`'s clip, as SetClip last gave it
            std::vector<std::pair<float, std::string>> annotations;   ///< `clock`'s animation's
        };

        struct Registry {
            std::mutex                                   lock;
            std::uint32_t                                next = 1;
            std::unordered_map<std::uint32_t, Scene>     scenes;
            std::unordered_map<RE::FormID, std::uint32_t> sceneOf;
        };
        Registry& R()
        {
            static Registry r;
            return r;
        }

        /// @pre R().lock held.
        Scene* Find(RE::FormID ref, Member** me, std::uint32_t* id = nullptr)
        {
            Registry&  r  = R();
            const auto it = r.sceneOf.find(ref);
            if (it == r.sceneOf.end()) return nullptr;
            const auto sc = r.scenes.find(it->second);
            if (sc == r.scenes.end()) return nullptr;
            for (Member& m : sc->second.members)
                if (m.id == ref) {
                    if (me) *me = &m;
                    if (id) *id = it->second;
                    return &sc->second;
                }
            return nullptr;
        }

        void Animate(RE::Actor* actor, bool on)
        {
            actor->SetGraphVariableBool("bIsSynced", on);
            if (auto* controller = actor->GetCharController()) {
                if (on) controller->flags.set(RE::CHARACTER_FLAGS::kNoSim);
                else controller->flags.reset(RE::CHARACTER_FLAGS::kNoSim);
            }
        }

        /// @brief Take scene `id` out of the registry and give everything back: the members still in it get the done
        ///        or abort event, and every actor put under animation is released.
        /// @pre   The game thread; R().lock not held.
        void Finish(std::uint32_t id, bool aborted)
        {
            Scene scene;
            {
                Registry&        r = R();
                std::scoped_lock guard(r.lock);
                const auto       it = r.scenes.find(id);
                if (it == r.scenes.end()) return;
                scene = std::move(it->second);
                r.scenes.erase(it);
                for (const Member& m : scene.members)
                    if (const auto s = r.sceneOf.find(m.id); s != r.sceneOf.end() && s->second == id) r.sceneOf.erase(s);
            }
            const RE::BSFixedString event(aborted ? scene.abortEvent : scene.doneEvent);
            for (const Member& m : scene.members) {
                const RE::NiPointer<RE::TESObjectREFR> ref = m.handle.get();
                if (!ref) continue;
                if (!m.left && !m.graphless) ref->NotifyAnimationGraph(event);
                if (m.synced)
                    if (auto* actor = ref->As<RE::Actor>()) Animate(actor, false);
            }
            LOG_INFO("[sequencer] scene {} {} ({} participant(s))", id, aborted ? "aborted" : "done", scene.members.size());
        }

        /// @pre R().lock held; `scene` not yet ending.
        void EndLater(Scene& scene, std::uint32_t id, bool aborted)
        {
            scene.ending = true;
            if (!platform::thread::OnGameThread([id, aborted] { Finish(id, aborted); }))
                LOG_ERROR("[sequencer] scene {}: no game thread to end it on", id);
        }

        /// @brief Place every participant's mark (re-paired-doors.md A1): the lead keeps its start, the others walk onto
        ///        lead.start × lead.mark⁻¹ × own.mark.
        void Align(Scene& scene)
        {
            const auto lead = std::find_if(scene.members.begin(), scene.members.end(), [](const Member& m) { return m.lead; });
            for (Member& m : scene.members) {
                m.walk.startWS = m.startWS;
                m.walk.endWS   = m.lead || lead == scene.members.end() ? m.startWS
                                                                        : loc::MarkTarget(lead->startWS, lead->mark, m.mark, m.startWS);
                m.walk.lerp    = 0.0f;
                m.walk.atMark  = m.graphless;
            }
            scene.aligned = true;
        }

        /// @brief An actor's packet of scene `id` came back: a failed one ends the scene for all.
        /// @note  The graph's thread.
        void OnReply(std::uint32_t id, RE::FormID ref, const loc::SeqReply& reply)
        {
            if (reply.outcome == loc::SeqReply::Outcome::Done) {
                LOG_INFO("[sequencer] scene {}: {:08X} done", id, ref);
                return;
            }
            LOG_INFO("[sequencer] scene {}: {:08X} failed at step {} ({})", id, ref, reply.step, reply.why);
            Registry&        r = R();
            std::scoped_lock guard(r.lock);
            if (const auto it = r.scenes.find(id); it != r.scenes.end() && !it->second.ending) EndLater(it->second, id, true);
        }

    }  // namespace

    RE::TESObjectREFR* RefOf(const ::hkbCharacter* character)
    {
        const RE::BShkbAnimationGraph* graph = platform::game::GraphOf(character);
        /// @note `holder` is typed Actor in CommonLib, but an object's graph (a door's) holds its own reference there.
        return graph ? reinterpret_cast<RE::TESObjectREFR*>(graph->holder) : nullptr;
    }

    std::string RoleOf(RE::FormID ref)
    {
        Registry&        r = R();
        std::scoped_lock guard(r.lock);
        Member*          me = nullptr;
        return Find(ref, &me) ? me->role : std::string(hky::relay::kSelfRole);
    }

    bool StartScene(const std::vector<SceneMember>& members, const hky::compile::SharedBehavior& shared, std::string_view category)
    {
        const std::optional<std::int32_t> route = shared.RouteOf(category);
        if (members.empty() || !route) return false;
        if (std::all_of(members.begin(), members.end(), [](const SceneMember& m) { return m.placed.has_value(); })) return false;
        std::uint32_t id = 0;
        {
            Registry&        r = R();
            std::scoped_lock guard(r.lock);
            for (const SceneMember& m : members)
                if (!m.ref || r.sceneOf.contains(m.ref->GetFormID())) return false;
            id = r.next++;
            Scene& scene     = r.scenes[id];
            scene.doneEvent  = shared.doneEvent;
            scene.abortEvent = shared.abortEvent;
            scene.started    = Clock::now();
            for (const SceneMember& m : members) {
                Member mm;
                mm.handle = m.ref->GetHandle();
                mm.id     = m.ref->GetFormID();
                mm.role   = m.role;
                mm.lead   = m.lead;
                mm.synced = !m.lead && !m.placed && m.ref->Is(RE::FormType::ActorCharacter);
                if (m.placed) {
                    mm.graphless = true;
                    mm.joined    = true;
                    mm.marked    = true;
                    mm.startWS   = *m.placed;
                }
                if (!m.placed && (m.lead || !scene.clock)) scene.clock = mm.id;
                scene.members.push_back(std::move(mm));
                r.sceneOf[m.ref->GetFormID()] = id;
            }
        }

        const RE::BSFixedString routeVariable(shared.routeVariable);
        const RE::BSFixedString enter(shared.enterEvent);
        std::vector<const SceneMember*> order;
        for (const SceneMember& m : members) order.push_back(&m);
        std::stable_partition(order.begin(), order.end(), [](const SceneMember* m) { return m->lead; });
        bool refused = false;
        for (const SceneMember* m : order) {
            if (m->placed) continue;
            auto* const actor = m->ref->As<RE::Actor>();
            if (actor && shared.listener) {
                const std::string& channel = shared.listener->channel;
                if (!sequence::Listening(actor, channel, category)) {
                    LOG_WARN("[sequencer] scene {}: {:08X} does not listen on '{}' for '{}'; the scene ends", id, actor->GetFormID(),
                             channel, category);
                    refused = true;
                    break;
                }
                if (!m->lead) Animate(actor, true);
                loc::SeqStep step{ std::string(category), 0.0, { { std::string(kRouteField), *route } } };
                step.fields.insert(step.fields.end(), m->fields.begin(), m->fields.end());
                /// @note The scene's id is the sender: a second packet of the same scene goes on from the step playing.
                loc::SeqPacket packet{ id, { std::move(step) },
                                       [id, ref = actor->GetFormID()](const loc::SeqReply& reply) { OnReply(id, ref, reply); } };
                sequence::Send(actor, channel, std::move(packet));
                continue;
            }
            m->ref->SetGraphVariableInt(routeVariable, *route);
            if (!m->lead && actor) Animate(actor, true);
            if (!m->ref->NotifyAnimationGraph(enter)) {
                LOG_WARN("[sequencer] scene {}: {:08X} refused '{}'; the scene ends", id, m->ref->GetFormID(), shared.enterEvent);
                refused = true;
                break;
            }
        }
        if (refused) {
            {
                Registry&        r = R();
                std::scoped_lock guard(r.lock);
                if (auto it = r.scenes.find(id); it != r.scenes.end()) it->second.ending = true;
            }
            Finish(id, true);
            return false;
        }
        LOG_INFO("[sequencer] scene {} started: {} participant(s), '{}' (route {} = {})", id, members.size(), category,
                 shared.routeVariable, *route);
        return true;
    }

    bool Join(RE::FormID ref, const loc::Bone& worldNow)
    {
        Registry&        r = R();
        std::scoped_lock guard(r.lock);
        Member*          me    = nullptr;
        Scene*           scene = Find(ref, &me);
        if (!scene || scene->ending) return false;
        me->joined = true;
        if (!scene->aligned) me->startWS = worldNow;
        return true;
    }

    SceneFrame Step(RE::FormID ref, float dt, float getToMarkTime, float threshold, const loc::Bone& worldNow)
    {
        Registry&        r = R();
        std::scoped_lock guard(r.lock);
        Member*          me    = nullptr;
        std::uint32_t    id    = 0;
        Scene*           scene = Find(ref, &me, &id);
        if (!scene || scene->ending || !me->joined) return {};

        SceneFrame f;
        f.inScene  = true;
        f.needMark = !me->marked;
        if (!scene->aligned) {
            const bool ready = std::all_of(scene->members.begin(), scene->members.end(),
                                           [](const Member& m) { return m.joined && m.marked; });
            if (!ready) {
                if (Clock::now() - scene->started > kJoinTimeout) {
                    LOG_WARN("[sequencer] scene {}: a participant never joined; the scene is aborted", id);
                    EndLater(*scene, id, true);
                    return {};
                }
                f.hold = true;
                return f;
            }
            Align(*scene);
        }
        if (!scene->released) {
            me->walk.Step(dt, getToMarkTime, worldNow, threshold);
            if (me->id == scene->clock) scene->walked += dt;
            scene->released = std::all_of(scene->members.begin(), scene->members.end(), [](const Member& m) { return m.walk.atMark; }) ||
                              scene->walked > getToMarkTime + kWalkGrace;
        }
        f.hold = !scene->released;
        me->pose.reset();
        if (!me->lead && !me->walk.atMark && !scene->released) me->pose = me->walk.Pose();
        f.walkPose = me->pose;
        return f;
    }

    std::optional<loc::Bone> WalkPose(RE::FormID ref)
    {
        Registry&        r = R();
        std::scoped_lock guard(r.lock);
        Member*          me    = nullptr;
        const Scene*     scene = Find(ref, &me);
        return scene && !scene->ending ? me->pose : std::nullopt;
    }

    void SetMark(RE::FormID ref, const loc::Bone& mark)
    {
        Registry&        r = R();
        std::scoped_lock guard(r.lock);
        Member*          me = nullptr;
        if (!Find(ref, &me) || me->marked) return;
        me->mark   = mark;
        me->marked = true;
    }

    std::optional<SceneClock> ClockOf(RE::FormID ref)
    {
        Registry&        r = R();
        std::scoped_lock guard(r.lock);
        Member*          me    = nullptr;
        const Scene*     scene = Find(ref, &me);
        if (!scene || scene->ending) return std::nullopt;
        return SceneClock{ scene->released, scene->clipTime, scene->annotations };
    }

    void SetClip(RE::FormID ref, float localTime, std::vector<std::pair<float, std::string>>* annotations)
    {
        Registry&        r = R();
        std::scoped_lock guard(r.lock);
        Member*          me    = nullptr;
        Scene*           scene = Find(ref, &me);
        if (!scene || scene->clock != ref) return;
        scene->clipTime = localTime;
        if (annotations && scene->annotations.empty()) scene->annotations = std::move(*annotations);
    }

    void Leave(RE::FormID ref)
    {
        Registry&        r = R();
        std::scoped_lock guard(r.lock);
        Member*          me    = nullptr;
        std::uint32_t    id    = 0;
        Scene*           scene = Find(ref, &me, &id);
        if (!scene) return;
        me->left = true;
        if (!scene->ending) EndLater(*scene, id, false);
    }

}  // namespace CB::feature::sequencer
