#include "PCH.h"

#include "features/Body Turn/BodyTurnModifier.h"

#include "features/Advanced Controller/CharGraph.h"
#include "features/Advanced Controller/CharMotionMatching.h"
#include "features/Advanced Controller/CharPoseSearchSchema.h"

#include <platform/profile/Hitch.h>
#include <hky/locomotion/BodyTurn.h>
#include <platform/anim/ModelPose.h>
#include <platform/classes/ClassRegistry.h>
#include <platform/game/Character.h>

#include <Behavior/Behavior/Character/hkbCharacter.h>
#include <Behavior/Behavior/Character/hkbCharacterSetup.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <new>
#include <optional>
#include <string>
#include <utility>

namespace CB::feature::bodyturn {

    struct State {
        hky::locomotion::BodyTurn body;
        const ::hkaSkeleton*      skeleton = nullptr;   ///< the one `bones` are of
        /// @brief COM, the spine's three, neck, head; -1 for one it lacks.
        std::array<int, 6>        bones{};
    };

    namespace {

        namespace lc = hky::locomotion;
        namespace ch = CB::feature::controller;
        namespace ik = platform::ik;

        constexpr const char* kClassName = "CBBodyTurnModifier";
        constexpr float       kDeg       = 57.29578f;
        constexpr const char* kBones[6]  = { "NPC COM [COM ]", "NPC Spine [Spn0]", "NPC Spine1 [Spn1]", "NPC Spine2 [Spn2]", "NPC Neck [Neck]", "NPC Head [Head]" };
        constexpr std::size_t kSpine = 1, kNeck = 4;
        constexpr float       kLook  = 0.6f;   ///< how much further than the chest the head goes into a turn
        constexpr float       kLevel = 0.7f;   ///< of the lean the head takes back: eyes stay level

        void Finish(void* object)
        {
            if (object) new (object) BodyTurnModifier(::hkFinishLoadedObjectFlag{});
        }
        void Cleanup(void* object) { static_cast<BodyTurnModifier*>(object)->~BodyTurnModifier(); }
        /// @note As the exe's own type infos take it: a finish constructor run on a scratch buffer, its vtable read off.
        const void* Vtable()
        {
            alignas(BodyTurnModifier) unsigned char scratch[sizeof(BodyTurnModifier)] = {};
            Finish(scratch);
            return *reinterpret_cast<const void* const*>(scratch);
        }
        /// @note Registered whatever the flags: a behavior holding this class must load, and an unregistered class name loads with a null vtable.
        [[maybe_unused]] const bool s_declared = platform::classes::Declare({ kClassName, sizeof(BodyTurnModifier), &Finish, &Cleanup, &Vtable });

        float Within(float v, float most, float otherwise) { return std::isfinite(v) ? std::clamp(v, 0.0f, most) : otherwise; }

        /// @brief A turn about the upright. @note A heading turns clockwise, a rotation about z the other way.
        ik::Quat Heading(float clockwise) { return ik::AxisAngle({ 0.0f, 0.0f, 1.0f }, -clockwise); }
        /// @brief The turn that takes upright `right` and `ahead` (radians) from it, `share` of it.
        ik::Quat Tilt(float right, float ahead, float share)
        {
            const float angle = std::hypot(right, ahead);
            return angle < 1.0e-5f ? ik::Quat{} : ik::AxisAngle({ -ahead / angle, right / angle, 0.0f }, angle * share);
        }

    }  // namespace

    /// @brief hkbNode::m_userData's bit for a modifier without a modify of its own: hkbModifier::callModify (its source) passes over one that has it.
    /// @note  hkbModifier::modify sets it, so a class that only updates does well to; set on one that poses, the pose is never touched and nothing says so.
    static constexpr ::hkUlong kNoModify = 2;

    BodyTurnModifier::BodyTurnModifier(::hkFinishLoadedObjectFlag flag) : hkbModifier(flag)
    {
        m_userData &= ~kNoModify;
        m_state = nullptr;
    }

    BodyTurnModifier::BodyTurnModifier(const BodyTurnModifier& other)
    :   hkbModifier(other),
        m_maxLegs(other.m_maxLegs),
        m_maxTwist(other.m_maxTwist),
        m_maxLean(other.m_maxLean),
        m_legsTime(other.m_legsTime),
        m_bodyTime(other.m_bodyTime),
        m_legs(0.0f),
        m_twist(0.0f),
        m_lean(0.0f),
        m_state(nullptr)
    {
        m_userData &= ~kNoModify;
    }

    BodyTurnModifier::~BodyTurnModifier() { delete m_state; }

    const ::hkClass* BodyTurnModifier::getClassType() const
    {
        static const auto* const cls = static_cast<const ::hkClass*>(platform::classes::ClassOf(kClassName));
        return cls;
    }

