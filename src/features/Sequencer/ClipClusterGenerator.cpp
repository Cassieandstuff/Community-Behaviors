#include "PCH.h"

#include "ClipClusterGenerator.h"

#include "ClipBinding.h"
#include "Scenes.h"

#include <platform/classes/ClassRegistry.h>
#include <platform/game/Character.h>
#include <platform/profile/Profile.h>
#include <hky/relay/ClipCluster.h>

#include <Animation/Animation/Animation/hkaAnimation.h>
#include <Animation/Animation/Animation/hkaAnimationBinding.h>
#include <Animation/Animation/Playback/Control/Default/hkaDefaultAnimationControl.h>
#include <Behavior/Behavior/BehaviorGraph/hkbBehaviorGraph.h>
#include <Behavior/Behavior/Character/hkbCharacter.h>
#include <Behavior/Behavior/Context/hkbContext.h>
#include <Behavior/Behavior/Generator/Clip/hkbClipGenerator.h>
#include <Behavior/Behavior/Generator/hkbGeneratorOutput.h>
#include <Behavior/Behavior/Generator/hkbGeneratorOutputUtils.h>
#include <Common/Base/Reflection/hkClass.h>

#include <algorithm>
#include <cstring>
#include <new>
#include <optional>
#include <string>
#include <vector>

namespace CB::feature::sequencer {

    namespace {

        constexpr const char* kClassName = "CBClipClusterGenerator";
        constexpr int         kNone      = -1;
        constexpr ::hkUint32  kWarnedRow = 1, kWarnedBind = 2, kInScene = 4, kGaveAnnotations = 8;

        namespace loc = hky::locomotion;

        loc::Bone ToBone(const ::hkQsTransform& t)
        {
            static_assert(sizeof(loc::Bone) == sizeof(::hkQsTransform));
            loc::Bone b;
            std::memcpy(&b, &t, sizeof(b));
            return b;
        }

        loc::Bone WorldOf(const ::hkbContext& context)
        {
            const ::hkQsTransform* world = context.m_character ? context.m_character->m_worldFromModel : nullptr;
            return world ? ToBone(*world) : loc::Bone{};
        }

        /// @return `clip`'s mark for `role`: the transform track of the annotation track named `role` (byte-exact), at
        ///         time 0, as BSSynchronizedClipGenerator::sampleSyncMark takes it; identity when the animation has no such
        ///         track; empty while the animation is not bound yet.
        std::optional<loc::Bone> SampleMark(const ::hkbClipGenerator& clip, const std::string& role)
        {
            const ::hkaAnimationBinding* binding = clip.m_animationControl ? clip.m_animationControl->getAnimationBinding() : nullptr;
            const ::hkaAnimation*        anim    = binding ? static_cast<const ::hkaAnimation*>(binding->m_animation) : nullptr;
            if (!anim) return std::nullopt;
            for (int i = 0; i < anim->m_annotationTracks.getSize(); ++i) {
                const char* name = anim->m_annotationTracks[i].m_trackName.cString();
                if (!name || role != name) continue;
                const ::hkInt16 track = static_cast<::hkInt16>(i);
                ::hkQsTransform mark;
                anim->sampleIndividualTransformTracks(0.0f, &track, 1, &mark);
                return ToBone(mark);
            }
            return loc::Bone{};
        }

        /// @return every annotation of `clip`'s animation, every track's, as (time, text); empty while it is not bound.
        std::vector<std::pair<float, std::string>> AnnotationsOf(const ::hkbClipGenerator& clip)
        {
            std::vector<std::pair<float, std::string>> out;
            const ::hkaAnimationBinding* binding = clip.m_animationControl ? clip.m_animationControl->getAnimationBinding() : nullptr;
            const ::hkaAnimation*        anim    = binding ? static_cast<const ::hkaAnimation*>(binding->m_animation) : nullptr;
            if (!anim) return out;
            for (int i = 0; i < anim->m_annotationTracks.getSize(); ++i)
                for (int k = 0; k < anim->m_annotationTracks[i].m_annotations.getSize(); ++k) {
                    const auto& a = anim->m_annotationTracks[i].m_annotations[k];
                    if (const char* text = a.m_text.cString()) out.emplace_back(a.m_time, text);
                }
            std::sort(out.begin(), out.end(), [](const auto& x, const auto& y) { return x.first < y.first; });
            return out;
        }

        void Finish(void* object)
        {
            if (object) new (object) ClipClusterGenerator(::hkFinishLoadedObjectFlag{});
        }
        void Cleanup(void* object) { static_cast<ClipClusterGenerator*>(object)->~ClipClusterGenerator(); }
        /// @note As the exe's own type infos take it: a finish constructor run on a scratch buffer, its vtable read off.
        const void* Vtable()
        {
            alignas(ClipClusterGenerator) unsigned char scratch[sizeof(ClipClusterGenerator)] = {};
            Finish(scratch);
            return *reinterpret_cast<const void* const*>(scratch);
        }
        /// @note Registered whatever the flags: an unregistered class name loads with a null vtable.
        [[maybe_unused]] const bool s_declared = platform::classes::Declare(
            { kClassName, sizeof(ClipClusterGenerator), &Finish, &Cleanup, &Vtable });

