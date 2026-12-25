#include "PCH.h"

#include "features/Path/PathObject.h"
#include "features/Path/PathWalk.h"

#include "features/Advanced Controller/CharGraph.h"
#include "features/Advanced Controller/CharMotionMatching.h"
#include "features/Advanced Controller/CharPoseSearchSchema.h"
#include "features/Attach/AttachModifier.h"
#include "features/Warp/WarpModifier.h"

#include <platform/classes/ClassRegistry.h>
#include <platform/game/Character.h>
#include <hky/locomotion/PathHold.h>

#include <Behavior/Behavior/BehaviorGraph/hkbBehaviorGraph.h>
#include <Behavior/Behavior/BehaviorGraph/hkbBehaviorGraphData.h>
#include <Behavior/Behavior/BehaviorGraph/hkbBehaviorGraphStringData.h>
#include <Behavior/Behavior/Character/hkbCharacter.h>
#include <Behavior/Behavior/Utils/hkbSymbolIdMap.h>
#include <Behavior/Behavior/Variables/hkbVariableInfo.h>
#include <Behavior/Behavior/Variables/hkbVariableValueSet.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <mutex>
#include <new>
#include <string>
#include <format>
#include <optional>
#include <vector>

namespace CB::feature::path {

    namespace {

        namespace lc = hky::locomotion;

        constexpr const char* kPathClassName     = "CBPath";
        constexpr const char* kModifierClassName = "CBPathModifier";

        void FinishPath(void* object)
        {
            if (object) new (object) PathObject(::hkFinishLoadedObjectFlag{});
        }
        void CleanupPath(void* object) { static_cast<PathObject*>(object)->~PathObject(); }
        const void* PathVtable()
        {
            alignas(PathObject) unsigned char scratch[sizeof(PathObject)] = {};
            FinishPath(scratch);
            return *reinterpret_cast<const void* const*>(scratch);
        }
        void FinishModifier(void* object)
        {
            if (object) new (object) PathModifier(::hkFinishLoadedObjectFlag{});
        }
        void CleanupModifier(void* object) { static_cast<PathModifier*>(object)->~PathModifier(); }
        const void* ModifierVtable()
        {
            alignas(PathModifier) unsigned char scratch[sizeof(PathModifier)] = {};
            FinishModifier(scratch);
            return *reinterpret_cast<const void* const*>(scratch);
        }
        /// @note Registered whatever the flags: a behavior holding these classes must load.
        [[maybe_unused]] const bool s_pathDeclared     = platform::classes::Declare({ kPathClassName, sizeof(PathObject), &FinishPath, &CleanupPath, &PathVtable });
        [[maybe_unused]] const bool s_modifierDeclared = platform::classes::Declare(
            { kModifierClassName, sizeof(PathModifier), &FinishModifier, &CleanupModifier, &ModifierVtable });

        double Now() { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); }

        /// @brief CB's own paths: those in use, and those replaced, freed once a binding can no longer hold them.
        /// @note  A binding copies the variable into a member at the node's update, and the member is read only in that update; a few
        ///        seconds is long past any frame that could still read one.
        struct Owned {
            std::mutex                                 lock;
            std::vector<PathObject*>                   live;
            std::vector<std::pair<PathObject*, double>> retired;
        };
        Owned& O()
        {
            static Owned* o = new Owned;
            return *o;
        }
        constexpr double kKept = 3.0;

        /// @brief Step 1's first sightings, once each: where a path stops on its way from a leap to the modifier.
        std::atomic<int> g_writes{ 0 }, g_activations{ 0 }, g_updates{ 0 };

        void Free(PathObject* p)
        {
            p->~PathObject();
            ::operator delete(p, std::align_val_t{ alignof(PathObject) });
        }

        /// @brief Retires `p` if it is one of CB's, and frees those retired long enough.
        void Retire(const ::hkReferencedObject* p)
        {
            Owned&           o = O();
            std::scoped_lock held(o.lock);
            const double     now = Now();
            if (p)
                if (const auto it = std::find(o.live.begin(), o.live.end(), p); it != o.live.end()) o.retired.push_back({ *it, now }), o.live.erase(it);
            std::erase_if(o.retired, [&](const auto& r) {
                if (now - r.second < kKept) return false;
                Free(r.first);
                return true;
            });
        }

