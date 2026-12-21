#include "PCH.h"

#include "CharPoseQuery.h"

#include <platform/profile/Hitch.h>
#include <platform/classes/ClassRegistry.h>
#include <platform/game/Character.h>

#include <Animation/Animation/Rig/hkaSkeleton.h>
#include <Behavior/Behavior/BehaviorGraph/hkbBehaviorGraphData.h>
#include <Behavior/Behavior/BehaviorGraph/hkbBehaviorGraphStringData.h>
#include <Behavior/Behavior/Character/hkbCharacter.h>
#include <Behavior/Behavior/Character/hkbCharacterSetup.h>
#include <Behavior/Behavior/Variables/hkbVariableValueSet.h>

#include <algorithm>
#include <cstring>
#include <new>

namespace CB::feature::controller::motion {

    namespace {

        template <class T>
        bool DeclareClass(const char* name)
        {
            struct Ops {
                static void Finish(void* object)
                {
                    if (object) new (object) T(::hkFinishLoadedObjectFlag{});
                }
                static void        Cleanup(void* object) { static_cast<T*>(object)->~T(); }
                static const void* Vtable()
                {
                    alignas(T) unsigned char scratch[sizeof(T)] = {};
                    Finish(scratch);
                    return *reinterpret_cast<const void* const*>(scratch);
                }
            };
            return platform::classes::Declare({ name, sizeof(T), &Ops::Finish, &Ops::Cleanup, &Ops::Vtable });
        }

        constexpr const char* kQuery    = "CBPoseSearchQuery";
        constexpr const char* kModifier = "CBPoseSearchQueryModifier";

        /// @note Registered whatever the flags: a behavior holding the modifier must load.
        [[maybe_unused]] const bool s_declared = DeclareClass<PoseSearchQuery>(kQuery) && DeclareClass<PoseSearchQueryModifier>(kModifier);

    }  // namespace

    PoseSearchQuery::PoseSearchQuery(::hkFinishLoadedObjectFlag flag) : ::hkReferencedObject(flag) {}

    Question& PoseSearchQuery::Get()
    {
        if (!m_question) m_question = new Question;
        return *m_question;
    }

    const ::hkClass* PoseSearchQuery::getClassType() const
    {
        static const auto* const cls = static_cast<const ::hkClass*>(platform::classes::ClassOf(kQuery));
        return cls;
    }

    /// @brief hkbNode::m_userData's bit for a modifier without a modify of its own: hkbModifier::callModify (its source) passes over one that has it.
    /// @note  hkbModifier::modify sets it, so a class that only updates does well to; set on one that poses, the pose is never touched and nothing says so.
    static constexpr ::hkUlong kNoModify = 2;

    PoseSearchQueryModifier::PoseSearchQueryModifier(::hkFinishLoadedObjectFlag flag) : hkbModifier(flag), m_query(flag) { m_userData &= ~kNoModify; }

    PoseSearchQueryModifier::PoseSearchQueryModifier(const PoseSearchQueryModifier& other)
    :   hkbModifier(other),
        m_query(other.m_query),
        m_trajectory(other.m_trajectory),
        m_contacts(other.m_contacts),
        m_pose(other.m_pose),
        m_timestep(0.0f)
    {
        m_userData &= ~kNoModify;
    }

    const ::hkClass* PoseSearchQueryModifier::getClassType() const
    {
        static const auto* const cls = static_cast<const ::hkClass*>(platform::classes::ClassOf(kModifier));
        return cls;
    }

    void PoseSearchQueryModifier::activate(const ::hkbContext& context)
    {
        CB_HITCH("PoseSearchQueryModifier::activate");
        if (PoseSearchQuery* query = m_query.val()) query->Get().pose.Forget();
    }