        const char* NameOf(const ::hkbNode& node) { return node.m_name.cString() ? node.m_name.cString() : ""; }

    }  // namespace

    ClipClusterGenerator::ClipClusterGenerator(::hkFinishLoadedObjectFlag flag) : hkbGenerator(flag), m_rows(flag)
    {
        m_template = this;
        m_current  = kNone;
        m_state    = 0;
    }

    ClipClusterGenerator::ClipClusterGenerator(const ClipClusterGenerator& other) :
        hkbGenerator(other),
        m_triggers(other.m_triggers),
        m_cropStartAmountLocalTime(other.m_cropStartAmountLocalTime),
        m_cropEndAmountLocalTime(other.m_cropEndAmountLocalTime),
        m_startTime(other.m_startTime),
        m_playbackSpeed(other.m_playbackSpeed),
        m_enforcedDuration(other.m_enforcedDuration),
        m_userControlledTimeFraction(other.m_userControlledTimeFraction),
        m_mode(other.m_mode),
        m_flags(other.m_flags),
        m_getToMarkTime(other.m_getToMarkTime),
        m_markErrorThreshold(other.m_markErrorThreshold),
        m_template(other.m_template ? other.m_template : &other),
        m_current(kNone),
        m_state(0)
    {
    }

    const ::hkArray<ClipClusterRow>& ClipClusterGenerator::Rows() const { return m_template ? m_template->m_rows : m_rows; }

    const ::hkClass* ClipClusterGenerator::getClassType() const
    {
        static const auto* const cls = static_cast<const ::hkClass*>(platform::classes::ClassOf(kClassName));
        return cls;
    }

    ::hkbGenerator* ClipClusterGenerator::currentChild() const
    {
        const auto& rows = Rows();
        return m_current >= 0 && m_current < rows.getSize() ? rows[m_current].m_clip : nullptr;
    }

    ::hkbClipGenerator* ClipClusterGenerator::currentClone(const ::hkbContext& context) const
    {
        ::hkbGenerator* clip = currentChild();
        if (!clip || !context.m_character || !context.m_character->m_behaviorGraph) return nullptr;
        return static_cast<::hkbClipGenerator*>(context.m_character->m_behaviorGraph->getOrCreateNodeClone(clip));
    }

    void ClipClusterGenerator::activate(const ::hkbContext& context)
    {
        CB_ZONE(zone, "Clip cluster activate");
        m_current = kNone;
        m_state &= ~(kInScene | kGaveAnnotations);
        const RE::BShkbAnimationGraph* graph   = platform::game::GraphOf(context.m_character);
        const RE::TESObjectREFR*       ref     = RefOf(context.m_character);
        const std::string              project = graph && graph->projectName.c_str() ? graph->projectName.c_str() : "";
        const std::string              role    = ref ? RoleOf(ref->GetFormID()) : std::string(hky::relay::kSelfRole);

        const auto&                            rows = Rows();
        std::vector<hky::relay::ClusterRowKey> keys;
        std::vector<std::vector<std::string>>  names(static_cast<std::size_t>(rows.getSize()));
        keys.reserve(names.size());
        for (int i = 0; i < rows.getSize(); ++i) {
            auto& n = names[static_cast<std::size_t>(i)];
            for (int p = 0; p < rows[i].m_projects.getSize(); ++p)
                if (const char* s = rows[i].m_projects[p].cString()) n.emplace_back(s);
            keys.push_back({ n, rows[i].m_role.cString() ? rows[i].m_role.cString() : "" });
        }
        const int row = hky::relay::PickClusterRow(keys, project, role);
        if (row < 0) {
            if (!(m_state & kWarnedRow))
                LOG_WARN("[clip-cluster] '{}': no row for project '{}' as '{}' - it plays nothing", NameOf(*this), project, role);
            m_state |= kWarnedRow;
            return;
        }
        ::hkbGenerator* clip = rows[row].m_clip;
        auto* clone = clip && context.m_character && context.m_character->m_behaviorGraph
                          ? static_cast<::hkbClipGenerator*>(context.m_character->m_behaviorGraph->getOrCreateNodeClone(clip))
                          : nullptr;
        const char* animation = rows[row].m_animation.cString();
        if (!Bind(context.m_character, clone, animation ? animation : "")) {
            if (!(m_state & kWarnedBind))
                LOG_WARN("[clip-cluster] '{}': project '{}' has no roster entry for '{}' (its folder is in no Characters\\ "
                         "file of the project) - it plays nothing", NameOf(*this), project, animation ? animation : "");
            m_state |= kWarnedBind;
            return;
        }
        m_current = row;
        if (ref && role != hky::relay::kSelfRole && Join(ref->GetFormID(), WorldOf(context))) {
            m_state |= kInScene;
            clone->m_playbackSpeed = 0.0f;
        }
    }

