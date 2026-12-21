#pragma once

#include <hky/layout/CBPoseSearchQuery.h>
#include <hky/layout/CBPoseSearchQueryModifier.h>
#include <Common/Base/hkBase.h>
#include <Behavior/Behavior/BehaviorGraph/hkbBehaviorGraph.h>
#include <Behavior/Behavior/Context/hkbContext.h>
#include <Behavior/Behavior/Generator/hkbGeneratorOutput.h>
#include <Behavior/Behavior/Modifier/hkbModifier.h>

#include <hky/locomotion/PoseHistory.h>
#include <hky/locomotion/PoseSearch.h>

#include <cstdint>
#include <string>

/// @file
/// @brief What a character asks of its pose search, as one object of its own: CBPoseSearchQuery, held by an object pointer variable, filled by
///        CBPoseSearchQueryModifier and read by the channels bound to it (their `source`). The player's and an NPC's alike.
/// @note  How the engine passes it on (hkbVariableBindingSet's copyBinding, 0x140b048e0): a pointer goes from the variable to the member and
///        never back, and where a character's variable holds nothing the engine makes an object of the member's class for it first. So the
///        modifier fills what it is handed, every character has its own, and the variable must have no value in the file.
/// @note  Why the channels read it by name and hold no pointer: one channel object serves every character's graph.

namespace CB::feature::controller::motion {

    /// @brief What the object holds. @note One character's graph updates on one thread at a time, so nothing in it is locked.
    struct Question {
        hky::locomotion::QueryTrajectory path{};                ///< where the character was, is and will be (anim::features' times)
        float                            desiredX = 0, desiredY = 0;   ///< what is wanted of it: world space, game units/s
        bool                             have = false;          ///< `path` and the request hold
        float                            down = 0;              ///< seconds until a foot comes down, below 0 since it has
        bool                             downAsked = false;     ///< `down` holds
        hky::locomotion::PoseHistory     pose;                  ///< the bones as the graph has drawn them
        bool                             wantsPath = false, wantsContacts = false, wantsPose = false;   ///< what the modifier asks for; none before it ran
        std::uint64_t                    frame = 0;             ///< the character's movement frame it was filled in
    };

    /// @brief CBPoseSearchQuery. Never in a file: the engine makes it (the file's note).
    class PoseSearchQuery : public ::hkReferencedObject {
    public:
        Question* m_question;   ///< +0x10, made when first asked for
        void*     m_unused;     ///< +0x18

        explicit PoseSearchQuery(::hkFinishLoadedObjectFlag flag);
        ~PoseSearchQuery() override { delete m_question; }
        Question&        Get();
        const ::hkClass* getClassType() const override;
    };
    HKY_LAYOUT_CHECK(PoseSearchQuery, hky::layout::CBPoseSearchQuery);

    class PoseSearchQueryModifier : public ::hkbModifier {
    public:
        ::hkRefPtr<PoseSearchQuery> m_query;        ///< +0x50, the character's own (the engine's binding copy counts it)
        ::hkBool                    m_trajectory;   ///< +0x58
        ::hkBool                    m_contacts;     ///< +0x59
        ::hkBool                    m_pose;         ///< +0x5a
        ::hkReal                    m_timestep;     ///< +0x5c, runtime

        explicit PoseSearchQueryModifier(::hkFinishLoadedObjectFlag flag);
        PoseSearchQueryModifier(const PoseSearchQueryModifier& other);

        const ::hkClass* getClassType() const override;
        /// @brief The pose starts over: what was drawn before it ran does not follow on.
        void             activate(const ::hkbContext& context) override;
        /// @brief Fills the object for this frame, unless a search already has (FillQuestion).
        void             update(const ::hkbContext& context, ::hkReal timestep) override;
        /// @brief Records the bones the bound channels measure, as the generator it wraps has posed them.
        void             modify(const ::hkbContext& context, ::hkbGeneratorOutput& inOut) override;
        bool             isValid(::hkStringPtr& errorString) const override;
        ::hkbNode*       cloneNode(::hkbBehaviorGraph& rootBehavior) const override;
    };
    HKY_LAYOUT_CHECK(PoseSearchQueryModifier, hky::layout::CBPoseSearchQueryModifier);

    /// @brief The object the variable named `variable` (byte-exact) holds for `context`'s character.
    /// @param at the variable's index as last found, kept by the caller; -1 at first
    /// @return null when the graph has no such variable or it holds no CBPoseSearchQuery (no modifier is bound to it)
    Question* QuestionOf(const ::hkbContext& context, const std::string& variable, int& at);

    /// @brief `question` for `actor` as it moves now; does nothing a second time in one movement frame.
    /// @note  Whoever needs it first fills it. A modifier is updated after the generator it wraps, so left to the modifier alone the search inside
    ///        would always read the frame before.
    void FillQuestion(RE::Actor* actor, Question& question);

}  // namespace CB::feature::controller::motion