    void PoseSearchQueryModifier::update(const ::hkbContext& context, ::hkReal timestep)
    {
        CB_HITCH("PoseSearchQueryModifier::update");
        m_timestep             = timestep;
        PoseSearchQuery* query = m_query.val();
        RE::Actor*       actor = platform::game::ActorOf(context.m_character);
        if (!query || !actor) return;
        Question& q     = query->Get();
        q.wantsPath     = m_trajectory;
        q.wantsContacts = m_contacts;
        q.wantsPose     = m_pose;
        FillQuestion(actor, q);
    }

    void PoseSearchQueryModifier::modify(const ::hkbContext& context, ::hkbGeneratorOutput& inOut)
    {
        CB_HITCH("PoseSearchQueryModifier::modify");
        PoseSearchQuery*           query    = m_query.val();
        RE::Actor*                 actor    = platform::game::ActorOf(context.m_character);
        const ::hkbCharacterSetup* setup    = context.m_character ? context.m_character->m_setup.val() : nullptr;
        const ::hkaSkeleton*       skeleton = setup ? setup->m_animationSkeleton.val() : nullptr;
        if (!m_pose || !query || !actor || !skeleton) return;
        Question& q = query->Get();
        if (!q.pose.Watches()) return;
        const int              count = (std::min)(inOut.getNumPoseLocal(), skeleton->m_parentIndices.getSize());
        const ::hkQsTransform* pose  = count > 0 ? inOut.accessPoseLocal() : nullptr;
        if (!pose) return;
        q.pose.Record(
            count,
            [&](int b) {
                const ::hkQsTransform& t = pose[b];
                return hky::locomotion::BoneLocal{ { t.m_translation(0), t.m_translation(1), t.m_translation(2) },
                                                   { t.m_rotation.m_vec(0), t.m_rotation.m_vec(1), t.m_rotation.m_vec(2), t.m_rotation.m_vec(3) } };
            },
            [&](int b) { return static_cast<int>(skeleton->m_parentIndices[b]); }, actor->GetHeading(false), m_timestep);
    }

    bool PoseSearchQueryModifier::isValid(::hkStringPtr& errorString) const { return true; }

    ::hkbNode* PoseSearchQueryModifier::cloneNode(::hkbBehaviorGraph& rootBehavior) const { return new PoseSearchQueryModifier(*this); }

    Question* QuestionOf(const ::hkbContext& context, const std::string& variable, int& at)
    {
        /// @note The root graph's: the loader links every referenced graph's variables into it by name, and it alone holds values.
        const ::hkbBehaviorGraph*           root   = context.m_character ? context.m_character->m_behaviorGraph : nullptr;
        const ::hkbBehaviorGraphData*       data   = root ? root->m_data.val() : nullptr;
        const ::hkbBehaviorGraphStringData* names  = data ? data->m_stringData.val() : nullptr;
        const ::hkbVariableValueSet*        values = root ? root->m_variableValueSet : nullptr;
        if (!names || !values || variable.empty()) return nullptr;
        const auto& all = names->m_variableNames;
        const auto  is  = [&](int i) {
            const char* name = i >= 0 && i < all.getSize() ? all[i].cString() : nullptr;
            return name && variable == name;
        };
        if (!is(at)) {
            at = -1;
            for (int i = 0; i < all.getSize() && at < 0; ++i)
                if (is(i)) at = i;
        }
        if (at < 0 || at >= values->m_wordVariableValues.getSize() || at >= data->m_variableInfos.getSize()) return nullptr;
        if (data->m_variableInfos[at].m_type != ::hkbVariableInfo::VARIABLE_TYPE_POINTER) return nullptr;
        const int slot = values->m_wordVariableValues[at].m_value;
        if (slot < 0 || slot >= values->m_variantVariableValues.getSize()) return nullptr;
        ::hkReferencedObject* object = values->m_variantVariableValues[slot].val();
        static const auto* const cls = static_cast<const ::hkClass*>(platform::classes::ClassOf(kQuery));
        return object && cls && object->getClassType() == cls ? &static_cast<PoseSearchQuery*>(object)->Get() : nullptr;
    }

}  // namespace CB::feature::controller::motion
