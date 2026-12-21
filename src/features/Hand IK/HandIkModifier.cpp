#include "PCH.h"

#include "features/Hand IK/HandIkModifier.h"
#include "features/Hand IK/HandIk.h"

#include "features/Advanced Controller/CharGraph.h"
#include "features/Advanced Controller/CharPoseSearchSchema.h"

#include <platform/profile/Hitch.h>
#include <platform/classes/ClassRegistry.h>
#include <platform/game/Character.h>
#include <platform/ik/Math.h>

#include <Animation/Animation/Rig/hkaSkeleton.h>
#include <Behavior/Behavior/Character/hkbCharacter.h>
#include <Behavior/Behavior/Character/hkbCharacterData.h>
#include <Behavior/Behavior/Character/hkbCharacterSetup.h>
#include <Behavior/Behavior/Driver/HandIk/hkbHandIkDriverInfo.h>
#include <Behavior/Behavior/Generator/hkbGeneratorOutput.h>

#include <PluginLogger.h>

#include <algorithm>
#include <format>
#include <mutex>
#include <new>
#include <string>
#include <unordered_set>

namespace CB::feature::handik {

    namespace {

        namespace ik   = platform::ik;
        namespace loco = hky::locomotion;

        constexpr const char* kClassName = "CBHandIkModifier";

        void Finish(void* object)
        {
            if (object) new (object) HandIkModifier(::hkFinishLoadedObjectFlag{});
        }
        void Cleanup(void* object) { static_cast<HandIkModifier*>(object)->~HandIkModifier(); }
        const void* Vtable()
        {
            alignas(HandIkModifier) unsigned char scratch[sizeof(HandIkModifier)] = {};
            Finish(scratch);
            return *reinterpret_cast<const void* const*>(scratch);
        }
        /// @note Registered whatever the flags: a behavior holding this class must load.
        [[maybe_unused]] const bool s_declared = platform::classes::Declare({ kClassName, sizeof(HandIkModifier), &Finish, &Cleanup, &Vtable });

        ik::Vec3 V(const ::hkVector4& v) { return { v.getQuad().m128_f32[0], v.getQuad().m128_f32[1], v.getQuad().m128_f32[2] }; }
        ik::Quat Q(const ::hkQuaternion& q)
        {
            const __m128& v = q.m_vec.getQuad();
            return { v.m128_f32[0], v.m128_f32[1], v.m128_f32[2], v.m128_f32[3] };
        }

        /// @brief A world-from-model as the pose maps through it: world = t + r (s x model).
        struct Frame {
            ik::Vec3 t;
            ik::Quat r;
            float    s = 1.0f;
            ik::Vec3 ToWorld(ik::Vec3 model) const { return t + ik::Rotate(r, model * s); }
            ik::Vec3 ToModel(ik::Vec3 world) const { return ik::Rotate(ik::Conjugate(r), world - t) * (s > 1e-6f ? 1.0f / s : 1.0f); }
        };

        bool FrameOf(const ::hkbCharacter& character, Frame& out)
        {
            const ::hkQsTransform* wfm = character.m_worldFromModel;
            if (!wfm) return false;
            out = { V(wfm->m_translation), ik::Normalized(Q(wfm->m_rotation)), wfm->m_scale.getQuad().m128_f32[0] };
            return true;
        }

        /// @brief `bone`'s model-space position and rotation in `output`'s local pose (unscaled model space).
        bool ModelOf(const ::hkaSkeleton& skeleton, ::hkbGeneratorOutput& output, ::hkInt16 bone, ik::Vec3& position, ik::Quat& rotation)
        {
            const int numBones = std::min(output.getNumPoseLocal(), skeleton.m_parentIndices.getSize());
            if (bone < 0 || bone >= numBones) return false;
            const ::hkQsTransform* local = output.accessPoseLocal();
            position = {};
            rotation = {};
            for (::hkInt16 b = bone; b >= 0; b = skeleton.m_parentIndices[b]) {
                position = V(local[b].m_translation) + ik::Rotate(Q(local[b].m_rotation), position);
                rotation = Q(local[b].m_rotation) * rotation;
            }
            rotation = ik::Normalized(rotation);
            return true;
        }

        std::string Path(int hand, const char* member) { return "hands:" + std::to_string(hand) + "/" + member; }

