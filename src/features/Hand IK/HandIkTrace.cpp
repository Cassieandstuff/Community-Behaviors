#include "PCH.h"

#include <platform/hooks/Override.h>

#include <Common/Base/hkBase.h>
#include <Behavior/Behavior/BehaviorGraph/hkbBehaviorGraph.h>
#include <Behavior/Behavior/Character/hkbCharacter.h>
#include <Behavior/Behavior/Context/hkbContext.h>
#include <Behavior/Behavior/Generator/Blender/hkbBlenderGenerator.h>
#include <Behavior/Behavior/Generator/hkbGeneratorOutput.h>
#include <Behavior/Behavior/Modifier/HandIkControls/hkbHandIkControlsModifier.h>

#include <PluginLogger.h>

#include <cstring>
#include <format>
#include <map>
#include <mutex>
#include <string>
#include <utility>

/// @brief A temporary trace of the hand IK tracks along their way up: the controls node, the gesture blend above it,
///        the graph's root generate, and the hand IK driver (HandIkSolve.cpp). Each site logs when a hand track
///        turns on or off for a character with a hand IK driver, so one run shows where the tracks are lost.
/// @note  Found 2026-12-12: the output foot IK and the driver get is a copy of the graph's stored output (FUN_140ad1390
///        copies every track whose on-fraction is above 0), and track 13 never arrived on there.
namespace CB::feature::handik
{
    namespace hooks = CB::platform::hooks;

    namespace
    {
        constexpr int kMaxLinesPerSite = 40;

        struct SiteState
        {
            bool on13 = false, on17 = false;
        };

        /// @note The SDK's track accessors are not const; nothing here writes.
        std::string Headers(const ::hkbGeneratorOutput& constOutput)
        {
            ::hkbGeneratorOutput& output = const_cast<::hkbGeneratorOutput&>(constOutput);
            std::string line = std::format(" tracks {}", output.getNumTracks());
            for (int t : { 13, 14, 17, 18 }) {
                if (!output.isValid(t)) break;
                const auto& h = output.getTrackHeader(t);
                line += std::format(" [{}] cap {} n {} size {} on {:.3f}", t, h.m_capacity, h.m_numData, h.m_elementSizeBytes, h.m_onFraction);
                if (h.m_onFraction > 0.0f && h.m_capacity * h.m_elementSizeBytes >= 0x40) {
                    const float* d = static_cast<const float*>(output.getTrackData(t));
                    line += std::format(" target ({:.1f}, {:.1f}, {:.1f}, w {:.2f}) transform on {:.2f}", d[0], d[1], d[2], d[3], d[14]);
                }
            }
            return line;
        }
    }  // namespace

    /// @brief Logs `output`'s hand tracks at `site` when track 13 or 17 turned on or off since the last call for
    ///        `character`.
    void TraceHandTracks(const char* site, const ::hkbCharacter* character, const ::hkbGeneratorOutput& constOutput)
    {
        ::hkbGeneratorOutput& output = const_cast<::hkbGeneratorOutput&>(constOutput);
        if (!character || !character->m_handIkDriver.val() || !output.isValid(17)) return;
        static std::mutex                                                       lock;
        static std::map<std::pair<std::string, const void*>, SiteState>         states;
        static std::map<std::string, int>                                       lines;
        const bool                                                              on13 = output.getTrackHeader(13).m_onFraction > 0.0f;
        const bool                                                              on17 = output.getTrackHeader(17).m_onFraction > 0.0f;
        std::scoped_lock                                                        guard(lock);
        SiteState&                                                              s = states[{ site, character }];
        if (s.on13 == on13 && s.on17 == on17) return;
        s.on13 = on13;
        s.on17 = on17;
        int& n = lines[site];
        if (n >= kMaxLinesPerSite) return;
        ++n;
        LOG_INFO("hand IK trace: {} (character {}, output {}):{}", site, static_cast<const void*>(character),
                 static_cast<const void*>(&output), Headers(output));
    }

    namespace
    {
        using ControlsModify = hooks::Override<&::hkbHandIkControlsModifier::modify>;
        using BlendGenerate  = hooks::Override<&::hkbBlenderGenerator::generate>;
        using RootGenerate   = hooks::Override<static_cast<void (::hkbBehaviorGraph::*)(const ::hkbContext&, ::hkbGeneratorOutput&, bool, ::hkReal, bool)>(
            &::hkbBehaviorGraph::generate)>;

        void OnControlsModify(ControlsModify::Next next, ::hkbHandIkControlsModifier* self, const ::hkbContext& context, ::hkbGeneratorOutput& inOut)
        {
            next(self, context, inOut);
            TraceHandTracks("after the controls", context.m_character, inOut);
        }

        void OnBlendGenerate(BlendGenerate::Next next, ::hkbBlenderGenerator* self, const ::hkbContext& context,
                             const ::hkbGeneratorOutput** activeChildrenOutput, ::hkbGeneratorOutput& output, ::hkReal timeOffset)
        {
            next(self, context, activeChildrenOutput, output, timeOffset);
            const char* name = self->m_name.cString();
            if (name && std::strcmp(name, "TR_GestureBlend") == 0) TraceHandTracks("after TR_GestureBlend", context.m_character, output);
        }

        void OnRootGenerate(RootGenerate::Next next, ::hkbBehaviorGraph* self, const ::hkbContext& context, ::hkbGeneratorOutput& output,
                            bool setCharacterPose, ::hkReal timeOffset, bool doUpdateActiveNodesFirst)
        {
            next(self, context, output, setCharacterPose, timeOffset, doUpdateActiveNodesFirst);
            TraceHandTracks("after the graph's root generate", context.m_character, output);
        }

        [[maybe_unused]] const bool s_controls = ControlsModify::Subscribe(&OnControlsModify, hooks::Priority::Normal, "HandIkTrace", "hand_ik");
        [[maybe_unused]] const bool s_blend    = BlendGenerate::Subscribe(&OnBlendGenerate, hooks::Priority::Normal, "HandIkTrace", "hand_ik");
        [[maybe_unused]] const bool s_root     = RootGenerate::Subscribe(&OnRootGenerate, hooks::Priority::Normal, "HandIkTrace", "hand_ik");
    }  // namespace

}  // namespace CB::feature::handik