        /// @brief `context`'s graph, the POINTER variable `variable` in it, and the value set that holds its object.
        struct Slot {
            ::hkbVariableValueSet* values  = nullptr;
            int                    variant = -1;   ///< its index in the variant values
        };
        Slot SlotOf(const ::hkbContext& context, std::string_view variable)
        {
            Slot                     out;
            const ::hkbBehaviorGraph* graph = context.m_behavior ? context.m_behavior : (context.m_character ? context.m_character->m_behaviorGraph.val() : nullptr);
            const ::hkbBehaviorGraphData* data = graph ? graph->m_data.val() : nullptr;
            const ::hkbBehaviorGraphStringData* names = data ? data->m_stringData.val() : nullptr;
            if (!names || !graph->m_variableValueSet) return out;
            int index = -1;
            for (int i = 0; i < names->m_variableNames.getSize() && index < 0; ++i)
                if (const char* n = names->m_variableNames[i].cString(); n && variable == n) index = i;
            if (index < 0 || index >= data->m_variableInfos.getSize() || data->m_variableInfos[index].m_type != ::hkbVariableInfo::VARIABLE_TYPE_POINTER) return out;
            /// @note The value set is indexed as the event queue is: a nested graph's own index goes through its map.
            if (const ::hkbSymbolIdMap* map = graph->m_variableIdMap.val()) index = map->m_internalToExternalMap[index];
            ::hkbVariableValueSet* values = graph->m_variableValueSet;
            if (index < 0 || index >= values->m_wordVariableValues.getSize()) return out;
            const int variant = values->m_wordVariableValues[index].m_value;
            if (variant < 0 || variant >= values->m_variantVariableValues.getSize()) return out;
            out.values = values, out.variant = variant;
            return out;
        }

        std::atomic<int> g_holds{ 0 };

        /// @brief One path modifier's.
        struct Runtime {
            const PathObject* seen  = nullptr;   ///< the path it last saw: the log tells only what changed
            bool              told  = false;
            bool              quiet = false;     ///< the last update moved nobody, and its variables say so
            lc::PathHold      hold;
            /// @name The walk it asked for
            /// @{
            bool               walks    = false;
            std::uint32_t      turn     = 0;     ///< the question's number, 0 none
            std::uint32_t      prepared = 0;     ///< walk::Prepared then
            hky::physics::Vec3 goal;
            const PathObject*  along = nullptr;  ///< with no goal: the path it goes
            bool               wrote = false;    ///< the way found is in its path variable
            /// @}
        };

        /// @brief The bodies held to paths, by actor: begun and ended by the graph's thread, carried by the physics step.
        lc::PathRides& Rides()
        {
            static auto* r = new lc::PathRides;
            return *r;
        }

        /// @brief What `form` plays now, for what follows a clip.
        lc::ClipNow Plays(std::uint32_t form)
        {
            namespace mo = CB::feature::controller::motion;
            lc::ClipNow out;
            mo::Playing p;
            if (!mo::PlayingOf(form, p)) return out;
            out.motion = mo::ClipMotionOf(p.clip);
            out.clip = std::move(p.clip), out.time = p.time, out.rate = p.rate, out.traversal = p.traversal;
            return out;
        }

