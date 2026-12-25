#pragma once

#include <hky/relay/Relay.h>

#include <Behavior/Behavior/Context/hkbContext.h>

/// @file
/// @brief A graph's variables for GraphVar, as the behavior a node or a condition is in declares them.

namespace CB::platform::relay {

    /// @brief The variables of the behavior `context` runs in, typed as that behavior declares them and valued from the root graph, as Havok's own
    ///        expressions read them (hkbCompiledExpressionSet's getVariableValueAsReal).
    /// @note  Why not GraphVar's own path: it types a variable by the ROOT graph's declaration, so a whole number only a referenced behavior declares reads as
    ///        a float: 2 becomes 2.8e-45, which is not 0 but never reaches 1.
    class BehaviorVariables final : public hky::relay::VariableSource {
    public:
        /// @param first  asked before the behavior: what the caller has worked out this frame. Null: nothing
        /// @pre Both outlive this.
        explicit BehaviorVariables(const ::hkbContext& context, const hky::relay::VariableSource* first = nullptr) : m_context(context), m_first(first) {}

        /// @pre `name` is interned (Relay.h's Intern), as GraphVar's argument is.
        bool Read(const char* name, hky::relay::Value& out) const override;

    private:
        const ::hkbContext&               m_context;
        const hky::relay::VariableSource* m_first;
    };

}  // namespace CB::platform::relay
