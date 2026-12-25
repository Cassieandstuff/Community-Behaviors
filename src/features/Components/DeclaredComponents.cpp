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

        /// @brief A components.tsv field: backslash, tab, newline and carriage return escaped as \\, \t, \n and \r, so a
        ///        row is always one line of tab-separated fields.
        std::string Esc(std::string_view s)
        {
            std::string out;
            out.reserve(s.size());
            for (const char c : s) {
                if (c == '\\') out += "\\\\";
                else if (c == '\t') out += "\\t";
                else if (c == '\n') out += "\\n";
                else if (c == '\r') out += "\\r";
                else out += c;
            }
            return out;
        }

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
                    /// @brief One components.tsv row: graph, kind, name, type, value, source, outcome (a fixed word: added,
                    ///        graph-own, already, type-clash, value-differs, case-clash, failed), other (who holds the name:
                    ///        a source, `graph`, or -), detail (free text).
                    const auto report = [&](std::string_view outcome, std::string_view other, std::string_view detail) {
                        if (ctx.components)
                            ctx.components->Row(std::format("{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}", Esc(ctx.graphKey),
                                                            d.isEvent ? "event" : "variable", Esc(d.name), d.isEvent ? "-" : d.varType,
                                                            Esc(ValueText(d)), Esc(d.source), outcome, Esc(other.empty() ? "-" : other),
                                                            Esc(detail.empty() ? "-" : detail)));
                    };
                    const auto clash = [&](std::string_view outcome, std::string_view other, const std::string& why) {
                        ctx.log.Warn(std::format("components: {}: {}'s '{}' is skipped: {}", ctx.graphKey, d.source, d.name, why));
                        report(outcome, other, why);
                    };
                    auto&       mine  = d.isEvent ? declaredEvents : declaredVars;
                    const auto  prior = mine.find(d.name);
                    const bool  known = d.isEvent ? graph.EventIndex(d.name).has_value() : graph.VariableIndex(d.name).has_value();
                    if (known) {
                        const std::string other = prior != mine.end() ? prior->second.source : std::string("graph");
                        const std::string owner = prior != mine.end() ? prior->second.source : std::string("the graph");
                        const auto        same  = [&] {
                            if (prior != mine.end()) report("already", other, "already declared by " + owner);
                            else report("graph-own", other, "the graph declares it");
                        };
                        if (d.isEvent) {
                            same();
                            continue;
                        }
                        const auto type = graph.VariableType(d.name);
                        if (type && *type != d.varType) {
                            clash("type-clash", other, std::format("{} declares it {}", owner, *type));
                            continue;
                        }
                        const auto value = graph.VariableValue(d.name);
                        if (value && (value->first != d.value || value->second != d.quad)) {
                            clash("value-differs", other, std::format("{}'s starting value is kept", owner));
                            continue;
                        }
                        same();
                        continue;
                    }
                    if (const auto twin = graph.CaseTwin(d.name, d.isEvent)) {
                        const auto        holder = mine.find(*twin);
                        const std::string other  = holder != mine.end() ? holder->second.source : std::string("graph");
                        clash("case-clash", other, std::format("'{}' is declared, which the game can't tell apart from it", *twin));
                        continue;
                    }
                    std::string err;
                    const float quad[4] = { d.quad[0], d.quad[1], d.quad[2], d.quad[3] };
                    const Add   added   = d.isEvent ? graph.AddEvent(d.name, err) : graph.DeclareVariable(d.name, d.varType, d.value, quad, err);
                    if (added == Add::Failed) {
                        ctx.log.Warn(std::format("components: {}: {}'s '{}' failed: {}", ctx.graphKey, d.source, d.name, err));
                        report("failed", "-", err);
                        continue;
                    }
                    mine.emplace(d.name, d);
                    ++r.mutations;
                    report("added", "-", "-");
                }
                r.applied = r.mutations > 0;
                return r;
            }
        };

        CB_REGISTER_FEATURE(DeclaredComponents);

    }  // namespace

}  // namespace CB::feature
