#include "PCH.h"

#include "ClipClusterGenerator.h"

#include "ClipBinding.h"
#include "Scenes.h"

#include <platform/classes/ClassRegistry.h>
#include <platform/game/Character.h>
#include <platform/profile/Profile.h>
#include <hky/relay/ClipCluster.h>

#include <Behavior/Behavior/BehaviorGraph/hkbBehaviorGraph.h>
#include <Behavior/Behavior/Character/hkbCharacter.h>
#include <Behavior/Behavior/Context/hkbContext.h>
#include <Behavior/Behavior/Generator/Clip/hkbClipGenerator.h>
#include <Behavior/Behavior/Generator/hkbGeneratorOutput.h>
#include <Behavior/Behavior/Generator/hkbGeneratorOutputUtils.h>
#include <Common/Base/Reflection/hkClass.h>

#include <new>
#include <string>
#include <vector>

namespace CB::feature::sequencer {

    namespace {

        constexpr const char* kClassName = "CBClipClusterGenerator";
        constexpr int         kNone      = -1;
        constexpr ::hkUint32  kWarnedRow = 1, kWarnedBind = 2;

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
        m_warned   = 0;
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
        m_warned(0)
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

    void ClipClusterGenerator::activate(const ::hkbContext& context)
    {
        CB_ZONE(zone, "Clip cluster activate");
        m_current = kNone;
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
            if (!(m_warned & kWarnedRow))
                LOG_WARN("[clip-cluster] '{}': no row for project '{}' as '{}' - it plays nothing", NameOf(*this), project, role);
            m_warned |= kWarnedRow;
            return;
        }
        ::hkbGenerator* clip = rows[row].m_clip;
        auto* clone = clip && context.m_character && context.m_character->m_behaviorGraph
                          ? static_cast<::hkbClipGenerator*>(context.m_character->m_behaviorGraph->getOrCreateNodeClone(clip))
                          : nullptr;
        const char* animation = rows[row].m_animation.cString();
        if (!Bind(context.m_character, clone, animation ? animation : "")) {
            if (!(m_warned & kWarnedBind))
                LOG_WARN("[clip-cluster] '{}': project '{}' has no roster entry for '{}' - it plays nothing", NameOf(*this),
                         project, animation ? animation : "");
            m_warned |= kWarnedBind;
            return;
        }
        m_current = row;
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
        (void)context;
        (void)timeOffset;
        if (!currentChild() || !activeChildrenOutput || !activeChildrenOutput[0]) return;
        if (&output != activeChildrenOutput[0]) ::hkbGeneratorOutputUtils::copyGeneratorOutput(*activeChildrenOutput[0], output);
    }

}  // namespace CB::feature::sequencer
