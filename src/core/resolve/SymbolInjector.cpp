#include "PCH.h"
#include "core/resolve/SymbolInjector.h"

#include <config/Config.h>
#include <hky/codec/resource/PathKey.h>

#include <algorithm>
#include <bit>
#include <unordered_set>

namespace CB {

    namespace {

        using hky::codec::resource::PathKey;

        // The project a served graph belongs to:
        //   "meshes/actors/character/behaviors/1hm_behavior.hkx" -> "actors/character"
        std::string ProjectOfKey(std::string_view keyView)
        {
            std::string k = PathKey(keyView);
            if (k.rfind("data/", 0) == 0)   k.erase(0, 5);
            if (k.rfind("meshes/", 0) == 0) k.erase(0, 7);
            if (const auto pos = k.find("/behaviors"); pos != std::string::npos) k.erase(pos);
            return k;
        }

        // `decl` scopes `graph` if it is a segment-prefix: "actors" matches
        // "actors/character"; "actors/character" matches itself; "actors/horse"
        // does not match "actors/character".
        bool ProjectMatches(const std::string& decl, const std::string& graph)
        {
            if (decl.empty()) return false;
            if (decl == graph) return true;
            return graph.size() > decl.size()
                && graph.compare(0, decl.size(), decl) == 0
                && graph[decl.size()] == '/';
        }

    }  // namespace

    void SymbolInjector::Load(const std::vector<std::filesystem::path>& configDirs)
    {
        m_decls.clear();

        CB::config::JsonBatch batch = CB::config::LoadJson({
            .roots      = configDirs,
            .extensions = { ".json" },
            .recursive  = false,
        });

        /// @note Path order, so the variables BDI adds are numbered the same on every machine.
        std::ranges::sort(batch.docs, [](const auto& a, const auto& b) { return a.source.path < b.source.path; });
        for (const auto& err : batch.errors)
            LOG_WARN("SymbolInjector: JSON error in '{}': {}",
                err.source.path.filename().string(), err.message);

        std::size_t nEvent = 0, nVar = 0, nSkip = 0;
        for (const auto& doc : batch.docs) {
            if (!doc.json.is_array()) {
                LOG_WARN("SymbolInjector: '{}' is not a JSON array — skipping.",
                    doc.source.path.filename().string());
                continue;
            }
            for (const auto& entry : doc.json) {
                if (!entry.is_object()) { ++nSkip; continue; }

                const std::string type    = entry.value("type", std::string{});
                const std::string name    = entry.value("name", std::string{});
                std::string       project = PathKey(entry.value("projectPath", std::string{}));
                if (type.empty() || name.empty() || project.empty()) { ++nSkip; continue; }

                Decl d;
                d.project       = std::move(project);
                d.symbol.name   = name;
                d.symbol.source = "bdi:" + doc.source.path.filename().string();

                if (type == "kEvent") {
                    d.symbol.isEvent = true;
                    ++nEvent;
                } else if (type == "kInt" || type == "kBool" || type == "kFloat") {
                    // value is a raw 4-byte word: bool -> 0/1, int -> as-is, float ->
                    // the bit pattern of the parsed float (matches Engine Relay's
                    // ConfigLoader; std::stoi-style truncation would corrupt floats).
                    auto& s = d.symbol;
                    try {
                        if (type == "kBool")      { s.varType = "VARIABLE_TYPE_BOOL";  s.value = entry.value("value", false) ? 1 : 0; }
                        else if (type == "kInt")  { s.varType = "VARIABLE_TYPE_INT32"; s.value = entry.value("value", 0); }
                        else /* kFloat */         { s.varType = "VARIABLE_TYPE_REAL";  s.value = std::bit_cast<std::int32_t>(entry.value("value", 0.0f)); }
                    } catch (const std::exception&) {
                        LOG_WARN("SymbolInjector: '{}' — bad value for '{}' — defaulting to 0.",
                            doc.source.path.filename().string(), name);
                        s.value = 0;
                    }
                    ++nVar;
                } else {
                    LOG_WARN("SymbolInjector: '{}' — unknown type '{}' for '{}' — skipping.",
                        doc.source.path.filename().string(), type, name);
                    ++nSkip;
                    continue;
                }

                m_decls.push_back(std::move(d));
            }
        }

        LOG_INFO("SymbolInjector: {} declaration(s) ({} event, {} variable, {} skipped).",
            m_decls.size(), nEvent, nVar, nSkip);
    }

    void SymbolInjector::AddPlugins(std::vector<CB::config::components::Declaration> decls)
    {
        std::ranges::stable_sort(decls, [](const auto& a, const auto& b) { return a.source < b.source; });
        for (auto from = decls.begin(); from != decls.end();) {
            const auto to = std::find_if(from, decls.end(), [&](const auto& d) { return d.source != from->source; });
            std::vector<CB::config::components::Declaration> one(std::make_move_iterator(from), std::make_move_iterator(to));
            CB::config::components::Sort(one);
            for (auto& c : one) {
                Decl d;
                d.project        = std::move(c.project);
                d.graph          = std::move(c.graph);
                d.symbol.name    = std::move(c.name);
                d.symbol.isEvent = c.isEvent;
                d.symbol.varType = std::move(c.type);
                d.symbol.value   = c.word;
                d.symbol.quad    = c.quad;
                d.symbol.source  = std::move(c.source);
                m_decls.push_back(std::move(d));
            }
            from = to;
        }
    }

    std::vector<CB::feature::SymbolDecl> SymbolInjector::For(std::string_view graphKey) const
    {
        std::vector<CB::feature::SymbolDecl> out;
        if (m_decls.empty()) return out;
        const std::string project = ProjectOfKey(graphKey);
        /// @note The graph relative to its project's folder: "meshes/actors/character/behaviors/0_master.hkx" ->
        ///       "behaviors/0_master.hkx".
        std::string rel = PathKey(graphKey);
        if (rel.rfind("data/", 0) == 0) rel.erase(0, 5);
        if (rel.rfind("meshes/", 0) == 0) rel.erase(0, 7);
        if (rel.size() > project.size() && rel.compare(0, project.size(), project) == 0 && rel[project.size()] == '/')
            rel.erase(0, project.size() + 1);
        for (const auto& d : m_decls)
            if (ProjectMatches(d.project, project) && (d.graph.empty() || d.graph == rel)) out.push_back(d.symbol);
        return out;
    }

}  // namespace CB
