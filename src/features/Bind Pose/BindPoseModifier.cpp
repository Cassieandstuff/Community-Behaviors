#include "PCH.h"

#include "features/Bind Pose/BindPoseModifier.h"

#include "features/Advanced Controller/CharMotionMatching.h"

#include <platform/profile/Hitch.h>
#include <hky/locomotion/BindPose.h>
#include <hky/locomotion/LimbHold.h>
#include <platform/anim/ModelPose.h>
#include <platform/classes/ClassRegistry.h>

#include <Behavior/Behavior/Character/hkbCharacter.h>
#include <Behavior/Behavior/Character/hkbCharacterSetup.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <new>
#include <set>
#include <string>
#include <thread>
#include <tuple>
#include <unordered_map>
#include <vector>

namespace CB::feature::bindpose {

    namespace {

        namespace lc = hky::locomotion;
        namespace ph = hky::physics;
        namespace ch = CB::feature::controller;
        namespace ik = platform::ik;
        using Clock  = std::chrono::steady_clock;

        constexpr const char* kClassName = "CBBindPoseModifier";
        constexpr float       kMostDrop  = 8.0f;   ///< units the body sinks for a held limb the new rest has left out of reach
        constexpr float       kMostShare = 1.5f;

        /// @brief Two clips' poses, read once for every node that names the same. @note Written by one thread and then never again.
        struct Clips {
            std::unordered_map<std::string, lc::Bone> pose, against;
            bool                                      againstRest = false;   ///< no `against`: the skeleton's rest
            std::atomic<bool>                         ready{ false };
        };
        using Key = std::tuple<std::string, std::string, int>;
        struct Store {
            std::mutex                                 lock;
            std::map<Key, std::shared_ptr<Clips>>      clips;
            std::map<Key, Clock::time_point>           asked;
        };
        /// @note Never destroyed: a clip may still be read during static destruction at exit.
        Store& All()
        {
            static Store* s = new Store;
            return *s;
        }
        /// @brief The clips of `key`; null until they are read, off the game's threads.
        std::shared_ptr<Clips> ClipsOf(const Key& key)
        {
            Store&           s = All();
            std::scoped_lock lock(s.lock);
            auto&            slot = s.clips[key];
            if (!slot) slot = std::make_shared<Clips>();
            if (slot->ready.load(std::memory_order_acquire)) return slot;
            /// @note Before the load order is read there is none: asked for again a little later, not every frame.
            auto& asked = s.asked[key];
            if (asked != Clock::time_point{} && Clock::now() - asked < std::chrono::seconds(10)) return nullptr;
            asked = Clock::now();
            std::thread([key, into = slot] {
                SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
                const ::CB::platform::profile::hitch::Busy hitchBusy("bind pose: clip reading");
                const auto& [poseName, againstName, frame] = key;
                const auto pose = ch::motion::AnimationOf(poseName);
                if (!pose) return;
                std::optional<hky::anim::AnimationDef> against;
                if (!againstName.empty() && !(against = ch::motion::AnimationOf(againstName))) return;
                auto readPose    = lc::ClipPose(*pose, frame);
                auto readAgainst = against ? lc::ClipPose(*against, frame) : std::unordered_map<std::string, lc::Bone>{};
                /// @note Two readers at once would have read the same; only the first one's is taken.
                std::scoped_lock held(All().lock);
                if (into->ready.load(std::memory_order_acquire)) return;
                into->pose        = std::move(readPose);
                into->against     = std::move(readAgainst);
                into->againstRest = !against;
                into->ready.store(true, std::memory_order_release);
                LOG_INFO("bind pose: read '{}' against {}", poseName, againstName.empty() ? std::string("the rest") : "'" + againstName + "'");
            }).detach();
            return nullptr;
        }

        void Finish(void* object)
        {
            if (object) new (object) BindPoseModifier(::hkFinishLoadedObjectFlag{});
        }
        void Cleanup(void* object) { static_cast<BindPoseModifier*>(object)->~BindPoseModifier(); }
        /// @note As the exe's own type infos take it: a finish constructor run on a scratch buffer, its vtable read off.
        const void* Vtable()
        {
            alignas(BindPoseModifier) unsigned char scratch[sizeof(BindPoseModifier)] = {};
            Finish(scratch);
            return *reinterpret_cast<const void* const*>(scratch);
        }
        /// @note Registered whatever the flags: a behavior holding this class must load, and an unregistered class name loads with a null vtable.
        [[maybe_unused]] const bool s_declared = platform::classes::Declare({ kClassName, sizeof(BindPoseModifier), &Finish, &Cleanup, &Vtable });

        std::string Text(const ::hkStringPtr& p) { return p.cString() ? p.cString() : ""; }
        ph::Vec3    P(const ik::Vec3& v) { return { v.x, v.y, v.z }; }
        ik::Vec3    I(const ph::Vec3& v) { return { v.x, v.y, v.z }; }

