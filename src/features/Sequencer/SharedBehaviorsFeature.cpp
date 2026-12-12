/// @file
/// @brief Shared behaviors (Sequencer), a compile-time graph feature: for every shared behavior a bundle declares
///        (participation\<name>.json) naming this graph as a participant's, injects the state that references it,
///        entered by a wildcard on the enter event and left on the done and abort events for the participant's exit
///        state (hky::compile::InjectSharedBehavior).
/// @note  The resolver hands over only shared behaviors whose graphs passed the shared-graph checks, so a participant
///        never references a graph that would fail to load (a failed reference fails its whole graph).

#include <feature-sdk/FeatureRegistry.h>

#include <hky/compile/SharedBehaviors.h>

#include <format>
#include <string_view>

namespace CB::feature {

    namespace {

        class SharedBehaviorsFeature final : public IGraphFeature {
        public:
            std::string_view Id() const override { return "cb.shared-behaviors"; }

            bool AppliesTo(const FeatureContext& ctx) const override { return ctx.shared && !ctx.shared->empty(); }

            FeatureResult Apply(hky::decompile::GraphEdit& graph, const FeatureContext& ctx) override
            {
                FeatureResult r;
                if (!ctx.shared || !graph.GraphData()) return r;
                for (const auto& [shared, who] : hky::compile::ParticipationIn(*ctx.shared, ctx.graphKey)) {
                    const auto report = hky::compile::InjectSharedBehavior(graph, *shared, *who);
                    for (const auto& w : report.warnings)
                        ctx.log.Warn(std::format("shared behavior '{}' not entered from '{}': {}", shared->name, ctx.graphKey, w));
                    if (!report.injected) continue;
                    r.applied = true;
                    r.mutations += report.mutations;
                    ctx.log.Info(std::format("shared behavior '{}' entered from '{}' ('{}', exit '{}')", shared->name,
                                             ctx.graphKey, who->stateMachine, who->exitState));
                }
                return r;
            }

            /// @note After the ER gate: the injected wildcard is local and global, and the gate spares local ones, but
            ///       running after it keeps the gate's own counts about the graph as authored.
            std::span<const std::string_view> RunsAfter() const override
            {
                static constexpr std::string_view kAfter[] = { "engine-relay.wildcard-gate" };
                return kAfter;
            }
        };

        CB_REGISTER_FEATURE(SharedBehaviorsFeature);

    }  // namespace

}  // namespace CB::feature
