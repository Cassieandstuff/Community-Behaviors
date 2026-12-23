#include "PCH.h"

#include "features/Path/PathObject.h"

#include "features/Advanced Controller/CharGraph.h"
#include "features/Advanced Controller/CharMotionMatching.h"
#include "features/Advanced Controller/CharPoseSearchSchema.h"
#include "features/Warp/WarpModifier.h"

#include <platform/classes/ClassRegistry.h>
#include <platform/game/Character.h>
#include <Behavior/Behavior/BehaviorGraph/hkbBehaviorGraph.h>
#include <Behavior/Behavior/BehaviorGraph/hkbBehaviorGraphData.h>
#include <Behavior/Behavior/BehaviorGraph/hkbBehaviorGraphStringData.h>
#include <Behavior/Behavior/Character/hkbCharacter.h>
#include <Behavior/Behavior/Utils/hkbSymbolIdMap.h>
#include <Behavior/Behavior/Variables/hkbVariableInfo.h>
#include <Behavior/Behavior/Variables/hkbVariableValueSet.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <limits>
#include <mutex>
#include <new>
#include <string>
#include <format>
#include <optional>
#include <unordered_map>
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

        /// @brief One path modifier's: what it last said, so the log tells only what changed.
        std::atomic<int> g_holds{ 0 };

        struct Runtime {
            const PathObject* seen = nullptr;
            bool              told = false;
            std::uint32_t     form = 0;            ///< whom it holds, 0 none
            const PathObject* holding = nullptr;   ///< ... to which path
            bool              raised = false;      ///< its end event, once
        };

        /// @brief The bodies held to paths, by actor: begun and ended by the graph's thread, carried by the physics step.
        struct Riding {
            lc::PathRide ride;
            std::string  clip;           ///< what it played at the last step
            double       time = -1.0;    ///< ... and how far into it
        };
        struct Rides {
            std::mutex                                lock;
            std::unordered_map<std::uint32_t, Riding> of;
        };
        Rides& Q()
        {
            static Rides* r = new Rides;
            return *r;
        }
        void Mount(std::uint32_t form, std::shared_ptr<const lc::Path> path, const hky::physics::Vec3& feet, const hky::physics::Vec3& offset)
        {
            Riding r;
            r.ride.Begin(std::move(path), feet, offset);
            Rides&           q = Q();
            std::scoped_lock held(q.lock);
            q.of[form] = std::move(r);
        }
        void Dismount(std::uint32_t form)
        {
            Rides&           q = Q();
            std::scoped_lock held(q.lock);
            q.of.erase(form);
        }
        /// @brief Where `form` is along its path and how far it has to go.
        bool Where(std::uint32_t form, float& along, float& left)
        {
            Rides&           q = Q();
            std::scoped_lock held(q.lock);
            const auto       it = q.of.find(form);
            if (it == q.of.end()) return false;
            along = it->second.ride.Along(), left = it->second.ride.Left();
            return true;
        }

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
            lc::PathPoint      p;
            p.at = { v(0), v(1), v(2) };
            if (std::isfinite(v(3))) p.facing = v(3);
            points.push_back(p);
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
            const lc::PathPoint& pt = path->Points()[i];
            p->m_points[static_cast<int>(i)].set(pt.at.x, pt.at.y, pt.at.z, pt.facing.value_or(std::numeric_limits<float>::quiet_NaN()));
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

    const PathObject* Read(const ::hkbContext& context, std::string_view variable)
    {
        const Slot slot = SlotOf(context, variable);
        if (!slot.values) return nullptr;
        const ::hkReferencedObject* value = slot.values->m_variantVariableValues[slot.variant].val();
        return value && value->getClassType() == static_cast<const ::hkClass*>(platform::classes::ClassOf(kPathClassName)) ? static_cast<const PathObject*>(value) : nullptr;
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
        if (auto* rt = static_cast<Runtime*>(m_runtime); rt && rt->form) Dismount(rt->form);
        delete static_cast<Runtime*>(m_runtime);
    }

    std::optional<hky::physics::Vec3> Hold(std::uint32_t form, const hky::physics::Vec3& feet, float dt)
    {
        namespace mo = CB::feature::controller::motion;
        if (!(dt > 0.0f)) return std::nullopt;
        mo::Playing playing;
        const bool  plays  = mo::PlayingOf(form, playing);
        const auto  motion = plays ? mo::ClipMotionOf(playing.clip) : nullptr;
        Rides&           q = Q();
        std::scoped_lock held(q.lock);
        const auto       it = q.of.find(form);
        if (it == q.of.end() || !it->second.ride.Active()) return std::nullopt;
        Riding&       r = it->second;
        hky::physics::Vec3 travel{};
        /// @note The clip's root from the last step to now, in the world: its own frame turned to the path's facing. A loop that came
        ///       round goes on from its start; another clip than the last moves nothing this step.
        if (motion && r.clip == playing.clip && r.time >= 0.0) {
            const double   length = static_cast<double>(motion->rootPositions.size() / 3 - 1) * motion->dt;
            lc::WarpPoint  d{};
            const auto     add = [&](double a, double b) {
                const lc::WarpPoint p0 = lc::ClipRootAt(*motion, a), p1 = lc::ClipRootAt(*motion, b);
                d.x += p1.x - p0.x, d.y += p1.y - p0.y, d.z += p1.z - p0.z;
            };
            if (playing.time >= r.time) add(r.time, playing.time);
            else add(r.time, length), add(0.0, playing.time);
            const float yaw = r.ride.Facing() - lc::ClipYawAt(*motion, r.time), c = std::cos(yaw), s = std::sin(yaw);
            travel = { d.x * c + d.y * s, -d.x * s + d.y * c, d.z };
        }
        if (plays) r.clip = playing.clip, r.time = playing.time;
        const hky::physics::Vec3 at = r.ride.Step(travel);
        return hky::physics::Vec3{ (at.x - feet.x) / dt, (at.y - feet.y) / dt, (at.z - feet.z) / dt };
    }

    std::optional<float> Facing(std::uint32_t form)
    {
        Rides&           q = Q();
        std::scoped_lock held(q.lock);
        const auto       it = q.of.find(form);
        return it == q.of.end() || !it->second.ride.Active() ? std::nullopt : std::optional<float>(it->second.ride.Facing());
    }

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

    /// @note Step 1 (warp-and-path.md): it only reads the path its binding gives it, and the one the variable holds, and says so when
    ///       either changes; holding the body to it comes with step 3.
    void PathModifier::update(const ::hkbContext& context, ::hkReal)
    {
        if (!m_runtime) m_runtime = new Runtime;
        auto*      rt    = static_cast<Runtime*>(m_runtime);
        RE::Actor* actor = platform::game::ActorOf(context.m_character);
        if (g_updates.fetch_add(1) < 3) LOG_INFO("path: '{}' updates for {}", m_name.cString() ? m_name.cString() : "", actor ? actor->GetName() : "no actor");
        if (!actor) return;
        namespace ch               = CB::feature::controller;
        const std::string variable = ch::motion::BoundVariable(context, *this, "path");
        const PathObject* held     = variable.empty() ? nullptr : Read(context, variable);
        /// @note What the binding copied in, if it is a path at all: a member is only as good as Havok's copy of the variable.
        const bool        isPath = m_path && m_path->getClassType() == static_cast<const ::hkClass*>(platform::classes::ClassOf(kPathClassName));
        const PathObject* bound  = isPath ? m_path : nullptr;
        const auto        p      = bound ? bound->Path() : nullptr;
        m_length                 = p ? p->Length() : 0.0f;
        if (actor->IsPlayerRef() && (!rt->told || bound != rt->seen)) {
            rt->told = true, rt->seen = bound;
            LOG_INFO("path: '{}' in her graph: bound to '{}'; the binding gives {}; the variable holds {}", m_name.cString() ? m_name.cString() : "",
                     variable.empty() ? std::string("nothing") : variable,
                     bound ? std::format("a path of {} point(s), {:.0f} long", p ? p->Points().size() : 0, m_length) : std::string(m_path ? "something not a path" : "none"),
                     held ? std::format("a path of {} point(s)", held->m_points.getSize()) : std::string("none"));
        }
        if (const std::string out = ch::motion::BoundVariable(context, *this, "length"); !out.empty()) ch::SetGraphFloat(actor, out, m_length);
        /// @note Held from where the body is, to the path bound now: another path, and it is held to that one from there.
        const std::uint32_t form = actor->GetFormID();
        if (m_hold && p && !p->Empty()) {
            if (rt->form != form || rt->holding != bound) {
                const RE::NiPoint3 at = actor->GetPosition();
                Mount(form, p, { at.x, at.y, at.z }, { m_offset(0), m_offset(1), m_offset(2) });
                rt->form = form, rt->holding = bound, rt->raised = false;
                if (g_holds.fetch_add(1) < 200) LOG_INFO("path: '{}' holds {} to a path of {} point(s), {:.0f} long", m_name.cString() ? m_name.cString() : "", actor->GetName(), p->Points().size(), m_length);
            }
        } else if (rt->form) Dismount(rt->form), rt->form = 0, rt->holding = nullptr;
        float along = 0.0f, left = 0.0f;
        m_active = rt->form != 0 && Where(form, along, left);
        m_along = along, m_left = std::isfinite(left) ? left : 0.0f;
        if (m_active && !rt->raised && std::isfinite(left) && left <= m_nearEnd) {
            rt->raised = true;
            CB::feature::warp::RaiseEvent(context, m_endEvent.cString() ? m_endEvent.cString() : "");
        }
        /// @note CB's class registration states no output role, so Havok copies no member back.
        if (const std::string v = ch::motion::BoundVariable(context, *this, "along"); !v.empty()) ch::SetGraphFloat(actor, v, m_along);
        if (const std::string v = ch::motion::BoundVariable(context, *this, "left"); !v.empty()) ch::SetGraphFloat(actor, v, m_left);
        if (const std::string v = ch::motion::BoundVariable(context, *this, "active"); !v.empty()) ch::SetGraphBool(actor, v, m_active);
    }

    void PathModifier::deactivate(const ::hkbContext&)
    {
        auto* rt = static_cast<Runtime*>(m_runtime);
        if (rt && rt->form) Dismount(rt->form), rt->form = 0, rt->holding = nullptr;
        m_active = false;
    }

    ::hkbNode* PathModifier::cloneNode(::hkbBehaviorGraph&) const { return new PathModifier(*this); }

}  // namespace CB::feature::path