        bool Driven(RE::Actor* actor)
        {
            bool driven = false, synced = false;
            controller::GetGraphBool(actor, "bAnimationDriven", driven);
            controller::GetGraphBool(actor, "bIsSynced", synced);
            return driven || synced;
        }

    }  // namespace

    /// @brief hkbNode::m_userData's bit for a modifier without a modify of its own: hkbModifier::callModify (its source) passes over one that has it.
    /// @note  hkbModifier::modify sets it, so a class that only updates does well to; set on one that poses, the pose is never touched and nothing says so.
    static constexpr ::hkUlong kNoModify = 2;

    HandIkModifier::HandIkModifier(::hkFinishLoadedObjectFlag flag) : hkbModifier(flag), m_hands(flag) { m_userData &= ~kNoModify; }

    HandIkModifier::HandIkModifier(const HandIkModifier& other) :
        hkbModifier(other),
        m_dockWeight(other.m_dockWeight),
        m_dockDuration(other.m_dockDuration),
        m_dockCurve(other.m_dockCurve),
        m_dockTranslate(other.m_dockTranslate)
    {
        m_hands = other.m_hands;
        m_userData &= ~kNoModify;
    }

    const ::hkClass* HandIkModifier::getClassType() const
    {
        static const auto* const cls = static_cast<const ::hkClass*>(platform::classes::ClassOf(kClassName));
        return cls;
    }

    void HandIkModifier::activate(const ::hkbContext& context) { m_dock.Begin(); }

    void HandIkModifier::update(const ::hkbContext& context, ::hkReal timestep) { m_timestep = timestep; }

    namespace {
        /// @brief Logs `text` once per character and `what`: the gates hand IK passes or stops at, for the first test.
        void Once(const void* character, const std::string& what, const std::string& text)
        {
            static std::mutex                      lock;
            static std::unordered_set<std::string> seen;
            {
                std::scoped_lock guard(lock);
                if (!seen.insert(std::format("{}|{}", character, what)).second) return;
            }
            LOG_INFO("hand IK: {}", text);
        }
    }

