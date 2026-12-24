/// @file
/// @brief cb.declared-components: the variables and events BDI's files and other plugins declare (<CB-Components.h>),
///        compiled into each graph they scope.
/// @note  BDI appends symbols at run time because nothing else could recompile a symbol table; CB does, so a declaration
///        becomes part of the compile and the names are simply in the bytes. Plugins hand over data only, so nothing of
///        theirs runs here.

#include <feature-sdk/FeatureRegistry.h>

#include <bit>
#include <format>
#include <map>
#include <string>
#include <string_view>

namespace CB::feature {

    namespace {

        std::string ValueText(const SymbolDecl& d)
        {
            if (d.isEvent) return "-";
            if (d.varType == "VARIABLE_TYPE_REAL") return std::format("{}", std::bit_cast<float>(d.value));
            if (d.varType == "VARIABLE_TYPE_VECTOR3" || d.varType == "VARIABLE_TYPE_VECTOR4" || d.varType == "VARIABLE_TYPE_QUATERNION")
                return std::format("({} {} {} {})", d.quad[0], d.quad[1], d.quad[2], d.quad[3]);
            return std::to_string(d.value);
        }

        /// @brief Declares every component scoped to this graph, in the one order (ctx.symbols): the graph's own
        ///        declaration first, then BDI's files, then plugins by sender. The first wins; every later one that
        ///        disagrees (another type, another starting value, a name apart only by case) is skipped and reported with
        ///        both owners.
        class DeclaredComponents final : public IGraphFeature {
        public:
            std::string_view Id() const override { return "cb.declared-components"; }

            bool AppliesTo(const FeatureContext& ctx) const override { return ctx.symbols != nullptr; }

            FeatureResult Apply(hky::decompile::GraphEdit& graph, const FeatureContext& ctx) override
            {
                if (!graph.GraphData()) return {};
                using Add = hky::decompile::GraphEdit::Add;
                FeatureResult r;
                /// @brief What this run declared, by name: a later declaration of the name is compared with it.
                std::map<std::string, SymbolDecl, std::less<>> declaredVars, declaredEvents;
                for (const SymbolDecl& d : ctx.symbols->For(ctx.graphKey)) {
                    const auto report = [&](const std::string& outcome) {
                        if (ctx.components)
                            ctx.components->Row(std::format("{}\t{}\t{}\t{}\t{}\t{}\t{}", ctx.graphKey, d.isEvent ? "event" : "variable", d.name,
                                                            d.isEvent ? "-" : d.varType, ValueText(d), d.source, outcome));
                    };
                    const auto clash = [&](const std::string& outcome) {
                        ctx.log.Warn(std::format("components: {}: {}'s '{}' is skipped: {}", ctx.graphKey, d.source, d.name, outcome));
                        report(outcome);
                    };
                    auto&       mine  = d.isEvent ? declaredEvents : declaredVars;
                    const auto  prior = mine.find(d.name);
                    const bool  known = d.isEvent ? graph.EventIndex(d.name).has_value() : graph.VariableIndex(d.name).has_value();
                    if (known) {
                        if (d.isEvent) {
                            report(prior != mine.end() ? "already declared by " + prior->second.source : "the graph's own");
                            continue;
                        }
                        const std::string owner = prior != mine.end() ? prior->second.source : std::string("the graph");
                        const auto        type  = graph.VariableType(d.name);
                        if (type && *type != d.varType) {
                            clash(std::format("type clash: {} declares it {}", owner, *type));
                            continue;
                        }
                        const auto value = graph.VariableValue(d.name);
                        if (value && (value->first != d.value || value->second != d.quad)) {
                            clash(std::format("value differs: {}'s starting value is kept", owner));
                            continue;
                        }
                        report(prior != mine.end() ? "already declared by " + prior->second.source : "the graph's own");
                        continue;
                    }
                    if (const auto twin = graph.CaseTwin(d.name, d.isEvent)) {
                        clash(std::format("case clash with '{}', which the game can't tell apart from it", *twin));
                        continue;
                    }
                    std::string err;
                    const float quad[4] = { d.quad[0], d.quad[1], d.quad[2], d.quad[3] };
                    const Add   added   = d.isEvent ? graph.AddEvent(d.name, err) : graph.DeclareVariable(d.name, d.varType, d.value, quad, err);
                    if (added == Add::Failed) {
                        ctx.log.Warn(std::format("components: {}: {}'s '{}' failed: {}", ctx.graphKey, d.source, d.name, err));
                        report("failed: " + err);
                        continue;
                    }
                    mine.emplace(d.name, d);
                    ++r.mutations;
                    report("added");
                }
                r.applied = r.mutations > 0;
                return r;
            }
        };

        CB_REGISTER_FEATURE(DeclaredComponents);

    }  // namespace

}  // namespace CB::feature