        bool IsPath(const ::hkReferencedObject* object)
        {
            return object && object->getClassType() == static_cast<const ::hkClass*>(platform::classes::ClassOf(kPathClassName));
        }
        const char* Text(const ::hkStringPtr& s) { return s.cString() ? s.cString() : ""; }

    }  // namespace

    /// @warning The array is finish-constructed too: default-constructed, it would zero what the graph just loaded.
    PathObject::PathObject(::hkFinishLoadedObjectFlag flag) : hkReferencedObject(flag), m_points(flag) { m_runtime = nullptr; }

    PathObject::~PathObject() { delete static_cast<std::shared_ptr<const lc::Path>*>(m_runtime); }

    const ::hkClass* PathObject::getClassType() const
    {
        static const auto* const cls = static_cast<const ::hkClass*>(platform::classes::ClassOf(kPathClassName));
        return cls;
    }

    std::shared_ptr<const lc::Path> PathObject::Path() const
    {
        if (auto* kept = static_cast<std::shared_ptr<const lc::Path>*>(m_runtime)) return *kept;
        /// @note An authored path: built once from its points. Its graph's thread is the one that reads it.
        std::vector<lc::PathPoint> points;
        points.reserve(static_cast<std::size_t>(m_points.getSize()));
        for (int i = 0; i < m_points.getSize(); ++i) {
            const ::hkVector4& v = m_points[i];
            points.push_back(lc::PointOfRow({ v(0), v(1), v(2), v(3) }));
        }
        auto made = std::make_shared<const lc::Path>(std::move(points), static_cast<bool>(m_closed));
        const_cast<PathObject*>(this)->m_runtime = new std::shared_ptr<const lc::Path>(made);
        return made;
    }

    PathObject* Make(std::shared_ptr<const lc::Path> path)
    {
        if (!path) return nullptr;
        void* memory = ::operator new(sizeof(PathObject), std::align_val_t{ alignof(PathObject) });
        std::memset(memory, 0, sizeof(PathObject));
        auto* p = new (memory) PathObject(::hkFinishLoadedObjectFlag{});
        /// @note Size 0: Havok counts no references on it and never frees it; CB does (Retire).
        p->m_memSizeAndFlags = 0;
        p->m_referenceCount  = 1;
        p->m_closed          = path->Closed();
        p->m_points.setSize(static_cast<int>(path->Points().size()));
        for (std::size_t i = 0; i < path->Points().size(); ++i) {
            const lc::PathRow row = lc::RowOfPoint(path->Points()[i]);
            p->m_points[static_cast<int>(i)].set(row[0], row[1], row[2], row[3]);
        }
        p->m_runtime = new std::shared_ptr<const lc::Path>(std::move(path));
        Owned&           o = O();
        std::scoped_lock held(o.lock);
        o.live.push_back(p);
        return p;
    }

    bool Write(const ::hkbContext& context, std::string_view variable, std::shared_ptr<const lc::Path> path)
    {
        const Slot slot = SlotOf(context, variable);
        if (!slot.values) {
            if (g_writes.fetch_add(1) < 3) LOG_WARN("path: no POINTER variable '{}' in the graph the path was written from", variable);
            return false;
        }
        PathObject*                 made = Make(std::move(path));
        const ::hkReferencedObject* was  = slot.values->m_variantVariableValues[slot.variant].val();
        slot.values->m_variantVariableValues[slot.variant] = made;
        Retire(was);
        if (g_writes.fetch_add(1) < 3)
            LOG_INFO("path: written into '{}' (variant {}), {} point(s); it held {}", variable, slot.variant, made->m_points.getSize(), was ? "something" : "nothing");
        return true;
    }

    bool Put(const ::hkbContext& context, std::string_view variable, ::hkReferencedObject* object)
    {
        const Slot slot = SlotOf(context, variable);
        if (!slot.values) return false;
        const ::hkReferencedObject* was = slot.values->m_variantVariableValues[slot.variant].val();
        slot.values->m_variantVariableValues[slot.variant] = object;
        Retire(was);
        return true;
    }

    const PathObject* Read(const ::hkbContext& context, std::string_view variable)
    {
        const Slot slot = SlotOf(context, variable);
        if (!slot.values) return nullptr;
        const ::hkReferencedObject* value = slot.values->m_variantVariableValues[slot.variant].val();
        return IsPath(value) ? static_cast<const PathObject*>(value) : nullptr;
    }

    /// @note Bit 2 of m_userData: it has no modify of its own, and is passed over there.
    /// @warning The string members are finish-constructed too: default-constructed, they would zero what the graph just loaded.
    PathModifier::PathModifier(::hkFinishLoadedObjectFlag flag) : hkbModifier(flag), m_endEvent(flag), m_failEvent(flag), m_brokeEvent(flag)
    {
        m_userData |= 2;
        m_runtime = nullptr;
    }

    PathModifier::PathModifier(const PathModifier& other)
    :   hkbModifier(other),
        m_path(other.m_path),
        m_length(0.0f),
        m_offset(other.m_offset),
        m_endEvent(other.m_endEvent),
        m_nearEnd(other.m_nearEnd),
        m_along(0.0f),
        m_left(0.0f),
        m_active(false),
        m_hold(other.m_hold),
        m_walk(other.m_walk),
        m_breaks(other.m_breaks),
        m_goalHandle(other.m_goalHandle),
        m_goal(other.m_goal),
        m_offsetIn(other.m_offsetIn),
        m_failEvent(other.m_failEvent),
        m_brokeEvent(other.m_brokeEvent),
        m_goalFacing(other.m_goalFacing),
        m_longest(other.m_longest),
        m_hand(0),
        m_useGoal(other.m_useGoal),
        m_runtime(nullptr)
    {
        m_userData |= 2;
    }

    PathModifier::~PathModifier()
    {
        auto* rt = static_cast<Runtime*>(m_runtime);
        if (!rt) return;
        rt->hold.Leave(Rides());
        if (rt->walks) walk::Let(rt->turn);
        delete rt;
    }

    std::optional<hky::physics::Vec3> Hold(std::uint32_t form, const hky::physics::Vec3& feet, float dt)
    {
        return Rides().Holds(form) ? Rides().Step(form, feet, dt, Plays(form)) : std::nullopt;
    }

    std::optional<float> Facing(std::uint32_t form) { return Rides().Facing(form); }

    const ::hkClass* PathModifier::getClassType() const
    {
        static const auto* const cls = static_cast<const ::hkClass*>(platform::classes::ClassOf(kModifierClassName));
        return cls;
    }

    void PathModifier::activate(const ::hkbContext& context)
    {
        if (!m_runtime) m_runtime = new Runtime;
        if (g_activations.fetch_add(1) < 3) {
            const RE::Actor* actor = platform::game::ActorOf(context.m_character);
            LOG_INFO("path: '{}' activates for {}", m_name.cString() ? m_name.cString() : "", actor ? actor->GetName() : "no actor");
        }
    }

    void PathModifier::update(const ::hkbContext& context, ::hkReal)
    {
        namespace ch = CB::feature::controller;
        if (!m_runtime) m_runtime = new Runtime;
        auto*      rt    = static_cast<Runtime*>(m_runtime);
        RE::Actor* actor = platform::game::ActorOf(context.m_character);
        if (g_updates.fetch_add(1) < 3) LOG_INFO("path: '{}' updates for {}", Text(m_name), actor ? actor->GetName() : "no actor");
        if (!actor) return;
        /// @note What the binding copied in, if it is a path at all: a member is only as good as Havok's copy of the variable.
        const PathObject* bound = IsPath(m_path) ? m_path : nullptr;
        /// @note Every character's graph has these nodes, and nearly all of them move nobody: nothing new to say, then.
        if (rt->quiet && !m_hold && !m_walk && bound == rt->seen) return;
        const auto p = bound ? bound->Path() : nullptr;
        if (actor->IsPlayerRef() && (!rt->told || bound != rt->seen)) {
            rt->told                   = true;
            const std::string variable = ch::motion::BoundVariable(context, *this, "path");
            const PathObject* held     = variable.empty() ? nullptr : Read(context, variable);
            LOG_INFO("path: '{}' in her graph: bound to '{}'; the binding gives {}; the variable holds {}", Text(m_name), variable.empty() ? std::string("nothing") : variable,
                     bound ? std::format("a path of {} point(s), {:.0f} long", p ? p->Points().size() : 0, p ? p->Length() : 0.0f) : std::string(m_path ? "something not a path" : "none"),
                     held ? std::format("a path of {} point(s)", held->m_points.getSize()) : std::string("none"));
        }
        rt->seen = bound;

        const RE::NiPoint3 at = actor->GetPosition();
        lc::PathHold::In   in;
        in.body = actor->GetFormID(), in.path = p, in.hold = m_hold, in.nearEnd = m_nearEnd;
        in.feet = { at.x, at.y, at.z }, in.offset = { m_offset(0), m_offset(1), m_offset(2) };
        const auto said = rt->hold.Update(Rides(), in);
        m_length = said.length, m_active = said.active, m_along = said.along, m_left = said.left;
        if (said.took && g_holds.fetch_add(1) < 200)
            LOG_INFO("path: '{}' holds {} to a path of {} point(s), {:.0f} long", Text(m_name), actor->GetName(), p->Points().size(), m_length);
        if (said.ended) CB::feature::warp::RaiseEvent(context, Text(m_endEvent));
        Walk(context, *actor, bound);
        rt->quiet = !m_hold && !m_walk;

        /// @note CB's class registration states no output role, so Havok copies no member back.
        const auto out = [&](std::string_view member, auto&& set) {
            if (const std::string v = ch::motion::BoundVariable(context, *this, member); !v.empty()) set(v);
        };
        out("length", [&](const std::string& v) { ch::SetGraphFloat(actor, v, m_length); });
        out("along", [&](const std::string& v) { ch::SetGraphFloat(actor, v, m_along); });
        out("left", [&](const std::string& v) { ch::SetGraphFloat(actor, v, m_left); });
        out("active", [&](const std::string& v) { ch::SetGraphBool(actor, v, m_active); });
        out("hand", [&](const std::string& v) { ch::SetGraphInt(actor, v, m_hand); });
    }

    /// @brief `walk`: asks for the way when the goal is another than the last, puts the way found into its path variable, and raises what came of it.
    /// @note  Hers only: an NPC's walk is nav-ai's, and fails here.
    void PathModifier::Walk(const ::hkbContext& context, RE::Actor& actor, const PathObject* bound)
    {
        auto*      rt    = static_cast<Runtime*>(m_runtime);
        const auto raise = [&](const ::hkStringPtr& event, const char* what) {
            static std::atomic<int> lines{ 0 };
            if (lines.fetch_add(1) < 200) LOG_INFO("path: '{}' {}, raises '{}'", Text(m_name), what, Text(event));
            CB::feature::warp::RaiseEvent(context, Text(event));
        };
        if (rt->walks && rt->turn) {
            const auto told = walk::Tell(rt->turn);
            if (told.arrived) raise(m_endEvent, "has walked her there");
            if (told.failed) raise(m_failEvent, "can't get her there");
            if (told.broke) raise(m_brokeEvent, "is broken off by her stick");
        }
        if (!m_walk) {
            if (std::exchange(rt->walks, false)) walk::Let(std::exchange(rt->turn, 0u)), m_hand = 0;
            return;
        }
        if (!actor.IsPlayerRef()) {
            if (!std::exchange(rt->walks, true)) raise(m_failEvent, "walks only the player");
            return;
        }
        const hky::physics::Vec3 goal{ m_goal(0), m_goal(1), m_goal(2) };
        const std::uint32_t      prepared = walk::Prepared();
        /// @note With no goal, the path it is given is the way; with one, that variable is where the way found goes.
        const bool other = m_useGoal ? goal.x != rt->goal.x || goal.y != rt->goal.y || goal.z != rt->goal.z : bound != rt->along;
        if (!rt->walks || other || prepared != rt->prepared) {
            rt->walks = true, rt->goal = goal, rt->along = bound, rt->prepared = prepared, rt->wrote = false;
            if (m_useGoal) {
                walk::Wish wish;
                wish.goal = { goal, m_goalFacing }, wish.longest = m_longest, wish.breaks = m_breaks;
                if (const attach::OffsetObject* offset = attach::AsOffset(m_offsetIn)) wish.offset = offset->Offset();
                else {
                    wish.offset.hand = lc::OffsetHand::None;
                    static std::atomic<bool> told{ false };
                    if (!told.exchange(true)) LOG_WARN("path: '{}' is given no offset, so she is sent onto the goal itself", Text(m_name));
                }
                rt->turn = walk::Ask(actor, wish);
            } else {
                const auto   p = bound ? bound->Path() : nullptr;
                lc::StandWay way;
                way.why = "it has no path";
                if (p && !p->Empty()) {
                    const RE::NiPoint3 at = actor.GetPosition();
                    way.corners.push_back({ at.x, at.y, at.z });
                    for (const lc::PathPoint& point : p->Points()) way.corners.push_back(point.at);
                    const lc::PathPlace end = p->At(p->Length());
                    way.stand               = lc::Stand{ end.at, end.facing };
                }
                rt->turn = walk::Go(std::move(way), m_breaks);
            }
        }
        const walk::Now now = walk::State();
        const auto      way = walk::Corners(rt->turn);
        if (!way) return;
        m_active = true, m_left = now.left, m_hand = static_cast<::hkInt8>(now.to.hand == lc::Hand::Left ? lc::OffsetHand::Left : now.to.hand == lc::Hand::Right ? lc::OffsetHand::Right : lc::OffsetHand::None);
        m_along  = (std::max)(0.0f, m_length - m_left);
        if (rt->wrote || !m_useGoal) return;
        rt->wrote = true;
        std::vector<lc::PathPoint> points;
        points.reserve(way->size());
        for (const hky::physics::Vec3& c : *way) points.push_back({ c });
        if (!points.empty()) points.back().facing = now.to.facing;
        if (const std::string v = CB::feature::controller::motion::BoundVariable(context, *this, "path"); !v.empty())
            Write(context, v, std::make_shared<const lc::Path>(std::move(points)));
    }

    void PathModifier::deactivate(const ::hkbContext&)
    {
        m_active = false;
        auto* rt = static_cast<Runtime*>(m_runtime);
        if (!rt) return;
        rt->hold.Leave(Rides());
        if (std::exchange(rt->walks, false)) walk::Let(std::exchange(rt->turn, 0u));
        rt->quiet = false;
    }

    ::hkbNode* PathModifier::cloneNode(::hkbBehaviorGraph&) const { return new PathModifier(*this); }

}  // namespace CB::feature::path