    void HandIkModifier::modify(const ::hkbContext& context, ::hkbGeneratorOutput& inOut)
    {
        CB_HITCH("HandIkModifier::modify");
        if (!context.m_character) return;
        const ::hkbCharacter&        character = *context.m_character;
        RE::Actor*                   actor     = platform::game::ActorOf(&character);
        const std::string            who       = actor ? std::format("{:08X}", actor->GetFormID()) : std::string("(no actor)");
        Once(&character, "ran", std::format("{}'s modify runs for {} (bEnable {})", kClassName, who, HandIkOn()));
        if (!HandIkOn()) return;
        const ::hkbCharacterSetup*   setup     = character.m_setup.val();
        const ::hkbCharacterData*    data      = setup ? setup->m_data.val() : nullptr;
        const ::hkbHandIkDriverInfo* info      = data ? data->m_handIkDriverInfo.val() : nullptr;
        const ::hkaSkeleton*         skeleton  = setup ? setup->m_animationSkeleton.val() : nullptr;
        Frame                        frame;
        if (!info || !skeleton || !FrameOf(character, frame)) {
            Once(&character, "gate", std::format("{} stops: handIkDriverInfo {}, skeleton {}, world-from-model {}", who, info ? "yes" : "NO",
                                                 skeleton ? "yes" : "NO", character.m_worldFromModel ? "yes" : "NO"));
            return;
        }
        Once(&character, "info", std::format("{}: {} hand(s) in handIkDriverInfo, {} on the node", who, info->m_hands.getSize(), m_hands.getSize()));

        ik::Vec3 gap;
        int      docked = 0;
        for (int i = 0; i < m_hands.getSize() && i < kMaxHands; ++i) {
            const HandIkModifierHand& hand = m_hands[i];
            /// @note `enable` is read by name when bound, as `target` and `onFraction` are: clones share the node, so the
            ///       member holds only its authored value (a bound enable left false never submitted a hand).
            bool enable = hand.m_enable;
            if (actor)
                if (const std::string var = controller::motion::BoundVariable(context, *this, Path(i, "enable")); !var.empty())
                    controller::GetGraphBool(actor, var, enable);
            if (!enable || hand.m_handIndex < 0 || hand.m_handIndex >= info->m_hands.getSize()) {
                Once(&character, std::format("off{}", i),
                     std::format("{} hand {}: not stated (enable {} via '{}', handIndex {})", who, i, enable,
                                 actor ? controller::motion::BoundVariable(context, *this, Path(i, "enable")) : std::string("-"), hand.m_handIndex));
                continue;
            }

            ik::Vec3 target = V(hand.m_target);
            float    on     = hand.m_onFraction;
            if (actor) {
                if (const std::string var = controller::motion::BoundVariable(context, *this, Path(i, "target")); !var.empty()) {
                    RE::NiPoint3 p;
                    if (controller::GetGraphPoint(actor, var, p)) target = { p.x, p.y, p.z };
                }
                if (const std::string var = controller::motion::BoundVariable(context, *this, Path(i, "onFraction")); !var.empty())
                    controller::GetGraphFloat(actor, var, on);
            }
            if (hand.m_targetSpace == kModel) target = frame.ToWorld(target);
            Once(&character, std::format("on{}", i),
                 std::format("{} hand {}: stated, target ({:.0f}, {:.0f}, {:.0f}) via '{}', onFraction {:.2f} via '{}'", who, i, target.x, target.y,
                             target.z, actor ? controller::motion::BoundVariable(context, *this, Path(i, "target")) : std::string("-"), on,
                             actor ? controller::motion::BoundVariable(context, *this, Path(i, "onFraction")) : std::string("-")));
            Submit(&character, hand.m_handIndex, { target, std::clamp(on, 0.0f, 1.0f), hand.m_fadeInDuration, hand.m_fadeOutDuration },
                   m_timestep);

            const ::hkbHandIkDriverInfo::Hand& arm = info->m_hands[hand.m_handIndex];
            ik::Vec3                           wrist;
            ik::Quat                           wristRotation;
            if (!ModelOf(*skeleton, inOut, arm.m_wristIndex, wrist, wristRotation)) continue;
            const ik::Vec3 handWS = frame.ToWorld(wrist + ik::Rotate(wristRotation, V(arm.m_handOffsetLS)));
            gap += target - handWS;
            ++docked;
        }

        /// @note The arms reach here when no post-graph pass will (HandIk.h SolveInGraph), after every hand has stated.
        SolveInGraph(&character, inOut);

        float weight = m_dockWeight;
        if (actor)
            if (const std::string var = controller::motion::BoundVariable(context, *this, "dockWeight"); !var.empty())
                controller::GetGraphFloat(actor, var, weight);
        if (!docked || weight <= 0.0f || !inOut.isTrackOn(::hkbGeneratorOutput::TRACK_EXTRACTED_MOTION)) return;
        if (actor && !Driven(actor)) {
            if (!m_warnedUndriven) LOG_INFO("hand IK: {}'s dock is ignored: the graph is not driving the actor (bAnimationDriven / bIsSynced)", kClassName);
            m_warnedUndriven = true;
            return;
        }

        loco::DockVec g{ gap.x / docked, gap.y / docked, gap.z / docked };
        if (m_dockTranslate != kFull) g = loco::Flatten(g, { 0.0f, 0.0f, 1.0f });
        const loco::DockVec step = m_dock.Step(m_timestep, g, weight, m_dockDuration, static_cast<loco::BlendCurve>(m_dockCurve));
        /// @note Root motion composes as world-from-model x delta, and a Havok transform's scale never reaches the child's
        ///       translation: the delta is the world step turned into model axes, unscaled.
        const ik::Vec3 delta = ik::Rotate(ik::Conjugate(frame.r), { step.x, step.y, step.z });
        auto*          motion = static_cast<::hkQsTransform*>(inOut.getTrackData(::hkbGeneratorOutput::TRACK_EXTRACTED_MOTION));
        motion->m_translation.getQuad() = _mm_add_ps(motion->m_translation.getQuad(), _mm_setr_ps(delta.x, delta.y, delta.z, 0.0f));
    }

    bool HandIkModifier::isValid(::hkStringPtr& errorString) const { return m_hands.getSize() <= kMaxHands; }

    ::hkbNode* HandIkModifier::cloneNode(::hkbBehaviorGraph& rootBehavior) const { return new HandIkModifier(*this); }

}  // namespace CB::feature::handik