        /// @brief hkbNode::m_userData's bit for a modifier without a modify of its own (BodyTurnModifier.cpp has what it does to one that poses).
        constexpr ::hkUlong kNoModify = 2;

        /// @brief A bone of a Havok pose as the bind pose math reads it, and back: the same 48 bytes (lc::Bone's invariant).
        lc::Bone BoneOf(const ::hkQsTransform& x)
        {
            lc::Bone b;
            std::memcpy(static_cast<void*>(&b), &x, sizeof(b));
            return b;
        }
        void Write(::hkQsTransform& x, const lc::Bone& b) { std::memcpy(static_cast<void*>(&x), &b, sizeof(b)); }

    }  // namespace

    struct State {
        std::shared_ptr<Clips> clips;
        const ::hkaSkeleton*   skeleton = nullptr;   ///< the one the rest are of
        struct Turn {
            int      bone = -1;
            lc::Bone by;
            float    weight = 1.0f;   ///< m_bones' for it
        };
        std::vector<Turn> turns;
        struct Limb {
            int foot = -1, calf = -1, thigh = -1;
        };
        std::vector<Limb> limbs;
        int               drop = -1;   ///< the topmost turned bone above every held limb, which sinks for one out of reach
    };

    namespace {

        /// @brief The turns, the limbs and the bone that sinks for `skeleton`.
        void Bind(State& s, const BindPoseModifier& node, const ::hkaSkeleton& skeleton)
        {
            s.skeleton = &skeleton;
            s.turns.clear();
            s.limbs.clear();
            s.drop = -1;
            std::unordered_map<std::string, lc::Bone> rest;
            const std::unordered_map<std::string, lc::Bone>* against = &s.clips->against;
            if (s.clips->againstRest) {
                for (int i = 0; i < skeleton.m_bones.getSize() && i < skeleton.m_referencePose.getSize(); ++i)
                    if (const char* n = skeleton.m_bones[i].m_name.cString()) rest[n] = BoneOf(skeleton.m_referencePose[i]);
                against = &rest;
            }
            const auto& parents = skeleton.m_parentIndices;
            const auto  parent  = [&](int b) { return b >= 0 && b < parents.getSize() ? static_cast<int>(parents[b]) : -1; };
            for (const lc::BindTurn& t : lc::BindTurns(s.clips->pose, *against)) {
                const int bone = platform::anim::BoneNamed(skeleton, t.bone);
                /// @note Never the root: its track is the clip's travel, no rest.
                if (bone < 0 || parent(bone) < 0) continue;
                float weight = 1.0f;
                if (node.m_bones) weight = bone < node.m_bones->m_boneWeights.getSize() ? node.m_bones->m_boneWeights[bone] : 0.0f;
                if (!(weight > 0.0f)) continue;
                s.turns.push_back({ bone, t.by, weight });
            }
            for (int i = 0; i < node.m_holdLimbs.getSize(); ++i) {
                const int foot = platform::anim::BoneNamed(skeleton, Text(node.m_holdLimbs[i]));
                if (const int calf = parent(foot), thigh = parent(calf); foot >= 0 && calf >= 0 && thigh >= 0) s.limbs.push_back({ foot, calf, thigh });
            }
            /// @note The bones above every held limb's root, and of them the topmost the rest turns: on a person, the hips.
            if (s.limbs.empty()) return;
            std::set<int> above;
            for (int b = parent(s.limbs[0].thigh); b >= 0; b = parent(b)) above.insert(b);
            for (std::size_t l = 1; l < s.limbs.size(); ++l) {
                std::set<int> mine;
                for (int b = parent(s.limbs[l].thigh); b >= 0; b = parent(b)) mine.insert(b);
                std::erase_if(above, [&](int b) { return !mine.contains(b); });
            }
            const auto depth = [&](int b) {
                int d = 0;
                for (; parent(b) >= 0; b = parent(b)) ++d;
                return d;
            };
            for (const State::Turn& t : s.turns)
                if (above.contains(t.bone) && (s.drop < 0 || depth(t.bone) < depth(s.drop))) s.drop = t.bone;
        }

    }  // namespace

    BindPoseModifier::BindPoseModifier(::hkFinishLoadedObjectFlag flag) : hkbModifier(flag), m_pose(flag), m_against(flag), m_holdLimbs(flag)
    {
        m_userData &= ~kNoModify;
        m_shown = 0.0f;
        m_state = nullptr;
    }

    BindPoseModifier::BindPoseModifier(const BindPoseModifier& other)
    :   hkbModifier(other),
        m_pose(other.m_pose),
        m_against(other.m_against),
        m_frame(other.m_frame),
        m_weight(other.m_weight),
        m_bones(other.m_bones),
        m_easeTime(other.m_easeTime),
        m_shown(0.0f),
        m_state(nullptr)
    {
        m_holdLimbs = other.m_holdLimbs;
        m_userData &= ~kNoModify;
        if (m_bones) m_bones->addReference();
    }

