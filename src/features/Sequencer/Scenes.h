#pragma once

#include <PCH.h>

#include <hky/compile/SharedBehaviors.h>
#include <hky/locomotion/SceneMarks.h>
#include <hky/locomotion/Sequence.h>

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

class hkbCharacter;

/// @file
/// @brief Sequencer scenes: the references that play one sequence together, each in its role. Every participant's
///        CBClipClusterGenerator joins its scene when it activates and plays its own row. The alignment follows the
///        engine's paired scenes (re-paired-doors.md, A1): the lead stays where it stands, every other participant walks
///        onto lead × leadMark⁻¹ × ownMark, and every clip holds its first frame until all stand on their marks.
/// @note  The vanilla scene (BGSSynchronizedAnimationInstance) is not used: it finds its nodes by name over templates
///        every Sequencer participant shares, and a cluster is not a BSSynchronizedClipGenerator.
/// @note  Threads: Start and the end run on the game thread; Join, Step, Pose and Leave run in graph updates, the
///        participants' graphs possibly at once. One lock guards the registry; engine calls happen outside it, on the
///        game thread.

namespace CB::feature::sequencer {

    /// @return the reference whose graph `character` is (an actor, or an object such as a door); null for none.
    RE::TESObjectREFR* RefOf(const ::hkbCharacter* character);

    /// @return `ref`'s role in its scene; hky::relay::kSelfRole outside one.
    std::string RoleOf(RE::FormID ref);

    struct SceneMember {
        RE::TESObjectREFR* ref  = nullptr;
        std::string        role;           ///< the cluster rows it plays, byte-exact
        bool               lead = false;   ///< stays where it stands; exactly one per scene
        /// @brief Set for a member with no graph (a physical door): its world transform, which is also its mark's place.
        ///        It is in the scene from the start, already on its mark (identity), and gets no route variable or event.
        std::optional<hky::locomotion::Bone> placed;
        /// @brief An actor's fields beyond the route, sent in its packet (`side`, `handle`), named as the listener's fields.
        std::vector<std::pair<std::string, hky::locomotion::SeqValue>> fields;
    };

    /// @brief The field every actor's packet carries: the category's route value. The listener maps it to the route variable.
    inline constexpr std::string_view kRouteField = "route";

    /// @brief Start a scene of `category`, the lead first; the actors that are not the lead are put under animation (graph
    ///        bIsSynced, controller kNoSim, as the engine's paired start). With a listener (`shared.listener`), an actor is
    ///        posted a one-step packet on its channel: kind `category`, the route (kRouteField) and its own fields; a reply
    ///        that it failed ends the scene for all. A graph member without one (an object's graph) has its route variable
    ///        set and gets `shared.enterEvent`.
    /// @return false, with nothing left changed, when `category` has no route, a member is already in a scene or no member
    ///         has a graph; false when an actor does not listen for `category` or a graph refuses the enter event, after the
    ///         scene was ended for the others (they get the abort event).
    /// @pre    The game thread.
    bool StartScene(const std::vector<SceneMember>& members, const hky::compile::SharedBehavior& shared, std::string_view category);

    /// @brief `ref`'s cluster activated, standing at `worldNow`.
    /// @return whether `ref` is in a scene that has not ended (false: it plays alone).
    bool Join(RE::FormID ref, const hky::locomotion::Bone& worldNow);

    /// @brief What one participant does this frame.
    struct SceneFrame {
        bool inScene  = false;   ///< false: the participant plays alone, as outside a scene
        bool needMark = false;   ///< its mark is not known yet: sample it (SetMark) when its animation is there
        bool hold     = false;   ///< hold the clip's first frame: not every participant stands on its mark yet
        /// @brief The world transform to output while it walks onto its mark (BSSynchronizedClipGeneratorUtils::generate);
        ///        empty when it is not walking.
        std::optional<hky::locomotion::Bone> walkPose;
    };

    /// @brief Advance `ref`'s part of its scene by `dt`, standing at `worldNow`.
    SceneFrame Step(RE::FormID ref, float dt, float getToMarkTime, float threshold, const hky::locomotion::Bone& worldNow);

    /// @return `ref`'s walk pose for this frame (as the last Step left it); empty when it is not walking.
    std::optional<hky::locomotion::Bone> WalkPose(RE::FormID ref);

    /// @brief `ref`'s mark: its role's annotation track at time 0, identity when its animation has none.
    void SetMark(RE::FormID ref, const hky::locomotion::Bone& mark);

    /// @brief A scene's clock, as any member reads it: the clip of its clock member (the lead, or the first member with a
    ///        graph).
    struct SceneClock {
        bool  released = false;   ///< the clips play: every member stands on its mark
        float time     = 0.0f;    ///< the clock clip's local time, seconds
        /// @brief The clock clip's animation's annotations, every track's, as (time, text), byte-exact; empty until it is bound.
        std::vector<std::pair<float, std::string>> annotations;
    };

    /// @return the clock of `ref`'s scene; empty when `ref` is in no scene or its scene is ending.
    /// @note  For a member with no graph (a physical door), which has no clip of its own to follow.
    std::optional<SceneClock> ClockOf(RE::FormID ref);

    /// @brief `ref`'s clip stands at `localTime`, its animation's annotations `annotations` (read once, when given). Only the
    ///        scene's clock member's count.
    void SetClip(RE::FormID ref, float localTime, std::vector<std::pair<float, std::string>>* annotations);

    /// @brief `ref`'s cluster deactivated: the first participant to leave ends the scene for all (as the engine's
    ///        onClipDeactivated), on the game thread: the others still in it get the done event, and every actor is
    ///        given back to its controller (bIsSynced off, kNoSim cleared).
    void Leave(RE::FormID ref);

}  // namespace CB::feature::sequencer