    void ClipClusterGenerator::update(const ::hkbContext& context, ::hkReal timestep)
    {
        if (!(m_state & kInScene)) return;
        ::hkbClipGenerator*      clone = currentClone(context);
        const RE::TESObjectREFR* ref   = RefOf(context.m_character);
        if (!clone || !ref) return;
        const auto* clip  = static_cast<const ::hkbClipGenerator*>(currentChild());
        const SceneFrame frame = Step(ref->GetFormID(), timestep, m_getToMarkTime, m_markErrorThreshold, WorldOf(context));
        if (!frame.inScene) {
            m_state &= ~kInScene;
            clone->m_playbackSpeed = clip->m_playbackSpeed;
            return;
        }
        if (frame.needMark)
            if (const auto mark = SampleMark(*clone, RoleOf(ref->GetFormID()))) SetMark(ref->GetFormID(), *mark);
        clone->m_playbackSpeed = frame.hold ? 0.0f : clip->m_playbackSpeed;
        /// @note The annotations once an activation: the scene keeps them.
        auto annotations = (m_state & kGaveAnnotations) ? std::vector<std::pair<float, std::string>>() : AnnotationsOf(*clone);
        if (!annotations.empty()) m_state |= kGaveAnnotations;
        SetClip(ref->GetFormID(), clone->m_localTime, annotations.empty() ? nullptr : &annotations);
    }

    void ClipClusterGenerator::deactivate(const ::hkbContext& context)
    {
        if (!(m_state & kInScene)) return;
        m_state &= ~kInScene;
        if (::hkbClipGenerator* clone = currentClone(context)) clone->m_playbackSpeed = static_cast<const ::hkbClipGenerator*>(currentChild())->m_playbackSpeed;
        if (const RE::TESObjectREFR* ref = RefOf(context.m_character)) Leave(ref->GetFormID());
    }

    int ClipClusterGenerator::getMaxNumChildren(GetChildrenFlags flags)
    {
        (void)flags;
        return Rows().getSize();
    }

    /// @note Active only: the playing row clip alone. Otherwise every row clip, so the graph's walks (linking, and
    ///       LoadClips, which skips them for their null animationName) see them all.
    void ClipClusterGenerator::getChildren(GetChildrenFlags flags, ChildrenInfo& childrenInfo)
    {
        if (flags & FLAG_ACTIVE_ONLY) {
            ::hkbGenerator* child = currentChild();
            childrenInfo.m_childInfos.setSize(child ? 1 : 0);
            if (child) childrenInfo.m_childInfos[0].m_node = child;
            return;
        }
        const auto& rows = Rows();
        int         n    = 0;
        childrenInfo.m_childInfos.setSize(rows.getSize());
        for (int i = 0; i < rows.getSize(); ++i)
            if (rows[i].m_clip) childrenInfo.m_childInfos[n++].m_node = rows[i].m_clip;
        childrenInfo.m_childInfos.setSize(n);
    }

    bool ClipClusterGenerator::isValid(::hkStringPtr& errorString) const
    {
        if (Rows().getSize() == 0) {
            errorString = "No row: the cluster plays nothing.";
            return false;
        }
        return true;
    }

    ::hkbNode* ClipClusterGenerator::cloneNode(::hkbBehaviorGraph& rootBehavior) const
    {
        (void)rootBehavior;
        return new ClipClusterGenerator(*this);
    }

    void ClipClusterGenerator::generate(const ::hkbContext& context, const ::hkbGeneratorOutput** activeChildrenOutput,
                                        ::hkbGeneratorOutput& output, ::hkReal timeOffset)
    {
        (void)timeOffset;
        if (!currentChild() || !activeChildrenOutput || !activeChildrenOutput[0]) return;
        if (&output != activeChildrenOutput[0]) ::hkbGeneratorOutputUtils::copyGeneratorOutput(*activeChildrenOutput[0], output);
        if (!(m_state & kInScene) || !output.isValid(::hkbGeneratorOutput::TRACK_WORLD_FROM_MODEL)) return;
        const RE::TESObjectREFR* ref = RefOf(context.m_character);
        const auto               pose = ref ? WalkPose(ref->GetFormID()) : std::nullopt;
        if (!pose) return;
        /// @note As BSSynchronizedClipGeneratorUtils::generate: the world transform itself, which the actor follows while
        ///       its graph's bIsSynced takes the animation's motion (StartScene sets it).
        std::memcpy(&output.accessWorldFromModel(), &*pose, sizeof(::hkQsTransform));
        output.getTrackHeader(::hkbGeneratorOutput::TRACK_WORLD_FROM_MODEL).m_onFraction = 1.0f;
    }

}  // namespace CB::feature::sequencer