    BindPoseModifier::~BindPoseModifier()
    {
        delete m_state;
        if (m_bones && m_cloneState == CLONE_STATE_CLONE) m_bones->removeReference();
    }

    const ::hkClass* BindPoseModifier::getClassType() const
    {
        static const auto* const cls = static_cast<const ::hkClass*>(platform::classes::ClassOf(kClassName));
        return cls;
    }

    void BindPoseModifier::activate(const ::hkbContext&)
    {
        CB_HITCH("BindPoseModifier::activate");
        m_shown = 0.0f;
    }

    void BindPoseModifier::update(const ::hkbContext&, ::hkReal timestep)
    {
        CB_HITCH("BindPoseModifier::update");
        if (!m_state) m_state = new State;
        const float target = std::isfinite(m_weight) ? std::clamp(m_weight, 0.0f, kMostShare) : 0.0f;
        const float ease   = std::isfinite(m_easeTime) && m_easeTime > 1.0e-4f ? std::exp2(-timestep / m_easeTime) : 0.0f;
        m_shown            = target + (m_shown - target) * ease;
        if (std::fabs(m_shown - target) < 1.0e-4f) m_shown = target;
        if (!m_state->clips && m_shown > 0.0f) m_state->clips = ClipsOf({ Text(m_pose), Text(m_against), m_frame < 0 ? -1 : m_frame });
    }

    void BindPoseModifier::modify(const ::hkbContext& context, ::hkbGeneratorOutput& inOut)
    {
        CB_HITCH("BindPoseModifier::modify");
        if (!m_state || !m_state->clips || !m_state->clips->ready.load(std::memory_order_acquire) || !(m_shown > 1.0e-4f)) return;
        const ::hkbCharacterSetup* setup    = context.m_character ? context.m_character->m_setup.val() : nullptr;
        const ::hkaSkeleton*       skeleton = setup ? setup->m_animationSkeleton.val() : nullptr;
        if (!skeleton || !inOut.isValid(::hkbGeneratorOutput::TRACK_POSE)) return;
        State& s = *m_state;
        if (s.skeleton != skeleton) Bind(s, *this, *skeleton);
        if (s.turns.empty()) return;

        platform::anim::ModelPose pose(*skeleton, inOut);
        struct Held {
            State::Limb                   limb;
            platform::anim::ModelPose::Xf was;
        };
        std::vector<Held> held;
        for (const State::Limb& l : s.limbs)
            if (pose.Has(l.foot) && pose.Has(l.thigh)) held.push_back({ l, pose.Model(l.foot) });

        ::hkQsTransform* local = inOut.accessPoseLocal();
        const int        count = (std::min)(inOut.getNumPoseLocal(), skeleton->m_parentIndices.getSize());
        for (const State::Turn& t : s.turns)
            if (t.bone < count) Write(local[t.bone], lc::Turned(BoneOf(local[t.bone]), t.by, m_shown * t.weight));
        if (held.empty()) return;

        std::vector<lc::LimbAim> aims;
        for (const Held& h : held)
            aims.push_back({ { P(pose.Model(h.limb.thigh).t), P(pose.Model(h.limb.calf).t), P(pose.Model(h.limb.foot).t) }, P(h.was.t) });
        if (const float drop = s.drop >= 0 && pose.Has(s.drop) ? lc::DropFor(aims, kMostDrop) : 0.0f; drop > 0.0f) {
            pose.Move(s.drop, { 0.0f, 0.0f, -drop });
            for (lc::LimbAim& a : aims) a.limb.root.z -= drop, a.limb.mid.z -= drop, a.limb.end.z -= drop;
        }
        for (std::size_t i = 0; i < held.size(); ++i) {
            const State::Limb&  l    = held[i].limb;
            const lc::LimbPose& from = aims[i].limb;
            const lc::LimbPose  to   = lc::ReachFor(from, aims[i].target, { 0.0f, 1.0f, 0.0f });
            const ik::Quat      calf = pose.Model(l.calf).r;
            pose.Turn(l.thigh, ik::Normalized(ik::ShortestArc(I(from.mid) - I(from.root), I(to.mid) - I(to.root)) * pose.Model(l.thigh).r));
            pose.Turn(l.calf, ik::Normalized(ik::ShortestArc(I(from.end) - I(from.mid), I(to.end) - I(to.mid)) * calf));
            /// @note The end keeps the turn it had: the ground turns a sole by the game's foot IK, after the graph.
            pose.Turn(l.foot, held[i].was.r);
        }
    }

    bool BindPoseModifier::isValid(::hkStringPtr&) const { return true; }

    ::hkbNode* BindPoseModifier::cloneNode(::hkbBehaviorGraph&) const { return new BindPoseModifier(*this); }

}  // namespace CB::feature::bindpose
