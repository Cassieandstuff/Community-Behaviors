#pragma once

#include <hky/layout/CBClipClusterGenerator.h>
#include <hky/layout/CBClipClusterRow.h>
#include <Common/Base/hkBase.h>
#include <Behavior/Behavior/Generator/hkbGenerator.h>

#include <cstddef>

class hkbClipGenerator;

/// @file
/// @brief CBClipClusterGenerator: one node every project of a shared behavior runs, each character playing its own row
///        (its project, its scene role). The layout is schema/generators/CBClipClusterGenerator.yaml's; the row clips
///        are compiled (hky::compile::FillClipClusters).
/// @note  A row clip has a null animationName, so the engine's LoadClips never stamps the shared template; the node binds
///        each character's own clone to the row's animation in that character's roster (ClipBinding) at activation.
/// @note  In a scene (Scenes.h) the node also does what BSSynchronizedClipGenerator does around its clip: it holds the
///        clip's first frame until every participant stands on its mark, and outputs the walk onto the mark. The graph
///        still updates and generates the row clip (so its streaming is the engine's own); the hold is the clone's
///        playback speed, which hkbClipGenerator::update clamps to 0.001: a second's wait plays a millisecond.

namespace CB::feature::sequencer {

    /// @brief CBClipClusterRow.
    struct ClipClusterRow {
        ::hkArray<::hkStringPtr> m_projects;    ///< +0x00
        ::hkStringPtr            m_role;        ///< +0x10
        ::hkStringPtr            m_animation;   ///< +0x18
        ::hkbGenerator*          m_clip;        ///< +0x20, an hkbClipGenerator
    };
    HKY_LAYOUT_CHECK(ClipClusterRow, hky::layout::CBClipClusterRow);

    class ClipClusterGenerator : public ::hkbGenerator {
    public:
        ::hkReferencedObject*     m_triggers;                     ///< +0x48, hkbClipTriggerArray
        ::hkReal                  m_cropStartAmountLocalTime;     ///< +0x50
        ::hkReal                  m_cropEndAmountLocalTime;       ///< +0x54
        ::hkReal                  m_startTime;                    ///< +0x58
        ::hkReal                  m_playbackSpeed;                ///< +0x5c
        ::hkReal                  m_enforcedDuration;             ///< +0x60
        ::hkReal                  m_userControlledTimeFraction;   ///< +0x64
        ::hkInt8                  m_mode;                         ///< +0x68
        ::hkInt8                  m_flags;                        ///< +0x69
        /// @note A template's own (the loaded file's). A clone leaves it empty and reads its template's (Rows()): an
        ///       hkArray of hkStringPtr cannot be copied, and the template outlives every clone made from it.
        ::hkArray<ClipClusterRow> m_rows;                         ///< +0x70
        ::hkReal                  m_getToMarkTime;                ///< +0x80
        ::hkReal                  m_markErrorThreshold;           ///< +0x84
        /// @brief +0x88, runtime: the node whose rows this one plays: itself for a template, its template for a clone.
        const ClipClusterGenerator* m_template;
        /// @brief +0x90, runtime: the row playing; -1 none.
        ::hkInt32                 m_current;
        /// @brief +0x94, runtime: kWarnedRow, kWarnedBind (a missing row or binding was logged), kInScene (the row
        ///        joined a scene at activation).
        ::hkUint32                m_state;

        explicit ClipClusterGenerator(::hkFinishLoadedObjectFlag flag);
        /// @brief The cloneNode copy: reads the template's rows, no row picked.
        ClipClusterGenerator(const ClipClusterGenerator& other);

        const ::hkClass* getClassType() const override;
        /// @brief The pick (the character's project and scene role), the bind of its row clip's clone, and the join of
        ///        the character's scene.
        void             activate(const ::hkbContext& context) override;
        /// @brief In a scene: its mark, the hold on the clip, the walk.
        void             update(const ::hkbContext& context, ::hkReal timestep) override;
        /// @brief In a scene: the first participant to leave ends it (Scenes.h Leave).
        void             deactivate(const ::hkbContext& context) override;
        int              getMaxNumChildren(GetChildrenFlags flags) override;
        void             getChildren(GetChildrenFlags flags, ChildrenInfo& childrenInfo) override;
        bool             isValid(::hkStringPtr& errorString) const override;
        ::hkbNode*       cloneNode(::hkbBehaviorGraph& rootBehavior) const override;
        /// @brief The playing row clip's output, with the world transform of the walk onto the mark while it lasts.
        void             generate(const ::hkbContext& context, const ::hkbGeneratorOutput** activeChildrenOutput,
                                  ::hkbGeneratorOutput& output, ::hkReal timeOffset) override;

    private:
        const ::hkArray<ClipClusterRow>& Rows() const;
        ::hkbGenerator*                  currentChild() const;
        /// @return the character's clone of the playing row clip, null for none.
        ::hkbClipGenerator*              currentClone(const ::hkbContext& context) const;
    };
    HKY_LAYOUT_CHECK(ClipClusterGenerator, hky::layout::CBClipClusterGenerator);
    static_assert(offsetof(ClipClusterGenerator, m_rows) == 0x70);
    static_assert(offsetof(ClipClusterGenerator, m_getToMarkTime) == 0x80);
    static_assert(offsetof(ClipClusterGenerator, m_template) == 0x88);
    static_assert(offsetof(ClipClusterGenerator, m_current) == 0x90);

}  // namespace CB::feature::sequencer
