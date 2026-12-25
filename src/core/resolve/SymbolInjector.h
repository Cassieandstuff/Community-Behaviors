#pragma once

// SymbolInjector — compile-time behavior-symbol injection, the static equivalent
// of Behavior Data Injector (BDI).
//
// BDI is a runtime SKSE plugin that appends behavior events/variables to a graph
// after it loads — a workaround for the fact that, pre-Behavior-Relay, nobody
// could recompile a graph's symbol table. BR *does* recompile it, so the same job
// becomes a compile-time union: read the declarations, merge them into the graph's
// hkbBehaviorGraphData before it serializes (the cb.declared-components feature), and the symbols are simply *in* the
// bytes — no runtime append, name->index consistency across the whole project by
// construction (spec §6).
//
// Format is BDI's own, so every mod already shipping a BDI config works unchanged:
// SKSE/Plugins/BehaviorDataInjector/<name>_BDI.json is a flat JSON array of
//     { "projectPath": "actors\\Character", "type": "kInt|kBool|kFloat|kEvent",
//       "name": "MyVar", "value": 123 }
// projectPath scopes a symbol to a behavior project (segment-prefix match, so
// "Actors" broadcasts to every actor project, "actors\\Character" targets one);
// type discriminates variable (kInt/kBool/kFloat, with value) from event (kEvent).

#include <config/components/Components.h>
#include <feature-sdk/IGraphFeature.h>   // CB::feature::ISymbolDecls / SymbolDecl

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace CB {

    /// @brief Loads BDI's declarations and other plugins' (<CB-Components.h>), and serves the ones scoped to a graph to the
    ///        `cb.declared-components` feature.
    class SymbolInjector final : public CB::feature::ISymbolDecls {
    public:
        /// @brief Scans the given config dirs (via the CB::config scanner) for BDI's files and parses every declaration,
        ///        files in path order, entries in file order. Idempotent: replaces any prior load, plugins' included.
        void Load(const std::vector<std::filesystem::path>& configDirs);

        /// @brief Adds the plugins' declarations after BDI's: by sender name, each sender's sorted (config/components).
        void AddPlugins(std::vector<CB::config::components::Declaration> decls);

        /// @brief The declarations that scope `graphKey`: its project by BDI's segment-prefix rule, and the graph when one
        ///        is named (relative to the project's folder). BDI's first, then the plugins', in their one order.
        std::vector<CB::feature::SymbolDecl> For(std::string_view graphKey) const override;

        std::size_t DeclCount() const { return m_decls.size(); }

    private:
        struct Decl {
            std::string             project;   ///< path key (codec::resource::PathKey), e.g. "actors/character"
            std::string             graph;     ///< path key relative to the project's folder; empty = every graph
            CB::feature::SymbolDecl symbol;
        };
        std::vector<Decl> m_decls;
    };

}  // namespace CB
