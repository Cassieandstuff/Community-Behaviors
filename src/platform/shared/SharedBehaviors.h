#pragma once

#include <hky/compile/SharedBehaviors.h>

#include <functional>
#include <vector>

/// @file
/// @brief The shared behaviors (the bundles' `participation\<name>.json`) as the game runs them, for a feature's runtime
///        half: which projects take part, their routes and events. The compile half reads the same list through
///        FeatureContext::shared.

namespace CB::platform::shared {

    using Source = std::function<const std::vector<hky::compile::SharedBehavior>&()>;

    /// @brief The plugin hands over its resolver's list once the resolver is initialised.
    /// @pre   `source` may be called from the game thread for the rest of the run.
    void Publish(Source source);

    /// @return every shared behavior that passed its checks; empty before Publish.
    /// @note  The first call may run the shared-graph checks (once, memoized by the resolver).
    const std::vector<hky::compile::SharedBehavior>& All();

    /// @brief A shared behavior and one of its participants.
    struct Participation {
        const hky::compile::SharedBehavior*            shared      = nullptr;
        const hky::compile::SharedBehaviorParticipant* participant = nullptr;
        explicit operator bool() const { return shared && participant; }
    };

    /// @return the first shared behavior routing `category` in which the project `projectName` (a running graph's
    ///         BShkbAnimationGraph::projectName) takes part; empty for none.
    Participation Find(std::string_view projectName, std::string_view category);

}  // namespace CB::platform::shared
