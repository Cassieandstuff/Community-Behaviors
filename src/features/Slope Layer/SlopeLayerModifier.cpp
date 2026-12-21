#include "PCH.h"

#include "features/Slope Layer/SlopeLayerModifier.h"

#include "features/Advanced Controller/CharGraph.h"
#include "features/Advanced Controller/CharMotionMatching.h"
#include "features/Advanced Controller/CharPoseSearchSchema.h"

#include <platform/profile/Hitch.h>
#include <hky/locomotion/LimbHold.h>
#include <hky/locomotion/SlopeLayer.h>
#include <platform/anim/ModelPose.h>
#include <platform/classes/ClassRegistry.h>
#include <platform/game/Character.h>

#include <Behavior/Behavior/Character/hkbCharacter.h>
#include <Behavior/Behavior/Character/hkbCharacterSetup.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <map>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace CB::feature::slopelayer {

    namespace {

        namespace lc  = hky::locomotion;
        namespace ph  = hky::physics;
        namespace ch  = CB::feature::controller;
        namespace ik  = platform::ik;
        using Clock   = std::chrono::steady_clock;

        constexpr const char* kClassName = "CBSlopeLayerModifier";
        constexpr float       kDeg       = 57.29578f;
        constexpr const char* kFeet[2]   = { "NPC L Foot [Lft ]", "NPC R Foot [Rft ]" };
        constexpr float       kMostDrop  = 8.0f;   ///< units she sinks for a foot the slope has left out of reach; on 30 deg down nine in ten ask for 7 at most

        /// @brief A walk's and a run's, worked out once for all who name the same clips. @note Written by one thread and then never again.
        struct Shapes {
            lc::SlopeShape    walk, run;
            std::atomic<bool> ready{ false };
        };
        using Names = std::array<std::string, 6>;
        struct Store {
            std::mutex                                               lock;
            std::map<std::pair<Names, float>, std::shared_ptr<Shapes>> shapes;
            std::map<std::pair<Names, float>, Clock::time_point>       asked;
        };
        /// @note Never destroyed: a clip may still be read during static destruction at exit.
        Store& All()
        {
            static Store* s = new Store;
            return *s;
        }
        /// @brief The shapes of `names`; null until they are read, off the game's threads.
        std::shared_ptr<Shapes> ShapesOf(const Names& names, float grade)
        {
            Store&           s   = All();
            const auto       key = std::pair{ names, grade };
            std::scoped_lock lock(s.lock);
            auto&            slot = s.shapes[key];
            if (!slot) slot = std::make_shared<Shapes>();
            if (slot->ready.load(std::memory_order_acquire)) return slot;
            /// @note Before the load order is read there is none: asked for again a little later, not every frame.
            auto& asked = s.asked[key];
            if (asked != Clock::time_point{} && Clock::now() - asked < std::chrono::seconds(10)) return nullptr;
            asked = Clock::now();
            std::thread([names, grade, into = slot] {
                SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
                const ::CB::platform::profile::hitch::Busy hitchBusy("slopes: clip reading");
                std::array<lc::StrideShape, 6> at;
                for (std::size_t i = 0; i < names.size(); ++i)
                    if (at[i] = ch::motion::StrideShapeOf(names[i]); !at[i].strides) return;
                Shapes read;
                read.walk = { at[0], at[1], at[2], grade }, read.run = { at[3], at[4], at[5], grade };
                /// @note Two readers at once would have read the same; only the first one's is taken.
                std::scoped_lock held(All().lock);
                if (into->ready.load(std::memory_order_acquire)) return;
                into->walk = read.walk, into->run = read.run;
                into->ready.store(true, std::memory_order_release);
                LOG_INFO("slopes: read from {} clips made on {:.0f} deg", names.size(), grade * kDeg);
            }).detach();
            return nullptr;
        }

        void Finish(void* object)
        {
            if (object) new (object) SlopeLayerModifier(::hkFinishLoadedObjectFlag{});
        }
        void Cleanup(void* object) { static_cast<SlopeLayerModifier*>(object)->~SlopeLayerModifier(); }
        /// @note As the exe's own type infos take it: a finish constructor run on a scratch buffer, its vtable read off.
        const void* Vtable()
        {
            alignas(SlopeLayerModifier) unsigned char scratch[sizeof(SlopeLayerModifier)] = {};
            Finish(scratch);
            return *reinterpret_cast<const void* const*>(scratch);
        }
        /// @note Registered whatever the flags: a behavior holding this class must load, and an unregistered class name loads with a null vtable.
        [[maybe_unused]] const bool s_declared = platform::classes::Declare({ kClassName, sizeof(SlopeLayerModifier), &Finish, &Cleanup, &Vtable });

        float Within(float v, float most, float otherwise) { return std::isfinite(v) ? std::clamp(v, 0.0f, most) : otherwise; }
        ph::Vec3 P(const ik::Vec3& v) { return { v.x, v.y, v.z }; }
        ik::Vec3 I(const ph::Vec3& v) { return { v.x, v.y, v.z }; }

        /// @brief hkbNode::m_userData's bit for a modifier without a modify of its own (BodyTurnModifier.cpp has what it does to one that poses).
        constexpr ::hkUlong kNoModify = 2;

    }  // namespace

    struct State {
        lc::SlopeLayer                          layer;
        std::shared_ptr<Shapes>                 shapes;
        const ::hkaSkeleton*                    skeleton = nullptr;   ///< the one `bones` are of
        std::array<int, lc::kSlopeBones.size()> bones{};
        std::array<int, 2>                      feet{};
    };

    SlopeLayerModifier::SlopeLayerModifier(::hkFinishLoadedObjectFlag flag)
    :   hkbModifier(flag),
        m_walk(flag),
        m_walkUp(flag),
        m_walkDown(flag),
        m_run(flag),
        m_runUp(flag),
        m_runDown(flag)
    {
        m_userData &= ~kNoModify;
        m_state = nullptr;
    }

    SlopeLayerModifier::SlopeLayerModifier(const SlopeLayerModifier& other)
    :   hkbModifier(other),
        m_share(other.m_share),
        m_time(other.m_time),
        m_grade(other.m_grade),
        m_slope(0.0f),
        m_walk(other.m_walk),
        m_walkUp(other.m_walkUp),
        m_walkDown(other.m_walkDown),
        m_run(other.m_run),
        m_runUp(other.m_runUp),
        m_runDown(other.m_runDown),
        m_state(nullptr)
    {
        m_userData &= ~kNoModify;
    }

    SlopeLayerModifier::~SlopeLayerModifier() { delete m_state; }

    const ::hkClass* SlopeLayerModifier::getClassType() const
    {
        static const auto* const cls = static_cast<const ::hkClass*>(platform::classes::ClassOf(kClassName));
        return cls;
    }

    void SlopeLayerModifier::activate(const ::hkbContext&)
    {
        CB_HITCH("SlopeLayerModifier::activate");
        if (m_state) m_state->layer = {};
    }

    void SlopeLayerModifier::update(const ::hkbContext& context, ::hkReal timestep)
    {
        CB_HITCH("SlopeLayerModifier::update");
        if (!m_state) m_state = new State;
        State&                     s     = *m_state;
        const float                share = Within(m_share, 1.5f, 0.0f);
        RE::Actor*                 actor = platform::game::ActorOf(context.m_character);
        std::optional<lc::SlopeAsk> ask;
        if (lc::SlopeAsk a; actor && !actor->IsInMidair() && ch::motion::SlopeAskOf(actor->GetFormID(), a)) ask = a;
        s.layer.Step(ask, { share, Within(m_time, 2.0f, 0.15f) }, timestep);
        if (!s.shapes && share > 0.0f && s.layer.Any()) {
            const auto name = [](const ::hkStringPtr& p) { return std::string(p.cString() ? p.cString() : ""); };
            s.shapes        = ShapesOf({ name(m_walk), name(m_walkUp), name(m_walkDown), name(m_run), name(m_runUp), name(m_runDown) }, Within(m_grade, 60.0f, 30.0f) / kDeg);
        }
        m_slope = s.shapes ? s.layer.Grade() * kDeg : 0.0f;
        /// @note CB's class registration states no output role, so Havok copies no member back.
        if (actor && m_variableBindingSet)
            if (const std::string v = ch::motion::BoundVariable(context, *this, "slope"); !v.empty()) ch::SetGraphFloat(actor, v, m_slope);
    }

    void SlopeLayerModifier::modify(const ::hkbContext& context, ::hkbGeneratorOutput& inOut)
    {
        CB_HITCH("SlopeLayerModifier::modify");
        if (!m_state || !m_state->shapes || !m_state->layer.Any()) return;
        const ::hkbCharacterSetup* setup    = context.m_character ? context.m_character->m_setup.val() : nullptr;
        const ::hkaSkeleton*       skeleton = setup ? setup->m_animationSkeleton.val() : nullptr;
        if (!skeleton || !inOut.isValid(::hkbGeneratorOutput::TRACK_POSE)) return;
        State& s = *m_state;
        if (s.skeleton != skeleton) {
            s.skeleton = skeleton;
            for (std::size_t i = 0; i < s.bones.size(); ++i) s.bones[i] = platform::anim::BoneNamed(*skeleton, lc::kSlopeBones[i]);
            for (std::size_t i = 0; i < s.feet.size(); ++i) s.feet[i] = platform::anim::BoneNamed(*skeleton, kFeet[i]);
        }
        platform::anim::ModelPose pose(*skeleton, inOut);
        for (const int b : s.bones)
            if (!pose.Has(b)) return;

        struct Leg {
            int                           foot, calf, thigh;
            platform::anim::ModelPose::Xf was;
        };
        std::array<Leg, 2> legs{};
        for (std::size_t i = 0; i < legs.size(); ++i) {
            legs[i] = { s.feet[i], pose.Parent(s.feet[i]), pose.Parent(pose.Parent(s.feet[i])), {} };
            if (!pose.Has(legs[i].thigh)) return;
            legs[i].was = pose.Model(legs[i].foot);
        }

        const lc::SlopePose by  = s.layer.Over(s.shapes->walk, s.shapes->run);
        const int           com = s.bones[0];
        pose.Move(com, { by[0].t[0], by[0].t[1], by[0].t[2] });
        for (std::size_t i = 0; i < s.bones.size(); ++i) {
            const ik::Quat q{ by[i].q.x, by[i].q.y, by[i].q.z, by[i].q.w };
            pose.Turn(s.bones[i], ik::Normalized(pose.Model(s.bones[i]).r * q));
        }

        std::array<lc::LimbAim, 2> aims;
        for (std::size_t i = 0; i < legs.size(); ++i)
            aims[i] = { { P(pose.Model(legs[i].thigh).t), P(pose.Model(legs[i].calf).t), P(pose.Model(legs[i].foot).t) }, P(legs[i].was.t) };
        if (const float drop = lc::DropFor(aims, kMostDrop); drop > 0.0f) {
            pose.Move(com, { 0.0f, 0.0f, -drop });
            for (lc::LimbAim& a : aims) a.limb.root.z -= drop, a.limb.mid.z -= drop, a.limb.end.z -= drop;
        }
        for (std::size_t i = 0; i < legs.size(); ++i) {
            const lc::LimbPose& from = aims[i].limb;
            const lc::LimbPose  to   = lc::ReachFor(from, aims[i].target, { 0.0f, 1.0f, 0.0f });
            const ik::Quat      calf = pose.Model(legs[i].calf).r;
            pose.Turn(legs[i].thigh, ik::Normalized(ik::ShortestArc(I(from.mid) - I(from.root), I(to.mid) - I(to.root)) * pose.Model(legs[i].thigh).r));
            pose.Turn(legs[i].calf, ik::Normalized(ik::ShortestArc(I(from.end) - I(from.mid), I(to.end) - I(to.mid)) * calf));
            /// @note The sole stays as the clip has it: the ground turns it, by the game's foot IK.
            pose.Turn(legs[i].foot, legs[i].was.r);
        }

        static std::atomic<int> told{ 0 };
        if (const RE::Actor* actor = platform::game::ActorOf(context.m_character);
            actor && actor->IsPlayerRef() && std::fabs(m_slope) > 8.0f && told.load(std::memory_order_relaxed) < 3 && told.fetch_add(1, std::memory_order_relaxed) < 3)
            LOG_INFO("slopes: she is drawn on {:.0f} deg, {:.1f} {} at the hips", m_slope, std::fabs(by[0].t[2]), by[0].t[2] < 0.0f ? "lower" : "higher");
    }

    bool SlopeLayerModifier::isValid(::hkStringPtr&) const { return true; }

    ::hkbNode* SlopeLayerModifier::cloneNode(::hkbBehaviorGraph&) const { return new SlopeLayerModifier(*this); }

}  // namespace CB::feature::slopelayer