    void BodyTurnModifier::activate(const ::hkbContext&)
    {
        CB_HITCH("BodyTurnModifier::activate");
        if (m_state) m_state->body.Clear();
    }

    void BodyTurnModifier::update(const ::hkbContext& context, ::hkReal timestep)
    {
        CB_HITCH("BodyTurnModifier::update");
        if (!m_state) m_state = new State;
        const lc::BodyTurn::Leave leave{ Within(m_maxLegs, 90.0f, 0.0f) / kDeg, Within(m_maxTwist, 45.0f, 0.0f) / kDeg, Within(m_maxLean, 30.0f, 0.0f) / kDeg, Within(m_legsTime, 2.0f, 0.1f),
                                         Within(m_bodyTime, 2.0f, 0.15f) };
        RE::Actor*                actor = platform::game::ActorOf(context.m_character);
        std::optional<lc::BodyAsk> ask;
        /// @note In the air the arc is nobody's way.
        if (lc::BodyAsk a; actor && !actor->IsInMidair() && ch::motion::BodyAskOf(actor->GetFormID(), a)) ask = a;
        m_state->body.Step(ask, leave, timestep);
        m_legs = m_state->body.Legs() * kDeg, m_twist = m_state->body.Twist() * kDeg, m_lean = m_state->body.LeanRight() * kDeg;
        /// @note CB's class registration states no output role, so Havok copies no member back.
        if (actor && m_variableBindingSet)
            for (const auto& [member, value] : { std::pair{ "legs", m_legs }, std::pair{ "twist", m_twist }, std::pair{ "lean", m_lean } })
                if (const std::string v = ch::motion::BoundVariable(context, *this, member); !v.empty()) ch::SetGraphFloat(actor, v, value);
    }

    void BodyTurnModifier::modify(const ::hkbContext& context, ::hkbGeneratorOutput& inOut)
    {
        CB_HITCH("BodyTurnModifier::modify");
        if (!m_state || !m_state->body.Any()) return;
        const ::hkbCharacterSetup* setup    = context.m_character ? context.m_character->m_setup.val() : nullptr;
        const ::hkaSkeleton*       skeleton = setup ? setup->m_animationSkeleton.val() : nullptr;
        if (!skeleton || !inOut.isValid(::hkbGeneratorOutput::TRACK_POSE)) return;
        State& s = *m_state;
        if (s.skeleton != skeleton) {
            s.skeleton = skeleton;
            for (std::size_t i = 0; i < s.bones.size(); ++i) s.bones[i] = platform::anim::BoneNamed(*skeleton, kBones[i]);
        }
        platform::anim::ModelPose pose(*skeleton, inOut);
        /// @note Without all of its spine a body would be turned and not turned back.
        for (std::size_t i = 0; i < kNeck; ++i)
            if (!pose.Has(s.bones[i])) return;

        const lc::BodyTurn& b    = s.body;
        const int           com  = s.bones[0];
        const auto          was  = pose.Model(com);
        const ik::Vec3      foot = pose.Model(pose.Parent(com)).t;
        const ik::Quat      tilt = Tilt(b.LeanRight(), b.LeanAhead(), 1.0f);
        /// @note She leans from her feet, and turns where she is.
        pose.Move(com, ik::Rotate(tilt, was.t - foot) + foot - was.t);
        pose.Turn(com, ik::Normalized(Heading(b.Legs()) * tilt * was.r));
        for (std::size_t i = kSpine; i < kNeck; ++i) pose.Turn(s.bones[i], ik::Normalized(Heading((b.Twist() - b.Legs()) / 3.0f) * pose.Model(s.bones[i]).r));
        for (std::size_t i = kNeck; i < s.bones.size(); ++i)
            if (pose.Has(s.bones[i]))
                pose.Turn(s.bones[i], ik::Normalized(Heading(b.Twist() * kLook * 0.5f) * Tilt(b.LeanRight(), b.LeanAhead(), -kLevel * 0.5f) * pose.Model(s.bones[i]).r));

        static std::atomic<bool> logged{ false };
        if (const RE::Actor* actor = platform::game::ActorOf(context.m_character); actor && actor->IsPlayerRef() && std::fabs(b.Legs()) > 0.1f && !logged.exchange(true))
            LOG_INFO("body turn: the first, legs {:.0f} deg to her way, chest {:.0f} into the turn, lean {:.1f}", m_legs, m_twist, m_lean);
    }

    bool BodyTurnModifier::isValid(::hkStringPtr&) const { return true; }

    ::hkbNode* BodyTurnModifier::cloneNode(::hkbBehaviorGraph&) const { return new BodyTurnModifier(*this); }

}  // namespace CB::feature::bodyturn
